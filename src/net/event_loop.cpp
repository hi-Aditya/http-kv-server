#include "net/event_loop.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <ctime>
#include <stdexcept>

#include "util/log.hpp"

namespace kvx {
namespace {

constexpr size_t kReadCap = http::kMaxHeader + http::kMaxBody;  // max rbuf
constexpr size_t kWriteHigh = 256 * 1024;  // stop parsing new requests while this much is unsent
constexpr size_t kShrinkAbove = 64 * 1024;
char g_listen_tag, g_stop_tag, g_notify_tag;  // epoll data.ptr sentinels

int64_t clock_ms() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void ep_ctl(int ep, int op, int fd, uint32_t ev, void* ptr) {
  epoll_event e{};
  e.events = ev;
  e.data.ptr = ptr;
  if (epoll_ctl(ep, op, fd, &e) < 0) throw_errno("epoll_ctl");
}

}  // namespace

struct EventLoop::Conn {
  int fd;
  size_t idx = 0;  // slot in conns_
  std::string rbuf;
  size_t rpos = 0, rlen = 0;  // unparsed bytes are rbuf[rpos, rlen)
  std::string wbuf;
  size_t woff = 0;  // unsent bytes are wbuf[woff, size)
  std::string resp;    // the shard appends the response here; swapped into wbuf on completion
  std::string keybuf;  // decoded key storage for the in-flight request
  size_t req_len = 0;  // bytes of the in-flight request, still at rbuf[rpos, rpos + req_len)
  bool inflight = false, closing = false, close_after = false, eof = false, req_keep_alive = true;
  uint32_t ev = EPOLLIN;  // registered interest
  int64_t last_ms = 0;
  explicit Conn(int f) : fd(f) {}
  ~Conn() { if (fd >= 0) ::close(fd); }
  size_t pending() const { return wbuf.size() - woff; }
};

EventLoop::EventLoop(const Options& opt, size_t io_index, ShardSet& shards, std::span<Metrics> all_metrics)
    : opt_(opt), io_(io_index), shards_(shards), all_metrics_(all_metrics), m_(all_metrics[io_index]),
      dirty_(shards.shards(), 0) {
  listen_ = own(socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0), "socket");
  int one = 1;
  if (setsockopt(listen_.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) < 0) throw_errno("SO_REUSEADDR");
  if (setsockopt(listen_.get(), SOL_SOCKET, SO_REUSEPORT, &one, sizeof one) < 0) throw_errno("SO_REUSEPORT");
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(opt.port);
  if (inet_pton(AF_INET, opt.bind.c_str(), &addr.sin_addr) != 1)
    throw std::runtime_error("bad bind address: " + opt.bind);
  if (bind(listen_.get(), reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0) throw_errno("bind");
  if (listen(listen_.get(), SOMAXCONN) < 0) throw_errno("listen");
  socklen_t len = sizeof addr;
  if (getsockname(listen_.get(), reinterpret_cast<sockaddr*>(&addr), &len) < 0) throw_errno("getsockname");
  port_ = ntohs(addr.sin_port);

  ep_ = own(epoll_create1(EPOLL_CLOEXEC), "epoll_create1");
  stop_ = own(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC), "eventfd");
  spare_ = own(open("/dev/null", O_RDONLY | O_CLOEXEC), "open /dev/null");
  ep_ctl(ep_.get(), EPOLL_CTL_ADD, listen_.get(), EPOLLIN, &g_listen_tag);
  ep_ctl(ep_.get(), EPOLL_CTL_ADD, stop_.get(), EPOLLIN, &g_stop_tag);
  ep_ctl(ep_.get(), EPOLL_CTL_ADD, shards_.io_notifier(io_).fd(), EPOLLIN, &g_notify_tag);
}

EventLoop::~EventLoop() = default;

