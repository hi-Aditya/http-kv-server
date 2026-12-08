#pragma once
#include <sys/types.h>
#include <unistd.h>

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include "persist/wal_format.hpp"
#include "util/fd.hpp"

namespace kvx::wal {

enum class Durability {
  Always,    // fdatasync once per batch, before any response of the batch is released
  EverySec,  // write(2) per batch, fdatasync at most once a second (also while idle)
  None,      // write(2) per batch, fdatasync only at clean shutdown
};

// Thrown by the crash hook below: tests use it to stop the snapshot protocol dead at a given step.
struct SimulatedCrash {};

// Replaceable syscalls so tests can inject failures (production never touches these).
struct Hooks {
  int (*sync)(int) = ::fdatasync;
  ssize_t (*write)(int, const void*, size_t) = ::write;
  int (*dir_sync)(int) = ::fsync;  // directory fsyncs of the snapshot protocol
  int crash_step = 0;              // != 0: throw SimulatedCrash right after that step of ShardLog::compact
};
inline Hooks g_hooks;

struct Stats {
  uint64_t commits = 0, records = 0, bytes = 0, syncs = 0, sync_ns = 0;
  bool latched = false;
};

struct RecoveryInfo {
  uint64_t records = 0, torn_bytes = 0;
  const char* torn_reason = nullptr;  // null when the log ended cleanly
};

// One write-ahead log file, owned by one shard thread. Records are buffered by put()/del() and
// made durable per batch by commit() (group commit). Any write or fdatasync failure latches the
// log: later commits fail immediately and nothing is retried (after a failed fsync the kernel may
// have dropped the dirty pages, so a retry could "succeed" without the data being on disk).
class Wal {
 public:
  using Apply = std::function<void(const Record&)>;

  // Opens (creating if needed) `path`, replays every valid record through `apply`, and truncates
  // a torn tail. Throws std::runtime_error on corruption that is not a torn tail (nothing is
  // modified in that case) and std::system_error on I/O errors.
  Wal(const std::string& path, Durability d, const Apply& apply);

  void put(std::string_view key, std::string_view value, int64_t expire_ms) { encode(buf_, Type::Put, key, value, expire_ms); ++pending_; }
  void del(std::string_view key) { encode(buf_, Type::Del, key, {}, 0); ++pending_; }
  uint64_t pending() const { return pending_; }

  // Writes the buffered records (and syncs per the durability mode). false = the batch is not
  // durable and the log is now latched.
  bool commit(int64_t now_ms);
  bool maybe_sync(int64_t now_ms);  // EverySec: sync if a second has passed since the last one
  int ms_until_sync(int64_t now_ms) const;  // -1 = no timer needed
  void final_sync();  // clean shutdown: sync whatever is unsynced, any mode

  bool latched() const { return latched_; }
  uint64_t size() const { return good_size_; }  // bytes of valid log in the file
  void fail(const char* what, int err) { latch(what, err); }  // an outside step that this log's durability depends on failed
  void inherit(const Wal& o) { st_ = o.st_; last_sync_ms_ = o.last_sync_ms_; }  // keep cumulative counters across a log switch
  const Stats& stats() const { return st_; }
  const RecoveryInfo& recovery() const { return rec_; }

 private:
  bool do_sync();
  void latch(const char* what, int err);

  std::string path_;
  Fd fd_;
  Durability dur_;
  std::string buf_;
  uint64_t pending_ = 0, good_size_ = 0;
  int64_t last_sync_ms_ = 0;
  bool latched_ = false, dirty_ = false;
  Stats st_;
  RecoveryInfo rec_;
};

}  // namespace kvx::wal
