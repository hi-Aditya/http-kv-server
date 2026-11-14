#include "server.hpp"

#include <thread>

#include "util/log.hpp"

namespace kvx {
namespace {

ShardSet::Options shard_options(const ServerOptions& o, size_t conns_per_io, const std::optional<DataDir>& dir) {
  ShardSet::Options s;
  s.shards = o.shards;
  s.io_threads = o.io_threads;
  s.done_slots = conns_per_io;  // one in-flight request per connection: completions never overflow
  s.req_slots = o.ring_slots ? o.ring_slots : conns_per_io;
  s.mem_limit = o.mem_limit;
  s.max_batch = o.max_batch;
  s.seed = dir ? dir->seed() : o.seed;
  if (dir) {
    s.data_dir = o.data_dir;
    s.durability = o.durability;
    for (size_t i = 0; i < o.shards; ++i) s.wal_paths.push_back(dir->wal_path(i));
  }
  return s;
}

}  // namespace

Server::Server(const ServerOptions& o)
    : dir_(o.data_dir.empty() ? std::nullopt : std::optional<DataDir>(std::in_place, o.data_dir, static_cast<uint32_t>(o.shards), o.seed)),
      shards_(shard_options(o, (o.max_conns + o.io_threads - 1) / o.io_threads, dir_)),
      metrics_(o.io_threads) {
  Options net;
  net.bind = o.bind;
  net.port = o.port;
  net.max_conns = (o.max_conns + o.io_threads - 1) / o.io_threads;
  net.idle_ms = o.idle_ms;
  for (size_t i = 0; i < o.io_threads; ++i) {
    loops_.push_back(std::make_unique<EventLoop>(net, i, shards_, std::span<Metrics>(metrics_)));
    net.port = loops_[0]->port();  // later listeners share the (possibly ephemeral) port via SO_REUSEPORT
  }
}

std::vector<int> Server::stop_fds() const {
  std::vector<int> fds;
  for (const auto& l : loops_) fds.push_back(l->stop_fd());
  return fds;
}

void Server::run() {
  shards_.start();
  auto stop_all = [this] {
    const uint64_t one = 1;
    for (int fd : stop_fds()) { ssize_t r = write(fd, &one, sizeof one); (void)r; }
  };
  auto guarded = [&](EventLoop& l) {
    try {
      l.run();
    } catch (const std::exception& e) {
      KVX_WARN("I/O thread failed: %s", e.what());
      stop_all();
    }
  };
  std::vector<std::thread> threads;
  for (size_t i = 1; i < loops_.size(); ++i) threads.emplace_back(guarded, std::ref(*loops_[i]));
  guarded(*loops_[0]);
  stop_all();  // no-op if a signal already stopped everyone
  for (auto& t : threads) t.join();
  shards_.stop();
}

}  // namespace kvx