void EventLoop::run() {
  std::array<epoll_event, 256> evs;
  const int idle_every = std::clamp(opt_.idle_ms / 2, 10, 1000);
  Notifier& nt = shards_.io_notifier(io_);
  int64_t last_idle = now_ = clock_ms();
  while (!stopping_) {
    nt.announce_sleep();  // sleep protocol: announce, re-check the completion rings, then wait
    const bool ready = shards_.done_pending(io_);
    const int n = epoll_wait(ep_.get(), evs.data(), static_cast<int>(evs.size()), ready ? 0 : idle_every);
    nt.cancel_sleep();
    if (n < 0) {
      if (errno == EINTR) continue;
      throw_errno("epoll_wait");
    }
    now_ = clock_ms();
    for (int i = 0; i < n; ++i) {
      void* p = evs[static_cast<size_t>(i)].data.ptr;
      const uint32_t events = evs[static_cast<size_t>(i)].events;
      if (p == &g_listen_tag) accept_ready();
      else if (p == &g_stop_tag) stopping_ = true;
      else if (p == &g_notify_tag) nt.drain();
      else on_conn_event(*static_cast<Conn*>(p), events);  // each conn appears once per batch
    }
    poll_done();    // completions are polled every pass, whether or not the eventfd fired
    flush_dirty();  // one kick per shard per pass: batches requests, one wake-up check each
    if (now_ - last_idle >= idle_every) { sweep_idle(); last_idle = now_; }
  }
  drain_inflight();
  conns_.clear();
  m_.conns_active.set(0);
}

void EventLoop::poll_done() {
  shards_.poll_done(io_, [this](void* tag) { complete(*static_cast<Conn*>(tag)); });
}

void EventLoop::flush_dirty() {
  for (size_t s = 0; s < dirty_.size(); ++s)
    if (dirty_[s]) { dirty_[s] = 0; shards_.kick(s); }
}

// Shutdown: shards keep running until every loop has returned, so each in-flight request
// completes (and stops touching its connection) before we free anything.
void EventLoop::drain_inflight() {
  Notifier& nt = shards_.io_notifier(io_);
  for (;;) {
    poll_done();
    if (inflight_ == 0) return;
    nt.announce_sleep();
    if (shards_.done_pending(io_)) { nt.cancel_sleep(); continue; }
    pollfd p{nt.fd(), POLLIN, 0};
    (void)poll(&p, 1, 100);
    nt.cancel_sleep();
    nt.drain();
  }
}

void EventLoop::reject(int fd) {
  std::string resp;
  http::append_response(resp, 503, "too many connections\n", false);
  (void)send(fd, resp.data(), resp.size(), MSG_NOSIGNAL | MSG_DONTWAIT);  // best effort
  ::close(fd);
  m_.conns_rejected.inc();
}

void EventLoop::accept_ready() {
  for (int i = 0; i < 64; ++i) {  // bounded per wakeup
    int fd = accept4(listen_.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK) return;
      if (errno == EINTR || errno == ECONNABORTED) continue;
      if (errno == EMFILE || errno == ENFILE) {  // shed one using the reserve fd, else we'd spin
        spare_.reset();
        int s = accept4(listen_.get(), nullptr, nullptr, SOCK_CLOEXEC);
        if (s >= 0) reject(s);
        spare_ = Fd(open("/dev/null", O_RDONLY | O_CLOEXEC));
        KVX_WARN("accept: out of file descriptors");
        return;
      }
      KVX_WARN("accept: %s", std::strerror(errno));
      return;
    }
    if (conns_.size() >= opt_.max_conns) { reject(fd); continue; }
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);  // latency hint only
    auto c = std::make_unique<Conn>(fd);  // owns fd from here
    c->last_ms = now_;
    try {
      ep_ctl(ep_.get(), EPOLL_CTL_ADD, fd, EPOLLIN, c.get());
    } catch (const std::system_error& e) {
      KVX_WARN("epoll add: %s", e.what());
      continue;
    }
    c->idx = conns_.size();
    conns_.push_back(std::move(c));
    m_.conns_accepted.inc();
    m_.conns_active.set(conns_.size());
  }
}

