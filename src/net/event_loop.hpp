#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "metrics.hpp"
#include "shard/shard.hpp"
#include "util/fd.hpp"

namespace kvx {

struct Options {
  std::string bind = "127.0.0.1";  // IPv4 only
  uint16_t port = 8080;            // 0 = ephemeral (see port())
  size_t max_conns = 4096;         // this loop's cap; beyond it: 503 + close
  int idle_ms = 60000;             // no read/write progress for this long -> close
};

// One I/O thread: level-triggered epoll over its own SO_REUSEPORT listener and connections.
// Why level-triggered: reads are deliberately paused (stalled readers, full output buffer, a
// request in flight at a shard), and toggling EPOLLIN is the whole mechanism; with edge-triggered
// we'd have to track undrained sockets by hand to avoid lost wake-ups. One recv() per ready
// connection per iteration also bounds per-wakeup work.
//
// A connection has at most one request in flight at a shard. While it is in flight the loop
// neither reads from nor parses on that connection, so the request's key/value views into the
// read buffer stay valid and pipelined responses stay in order. A connection that must close
// while in flight is "closing": fd released, object kept until the shard's completion arrives.
class EventLoop {
 public:
  EventLoop(const Options& opt, size_t io_index, ShardSet& shards, std::span<Metrics> all_metrics);
  ~EventLoop();
  EventLoop(const EventLoop&) = delete;
  EventLoop& operator=(const EventLoop&) = delete;

  uint16_t port() const { return port_; }
  int stop_fd() const { return stop_.get(); }  // write uint64 1 to stop; async-signal-safe
  // Returns after stop: refuses new work, waits for in-flight requests (shards must still be
  // running), then closes every connection.
  void run();

 private:
  struct Conn;
  void accept_ready();
  void reject(int fd);
  void on_conn_event(Conn& c, uint32_t events);
  bool read_some(Conn& c);  // false on fatal socket error
  bool process(Conn& c);    // true if it consumed at least one request
  void finish(Conn& c);     // process + flush, close if done, update epoll interest
  bool flush(Conn& c);      // false on fatal socket error
  void complete(Conn& c);   // a shard finished c's in-flight request
  void close_conn(Conn& c);    // may only begin closing if a request is in flight
  void begin_closing(Conn& c);
  void destroy(Conn& c);
  void poll_done();
  void flush_dirty();
  void drain_inflight();
  void sweep_idle();

  Options opt_;
  size_t io_;
  ShardSet& shards_;
  std::span<Metrics> all_metrics_;
  Metrics& m_;
  Fd listen_, ep_, stop_, spare_;  // spare_: reserve fd for shedding on EMFILE
  uint16_t port_ = 0;
  int64_t now_ = 0;  // monotonic ms
  bool stopping_ = false;
  size_t inflight_ = 0;
  std::vector<char> dirty_;  // shards that received requests since the last kick
  std::vector<std::unique_ptr<Conn>> conns_;
};

}  // namespace kvx
