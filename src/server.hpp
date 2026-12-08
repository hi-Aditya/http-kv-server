#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <optional>

#include "net/event_loop.hpp"
#include "persist/data_dir.hpp"
#include "persist/wal.hpp"
#include "shard/shard.hpp"

namespace kvx {

struct ServerOptions {
  std::string bind = "127.0.0.1";
  uint16_t port = 8080;
  size_t max_conns = 4096;  // total, split across I/O threads
  int idle_ms = 60000;
  size_t io_threads = 1, shards = 4;
  size_t ring_slots = 0;    // request-ring capacity; 0 = max connections per I/O thread (never full)
  size_t mem_limit = 256u << 20;
  size_t max_batch = SIZE_MAX;  // requests per group commit (1 = per-request fsync baseline)
  uint64_t seed = 0;        // random per run unless data_dir is set (then META decides)
  std::string data_dir;     // empty = no persistence
  wal::Durability durability = wal::Durability::Always;
  size_t snapshot_kb = 65536;  // compact a shard's log once it reaches this size (or its last snapshot's size, if larger); 0 = never
};

// Owns the shards and the I/O threads. Shutdown order matters and is fixed here: stop the I/O
// loops (each waits for its in-flight requests), join them, only then stop the shards.
class Server {
 public:
  // Locks the data dir, recovers all WALs, binds sockets. Throws on failure (incl. corrupt WAL).
  explicit Server(const ServerOptions& opt);
  uint16_t port() const { return loops_[0]->port(); }
  std::vector<int> stop_fds() const;  // write uint64 1 to each to stop; async-signal-safe
  void run();                         // blocks until stopped

 private:
  std::optional<DataDir> dir_;  // declared first: holds the lock until everything else is gone
  ShardSet shards_;
  std::vector<Metrics> metrics_;
  std::vector<std::unique_ptr<EventLoop>> loops_;
};

}  // namespace kvx