// Every path that calls close_conn() must return immediately: it may destroy `c`.
void EventLoop::on_conn_event(Conn& c, uint32_t events) {
  if (events & EPOLLERR) return close_conn(c);
  if (c.inflight && (events & EPOLLHUP)) return close_conn(c);  // peer is gone; answer is moot
  if (events & EPOLLOUT) {
    if (!flush(c)) return close_conn(c);
  }
  if (events & (EPOLLIN | EPOLLHUP)) {
    if (!read_some(c)) return close_conn(c);
  }
  finish(c);
}

// Returns false on a fatal socket error. EOF is recorded, not fatal (half-close:
// the peer may still be waiting for responses). No-op while a request is in flight.
bool EventLoop::read_some(Conn& c) {
  if (c.eof || c.close_after || c.inflight) return true;
  if (c.rlen == c.rbuf.size()) {
    if (c.rbuf.size() >= kReadCap) return false;  // unreachable: parser bounds Need; defensive
    c.rbuf.resize(std::min(kReadCap, std::max<size_t>(4096, c.rbuf.size() * 2)));
  }
  ssize_t n = recv(c.fd, c.rbuf.data() + c.rlen, c.rbuf.size() - c.rlen, 0);
  if (n > 0) {
    c.rlen += static_cast<size_t>(n);
    c.last_ms = now_;
  } else if (n == 0) {
    c.eof = true;
  } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
    return false;
  }
  return true;
}

// Parse and answer buffered requests until one needs a shard (then it is submitted and parsing
// stops until it completes) or output backpressure says stop.
bool EventLoop::process(Conn& c) {
  bool progressed = false;
  while (!c.close_after && !c.inflight && c.rpos < c.rlen && c.pending() < kWriteHigh) {
    http::ParseResult r = http::parse({c.rbuf.data() + c.rpos, c.rlen - c.rpos});
    if (r.state == http::ParseState::Need) break;
    if (r.state != http::ParseState::Done) {
      m_.bad_requests.inc();
      http::append_response(c.wbuf, http::status_of(r.state), "", false);
      c.close_after = true;
      progressed = true;
      break;
    }
    m_.requests.inc();
    http::KvCall call;
    switch (http::route(r.req, c.keybuf, call, c.wbuf)) {
      case http::Route::Local:
        break;
      case http::Route::Metrics: {
        std::vector<ShardSnapshot> snaps;
        for (size_t s = 0; s < shards_.shards(); ++s) snaps.push_back(shards_.snapshot(s));
        std::string body;
        render_metrics(body, all_metrics_, snaps);
        http::append_response(c.wbuf, 200, body, r.req.keep_alive, "text/plain; version=0.0.4");
        break;
      }
      case http::Route::Kv: {
        const size_t shard = shards_.route(call.key);
        if (shards_.submit(io_, shard, Req{&c, &c.resp, call, r.req.body, r.req.keep_alive})) {
          dirty_[shard] = 1;
          c.inflight = true;
          ++inflight_;
          c.req_len = r.consumed;  // consumed on completion: rbuf must not move until then
          c.req_keep_alive = r.req.keep_alive;
          return progressed;
        }
        m_.overloaded.inc();  // request ring full: shed load instead of queueing
        http::append_response(c.wbuf, 503, "overloaded\n", r.req.keep_alive);
        break;
      }
    }
    c.rpos += r.consumed;
    if (!r.req.keep_alive) c.close_after = true;
    progressed = true;
  }
  // Nothing more can be parsed and the peer is done sending: finish after flushing.
  if (c.eof && !c.inflight && c.pending() < kWriteHigh) c.close_after = true;
  if (c.inflight) return progressed;
  if (c.rpos == c.rlen) {
    c.rpos = c.rlen = 0;
    if (c.rbuf.size() > kShrinkAbove) std::string().swap(c.rbuf);
  } else if (c.rpos > 0) {
    std::memmove(c.rbuf.data(), c.rbuf.data() + c.rpos, c.rlen - c.rpos);
    c.rlen -= c.rpos;
    c.rpos = 0;
  }
  return progressed;
}

