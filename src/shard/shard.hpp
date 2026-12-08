#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "http/handler.hpp"
#include "metrics.hpp"
#include "persist/wal.hpp"
#include "util/notifier.hpp"
#include "util/spsc_ring.hpp"

namespace kvx {

// What an I/O thread hands to a shard. key/value point into the connection's read buffer (or its
// key buffer), which the I/O thread leaves untouched until the completion comes back; the shard
// appends the HTTP response to *out, so no payload byte is copied across threads twice.
struct Req {
  void* tag;  // opaque; echoed back in the completion
  std::string* out;
  http::KvCall call;
  std::string_view value;
  bool keep_alive;
};

// Shared-nothing shards: one thread and one Store per shard, no locks on the data path. For each
// (I/O thread, shard) pair there is one SPSC request ring (I/O -> shard) and one SPSC completion
// ring (shard -> I/O). Sizing rule that makes completion pushes infallible: an I/O thread has at
// most one request in flight per connection, so done_slots >= its max connections.
class ShardSet {
 public:
  struct Options {
    size_t shards = 4, io_threads = 1;
    size_t req_slots = 1024, done_slots = 1024;
    size_t mem_limit = 256u << 20;  // total; split evenly across shards
    uint64_t seed = 0;
    size_t max_batch = SIZE_MAX;  // cap on requests per group commit; 1 = per-request fsync (the baseline for measuring group commit)
    std::string data_dir;  // empty = in-memory only; else shard i persists in <data_dir>/shard-i.* (see shard_log.hpp)
    wal::Durability durability = wal::Durability::Always;
    uint64_t snapshot_bytes = 64u << 20;  // compact a shard once its log reaches max(this, its last snapshot size); 0 = never
  };

  // Recovers every shard (snapshot + log) before returning. Throws std::invalid_argument / std::bad_alloc,
  // std::runtime_error (corrupt WAL: refuse to start) or std::system_error.
  explicit ShardSet(const Options& opt);
  ~ShardSet();
  ShardSet(const ShardSet&) = delete;
  ShardSet& operator=(const ShardSet&) = delete;

  void start();
  // Precondition: every I/O thread has stopped submitting and has seen all its completions.
  // Idempotent; the destructor calls it.
  void stop();

  size_t shards() const { return n_; }
  size_t route(std::string_view key) const;

  // ---- I/O-thread side (thread `io` only) ----
  bool submit(size_t io, size_t shard, const Req& r) { return req_[io * n_ + shard]->push(r); }
  void kick(size_t shard);  // call after one or more submits to that shard
  Notifier& io_notifier(size_t io) { return *io_notif_[io]; }
  bool done_pending(size_t io) const;  // seq_cst re-check for the sleep protocol
  template <class F>
  void poll_done(size_t io, F&& on_done) {
    for (size_t s = 0; s < n_; ++s) {
      Done d;
      while (done_[s * nio_ + io]->pop(d)) on_done(d.tag);
    }
  }

  ShardSnapshot snapshot(size_t shard) const;  // any thread

 private:
  struct Done { void* tag; };
  class Shard;
  size_t n_, nio_, max_batch_;
  uint64_t seed_;
  std::vector<std::unique_ptr<SpscRing<Req>>> req_;    // [io * n_ + shard]
  std::vector<std::unique_ptr<SpscRing<Done>>> done_;  // [shard * nio_ + io]
  std::vector<std::unique_ptr<Notifier>> io_notif_;
  std::vector<std::unique_ptr<Shard>> shards_;
  bool started_ = false;
};

}  // namespace kvx
