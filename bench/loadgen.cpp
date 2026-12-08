// Closed-loop HTTP load generator for KVX: T threads x C connections each, one request in flight
// per connection, epoll inside each thread. Prints one CSV row (see header line).
//   loadgen <port> <threads> <conns/thread> <seconds> <keys> <value_bytes> <read_pct> [warmup_s=1]
// Keys are preloaded with PUTs first (32 parallel connections; not part of the measurement).
// Latency is send->full response, in microseconds. If the server exposes kvx_wal_* counters, the
// last four CSV columns are their increase over the measured window only (warm-up end -> end).
// Caveat: closed-loop latency omits coordinated omission; compare configurations, not absolutes.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>

using Clock = std::chrono::steady_clock;
static uint64_t us_since(Clock::time_point t) {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t).count());
}

struct Cfg { uint16_t port; int threads, conns, secs, warm; size_t keys, vbytes; int read_pct; };
struct Conn { int fd = -1; std::string out, in; size_t off = 0; Clock::time_point sent; };
struct Result { std::vector<uint32_t> lat; uint64_t ops = 0, errors = 0; };

static int dial(uint16_t port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  if (fd < 0 || connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) < 0) { std::perror("connect"); std::exit(1); }
  return fd;
}

struct Wal { uint64_t commits = 0, records = 0, fsyncs = 0, fsync_ns = 0; };

// One /metrics scrape (Connection: close). Counters the server does not export read as 0.
static Wal scrape(uint16_t port) {
  const int fd = dial(port);
  const char req[] = "GET /metrics HTTP/1.1\r\nHost: l\r\nConnection: close\r\n\r\n";
  if (send(fd, req, sizeof req - 1, MSG_NOSIGNAL) < 0) std::perror("scrape");
  std::string in;
  char buf[4096];
  for (ssize_t n; (n = recv(fd, buf, sizeof buf, 0)) > 0;) in.append(buf, static_cast<size_t>(n));
  close(fd);
  auto field = [&](const char* name) -> uint64_t {
    const size_t p = in.find(std::string("\n") + name + " ");
    return p == std::string::npos ? 0 : std::strtoull(in.c_str() + p + std::strlen(name) + 2, nullptr, 10);
  };
  return {field("kvx_wal_commits_total"), field("kvx_wal_records_total"), field("kvx_wal_fsyncs_total"),
          field("kvx_wal_fsync_nanoseconds_total")};
}

static std::string make_req(bool put, size_t key, const std::string& val) {
  std::string r = std::string(put ? "PUT" : "GET") + " /kv/key" + std::to_string(key) + " HTTP/1.1\r\nHost: l\r\n";
  if (put) r += "Content-Length: " + std::to_string(val.size()) + "\r\n";
  r += "\r\n";
  return put ? r + val : r;
}

// Returns the status (>0) once `in` holds one complete response (consumed), else 0.
static int take_response(std::string& in) {
  size_t h = in.find("\r\n\r\n");
  if (h == std::string::npos) return 0;
  size_t cl = 0, p = in.find("Content-Length: ");
  if (p != std::string::npos && p < h) cl = std::strtoull(in.c_str() + p + 16, nullptr, 10);
  if (in.size() < h + 4 + cl) return 0;
  int st = std::atoi(in.c_str() + 9);
  in.erase(0, h + 4 + cl);
  return st;
}

static void worker(const Cfg& c, int id, std::atomic<bool>& go, std::atomic<bool>& stop, Result& res) {
  std::mt19937_64 rng(static_cast<uint64_t>(id) * 7919 + 1);
  const std::string val(c.vbytes, 'v');
  int ep = epoll_create1(0);
  std::vector<Conn> cs(static_cast<size_t>(c.conns));
  auto send_next = [&](Conn& k) {
    k.out = make_req(static_cast<int>(rng() % 100) >= c.read_pct, rng() % c.keys, val);
    k.off = 0;
    k.sent = Clock::now();
  };
  for (size_t i = 0; i < cs.size(); ++i) {
    cs[i].fd = dial(c.port);
    epoll_event e{};
    e.events = EPOLLIN | EPOLLOUT;
    e.data.u32 = static_cast<uint32_t>(i);
    epoll_ctl(ep, EPOLL_CTL_ADD, cs[i].fd, &e);
  }
  while (!go.load()) std::this_thread::yield();
  const auto t0 = Clock::now();
  for (Conn& k : cs) send_next(k);
  std::vector<epoll_event> evs(cs.size());
  char buf[1 << 16];
  while (!stop.load(std::memory_order_relaxed)) {
    int n = epoll_wait(ep, evs.data(), static_cast<int>(evs.size()), 50);
    for (int i = 0; i < n; ++i) {
      Conn& k = cs[evs[static_cast<size_t>(i)].data.u32];
      if (k.off < k.out.size()) {
        ssize_t w = send(k.fd, k.out.data() + k.off, k.out.size() - k.off, MSG_NOSIGNAL);
        if (w > 0) k.off += static_cast<size_t>(w);
        if (k.off == k.out.size()) {  // fully sent: only wait for input from now on
          epoll_event e{};
          e.events = EPOLLIN;
          e.data.u32 = evs[static_cast<size_t>(i)].data.u32;
          epoll_ctl(ep, EPOLL_CTL_MOD, k.fd, &e);
        }
      }
      if (!(evs[static_cast<size_t>(i)].events & (EPOLLIN | EPOLLHUP | EPOLLERR))) continue;
      ssize_t r = recv(k.fd, buf, sizeof buf, 0);
      if (r <= 0) { if (r == 0 || errno != EAGAIN) { ++res.errors; return; } continue; }
      k.in.append(buf, static_cast<size_t>(r));
      if (int st = take_response(k.in)) {
        const uint64_t us = us_since(k.sent);
        if (st != 200 && st != 201 && st != 404) ++res.errors;  // 404 is legal for GET of a never-set key
        if (std::chrono::duration<double>(Clock::now() - t0).count() >= c.warm) {
          res.lat.push_back(static_cast<uint32_t>(std::min<uint64_t>(us, UINT32_MAX)));
          ++res.ops;
        }
        send_next(k);
        epoll_event e{};
        e.events = EPOLLIN | EPOLLOUT;
        e.data.u32 = static_cast<uint32_t>(&k - cs.data());
        epoll_ctl(ep, EPOLL_CTL_MOD, k.fd, &e);
      }
    }
  }
  for (Conn& k : cs) close(k.fd);
  close(ep);
}