bool EventLoop::flush(Conn& c) {
  while (c.pending() > 0) {
    ssize_t n = send(c.fd, c.wbuf.data() + c.woff, c.pending(), MSG_NOSIGNAL);
    if (n > 0) {
      c.woff += static_cast<size_t>(n);
      c.last_ms = now_;
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      break;
    } else {
      return false;
    }
  }
  if (c.pending() == 0) {
    c.wbuf.clear();
    c.woff = 0;
    if (c.wbuf.capacity() > kShrinkAbove) std::string().swap(c.wbuf);
  }
  return true;
}

void EventLoop::finish(Conn& c) {
  for (;;) {
    const bool progressed = process(c);
    const bool blocked = c.pending() >= kWriteHigh;
    if (!flush(c)) return close_conn(c);
    const bool unblocked = blocked && c.pending() < kWriteHigh;
    if (c.pending() >= kWriteHigh || !(progressed || unblocked)) break;
  }
  if (c.pending() == 0 && c.close_after && !c.inflight) return close_conn(c);
  // Backpressure: stop reading while output is backed up, a request is in flight, or the
  // connection is winding down.
  uint32_t want = 0;
  if (!c.eof && !c.close_after && !c.inflight && c.pending() < kWriteHigh) want |= EPOLLIN;
  if (c.pending() > 0) want |= EPOLLOUT;
  if (want != c.ev) {
    epoll_event e{};
    e.events = want;
    e.data.ptr = &c;
    if (epoll_ctl(ep_.get(), EPOLL_CTL_MOD, c.fd, &e) < 0) return close_conn(c);
    c.ev = want;
  }
}

void EventLoop::complete(Conn& c) {
  c.inflight = false;
  --inflight_;
  if (c.closing || stopping_) return destroy(c);
  c.rpos += c.req_len;
  c.req_len = 0;
  if (!c.req_keep_alive) c.close_after = true;
  if (c.pending() == 0) {  // common case: hand the shard's buffer over without copying
    c.wbuf.clear();
    c.woff = 0;
    c.wbuf.swap(c.resp);
  } else {
    c.wbuf += c.resp;
  }
  c.resp.clear();
  if (c.resp.capacity() > kShrinkAbove) std::string().swap(c.resp);
  c.last_ms = now_;
  finish(c);
}

void EventLoop::close_conn(Conn& c) {
  if (c.inflight) return begin_closing(c);  // a shard may still be writing into c.resp
  destroy(c);
}

void EventLoop::begin_closing(Conn& c) {
  if (c.closing) return;
  c.closing = true;
  epoll_ctl(ep_.get(), EPOLL_CTL_DEL, c.fd, nullptr);  // before close: stops HUP/ERR wake-ups
  ::close(c.fd);
  c.fd = -1;
}

void EventLoop::destroy(Conn& c) {  // closing the fd also removes it from the epoll set
  Conn* last = conns_.back().get();
  conns_[c.idx].swap(conns_.back());
  last->idx = c.idx;
  conns_.pop_back();  // destroys c (closes fd)
  m_.conns_active.set(conns_.size());
}

void EventLoop::sweep_idle() {
  for (size_t i = conns_.size(); i-- > 0;) {  // backwards: swap-remove only moves visited slots
    Conn& c = *conns_[i];
    if (!c.closing && !c.inflight && now_ - c.last_ms > opt_.idle_ms) {
      m_.conns_idle_closed.inc();
      destroy(c);
    }
  }
}

}  // namespace kvx
