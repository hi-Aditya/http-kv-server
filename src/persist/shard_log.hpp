#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "persist/wal.hpp"

namespace kvx {

// The files of one shard inside the data directory:
//   shard-<i>.wal       log of generation 0 (the only log before snapshots existed)
//   shard-<i>.<g>.wal   log of generation g >= 1
//   shard-<i>.snap      the newest snapshot; its header records its generation
//   shard-<i>.snap.tmp  a snapshot being written; never read, deleted at startup
struct ShardFiles {
  std::string dir;
  size_t id = 0;
  std::string wal(uint64_t gen) const;
  std::string snap() const { return dir + "/shard-" + std::to_string(id) + ".snap"; }
  std::string snap_tmp() const { return snap() + ".tmp"; }
};

// A shard's persistent state: snapshot of generation g plus the log of generation g. The state is
// always  snapshot(g) + replay(log(g)).  Compaction writes snapshot(g+1) and starts log(g+1);
// the atomic rename of the snapshot file is the one commit point that switches generation, so
// recovery needs no other record of what was in progress:
//   1. write shard-i.snap.tmp (all live entries, generation g+1), fsync          crash: tmp is ignored
//   2. create the empty log(g+1), fsync the directory                            crash: empty orphan log is deleted
//   3. rename tmp -> shard-i.snap, fsync the directory      <- commit point      crash before: gen g; after: gen g+1
//   4. delete log(g), fsync the directory                                        crash: stale log is deleted
// Single-threaded: owned and driven by one shard thread.
class ShardLog {
 public:
  using Sink = std::function<void(std::string_view key, std::string_view value, int64_t expire_ms)>;
  using Source = std::function<void(const Sink&)>;  // calls the sink once per live entry

  // Recovery: loads the snapshot (every entry goes through `apply` as a Put), replays the log of
  // the snapshot's generation (torn tail truncated, see wal.hpp) and deletes leftovers of an
  // interrupted compaction. Refuses (std::runtime_error, nothing modified) on a damaged snapshot,
  // a missing log, or a non-empty log of a newer generation. std::system_error on I/O errors.
  ShardLog(ShardFiles files, wal::Durability d, const wal::Wal::Apply& apply);

  wal::Wal& wal() { return *wal_; }
  uint64_t generation() const { return gen_; }
  uint64_t snapshot_bytes() const { return snap_bytes_; }      // size of the current snapshot file (0 = none yet)
  uint64_t snapshot_entries() const { return snap_entries_; }  // entries loaded at startup

  // Aborted: nothing changed, the old log is still the live one (e.g. disk full while writing the
  // snapshot); retry later. Latched: the rename happened but the directory fsync failed, so which
  // generation survives a power loss is unknown: the shard must stop acknowledging writes.
  // Precondition: wal().pending() == 0 and the log is not latched.
  enum class Compaction { Done, Aborted, Latched };
  Compaction compact(const Source& entries);

 private:
  ShardFiles files_;
  wal::Durability dur_;
  std::optional<wal::Wal> wal_;
  uint64_t gen_ = 0, snap_bytes_ = 0, snap_entries_ = 0;
};

}  // namespace kvx