int main(int argc, char** argv) {
  if (argc < 8) { std::fputs("usage: loadgen port threads conns/thread secs keys value_bytes read_pct [warmup_s]\n", stderr); return 2; }
  Cfg c{static_cast<uint16_t>(std::atoi(argv[1])), std::atoi(argv[2]), std::atoi(argv[3]), std::atoi(argv[4]),
        argc > 8 ? std::atoi(argv[8]) : 1, std::strtoull(argv[5], nullptr, 10), std::strtoull(argv[6], nullptr, 10),
        std::atoi(argv[7])};
  if (c.threads < 1 || c.conns < 1 || c.secs <= c.warm || c.keys == 0 || c.read_pct < 0 || c.read_pct > 100) return 2;
  {  // preload every key so GETs hit: kPre parallel connections, key k handled by connection k % kPre
    constexpr size_t kPre = 32;
    const std::string val(c.vbytes, 'v');
    std::atomic<bool> ok{true};
    std::vector<std::thread> pre;
    for (size_t t = 0; t < kPre; ++t)
      pre.emplace_back([&, t] {
        const int fd = dial(c.port);
        std::string in;
        char buf[4096];
        for (size_t k = t; k < c.keys && ok.load(); k += kPre) {
          const std::string r = make_req(true, k, val);
          int st = 0;
          if (send(fd, r.data(), r.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(r.size())) { std::perror("preload"); ok = false; break; }
          while (!(st = take_response(in))) {
            const ssize_t n = recv(fd, buf, sizeof buf, 0);
            if (n <= 0) { std::fputs("preload: connection lost\n", stderr); ok = false; break; }
            in.append(buf, static_cast<size_t>(n));
          }
          if (st != 0 && st != 201 && st != 200) { std::fprintf(stderr, "preload: status %d (is --mem-mb large enough?)\n", st); ok = false; }
          if (st == 0) break;
        }
        close(fd);
      });
    for (auto& t : pre) t.join();
    if (!ok.load()) return 1;
  }
  std::atomic<bool> go{false}, stop{false};
  std::vector<Result> res(static_cast<size_t>(c.threads));
  std::vector<std::thread> ts;
  for (int i = 0; i < c.threads; ++i) ts.emplace_back(worker, std::cref(c), i, std::ref(go), std::ref(stop), std::ref(res[static_cast<size_t>(i)]));
  go = true;
  std::this_thread::sleep_for(std::chrono::seconds(c.warm));
  const Wal w0 = scrape(c.port);
  std::this_thread::sleep_for(std::chrono::seconds(c.secs - c.warm));
  const Wal w1 = scrape(c.port);
  stop = true;
  for (auto& t : ts) t.join();
  std::vector<uint32_t> all;
  uint64_t ops = 0, errs = 0;
  for (auto& r : res) { all.insert(all.end(), r.lat.begin(), r.lat.end()); ops += r.ops; errs += r.errors; }
  std::sort(all.begin(), all.end());
  auto pct = [&](double p) { return all.empty() ? 0u : all[std::min(all.size() - 1, static_cast<size_t>(p * static_cast<double>(all.size())))]; };
  std::puts("threads,conns,keys,value_bytes,read_pct,secs,ops_per_s,p50_us,p99_us,p999_us,max_us,errors,wal_commits,wal_records,wal_fsyncs,wal_fsync_ns");
  std::printf("%d,%d,%zu,%zu,%d,%d,%.0f,%u,%u,%u,%u,%lu,%lu,%lu,%lu,%lu\n", c.threads, c.threads * c.conns, c.keys, c.vbytes, c.read_pct,
              c.secs - c.warm, static_cast<double>(ops) / (c.secs - c.warm), pct(0.50), pct(0.99), pct(0.999),
              all.empty() ? 0u : all.back(), static_cast<unsigned long>(errs),
              static_cast<unsigned long>(w1.commits - w0.commits), static_cast<unsigned long>(w1.records - w0.records),
              static_cast<unsigned long>(w1.fsyncs - w0.fsyncs), static_cast<unsigned long>(w1.fsync_ns - w0.fsync_ns));
  return errs ? 1 : 0;
}
