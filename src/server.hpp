#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "net/event_loop.hpp"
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
  uint64_t seed = 0;
};

// Owns the shards and the I/O threads. Shutdown order matters and is fixed here: stop the I/O
// loops (each waits for its in-flight requests), join them, only then stop the shards.
class Server {
 public:
  explicit Server(const ServerOptions& opt);  // binds sockets; throws on failure
  uint16_t port() const { return loops_[0]->port(); }
  std::vector<int> stop_fds() const;  // write uint64 1 to each to stop; async-signal-safe
  void run();                         // blocks until stopped

 private:
  ShardSet shards_;
  std::vector<Metrics> metrics_;
  std::vector<std::unique_ptr<EventLoop>> loops_;
};

}  // namespace kvx
