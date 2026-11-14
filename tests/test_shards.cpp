// The concurrency stress test. Threads play the role of I/O threads against a real ShardSet
// (same rings, notifier and sleep protocol the server uses). Each key has exactly one writer
// thread, so its history is a total order of operations 1..N: op n is a delete if n % 5 == 0,
// otherwise a put of the value n; the state after op m is therefore a pure function of m.
// Every thread also reads other threads' keys, and each read must be explainable by some m in
// [last op acknowledged before the read began, last op issued before it ended] and must never
// go backwards for the same reader (per-key linearizability for single-writer registers).
// Run under TSan for the data-race half of the claim.
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "shard/shard.hpp"

using namespace kvx;

static std::atomic<int> g_fail{0};
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

constexpr size_t kShards = 3, kThreads = 4, kKeys = 16, kDepth = 8;  // kDepth requests in flight per thread
static int g_iters = 1500;  // iterations per thread; each issues kDepth writes then kDepth reads

static long state_after(long m) { return m % 5 == 0 ? -1 : m; }  // -1 = absent

struct KeyHist { std::atomic<long> issued{0}, acked{0}; };
static KeyHist g_hist[kThreads][kKeys];
static std::atomic<unsigned long> g_full{0}, g_waits{0};

struct Call {
  http::Op op;
  std::string key, val, out;  // out: the shard appends the HTTP response here
  size_t u = 0, k = 0;
  long n = 0, a = 0;  // write: op number; read: last acked op before the read began
  bool done = false;
};

// What an I/O thread does with a batch of requests: submit them all (when a ring is full, kick
// the shard, reap completions and retry), then sleep with the announce / re-check / wait protocol
// until every completion has arrived.
static void run_calls(ShardSet& ss, size_t io, std::vector<Call>& calls) {
  size_t remaining = calls.size();
  auto reap = [&] {
    ss.poll_done(io, [&](void* tag) { static_cast<Call*>(tag)->done = true; --remaining; });
  };
  for (Call& c : calls) {
    c.done = false;
    const size_t shard = ss.route(c.key);
    Req r{&c, &c.out, {c.op, 0, c.key}, c.val, true};
    while (!ss.submit(io, shard, r)) { ++g_full; ss.kick(shard); reap(); std::this_thread::yield(); }
    ss.kick(shard);
  }
  Notifier& nt = ss.io_notifier(io);
  while (true) {
    reap();
    if (remaining == 0) return;
    nt.announce_sleep();
    if (ss.done_pending(io)) { nt.cancel_sleep(); continue; }
    pollfd p{nt.fd(), POLLIN, 0};
    ++g_waits;
    if (poll(&p, 1, 10000) == 0) { std::fputs("FAIL: no completion in 10 s (lost wake-up?)\n", stderr); _exit(1); }
    nt.cancel_sleep();
    nt.drain();
  }
}

static int status_of(const std::string& resp) { return std::atoi(resp.c_str() + 9); }
static std::string body_of(const std::string& resp) { return resp.substr(resp.find("\r\n\r\n") + 4); }
static std::string key_name(size_t t, size_t k) { return "w" + std::to_string(t) + "k" + std::to_string(k); }

static void worker(ShardSet& ss, size_t t) {
  std::mt19937 rng(static_cast<unsigned>(t) * 7919 + 1);
  long lo[kThreads][kKeys] = {};  // this reader's previous match per key
  std::vector<size_t> order(kKeys);
  for (size_t i = 0; i < kKeys; ++i) order[i] = i;
  std::vector<Call> calls(kDepth);
  for (int it = 0; it < g_iters; ++it) {
    // Writes: kDepth distinct keys of mine, so each key still has one op in flight at a time.
    std::shuffle(order.begin(), order.end(), rng);
    for (size_t i = 0; i < kDepth; ++i) {
      Call& c = calls[i];
      c.k = order[i];
      c.n = ++g_hist[t][c.k].issued;  // single writer: this is the op number
      c.key = key_name(t, c.k);
      c.op = c.n % 5 == 0 ? http::Op::Del : http::Op::Put;
      c.val = c.op == http::Op::Put ? std::to_string(c.n) : "";
      c.out.clear();
    }
    run_calls(ss, t, calls);
    for (Call& c : calls) {
      const int st = status_of(c.out);
      CHECK(c.op == http::Op::Del ? (st == 204 || st == 404) : (st == 201 || st == 200));
      g_hist[t][c.k].acked.store(c.n);
    }
    // Reads of anyone's keys (possibly the same key twice).
    for (Call& c : calls) {
      c.u = rng() % kThreads;
      c.k = rng() % kKeys;
      c.op = http::Op::Get;
      c.key = key_name(c.u, c.k);
      c.val.clear();
      c.out.clear();
      c.a = g_hist[c.u][c.k].acked.load();
    }
    run_calls(ss, t, calls);
    for (Call& c : calls) {
      const long b = g_hist[c.u][c.k].issued.load();  // at or after the read ended
      const int st = status_of(c.out);
      CHECK(st == 200 || st == 404);
      const long r = st == 404 ? -1 : std::atol(body_of(c.out).c_str());
      long match = -2;
      for (long m = std::max(c.a, lo[c.u][c.k]); m <= b; ++m)
        if (state_after(m) == r) { match = m; break; }
      if (match == -2) {
        std::printf("FAIL: key %zu/%zu read %ld, valid ops [%ld, %ld], reader floor %ld\n", c.u, c.k, r, c.a, b, lo[c.u][c.k]);
        ++g_fail;
      } else {
        lo[c.u][c.k] = std::max(lo[c.u][c.k], match);
      }
    }
    if (rng() % 16 == 0) std::this_thread::sleep_for(std::chrono::microseconds(rng() % 300));  // let shards sleep
  }
}

int main(int argc, char** argv) {
  if (argc > 1) g_iters = std::atoi(argv[1]);
  ShardSet::Options o;
  o.shards = kShards; o.io_threads = kThreads;
  o.req_slots = 4;          // smaller than kDepth: the ring-full path is exercised constantly
  o.done_slots = kDepth;    // sizing rule: >= requests in flight per I/O thread
  o.mem_limit = 64u << 20;            // no evictions: the model assumes every write sticks
  o.seed = 99;
  ShardSet ss(o);
  ss.start();
  std::vector<std::thread> ts;
  for (size_t t = 0; t < kThreads; ++t) ts.emplace_back(worker, std::ref(ss), t);
  for (auto& t : ts) t.join();

  // Quiescent: every key must now equal the state after its last op, exactly.
  std::vector<Call> fin(1);
  for (size_t t = 0; t < kThreads; ++t)
    for (size_t k = 0; k < kKeys; ++k) {
      fin[0].op = http::Op::Get; fin[0].key = key_name(t, k); fin[0].out.clear();
      run_calls(ss, 0, fin);
      const long want = state_after(g_hist[t][k].issued.load());
      CHECK(want == -1 ? status_of(fin[0].out) == 404
                       : (status_of(fin[0].out) == 200 && std::atol(body_of(fin[0].out).c_str()) == want));
    }
  uint64_t total = 0, depth = 0;
  for (size_t s = 0; s < kShards; ++s) { total += ss.snapshot(s).requests; depth += ss.snapshot(s).queue_depth; }
  CHECK(total == kThreads * static_cast<uint64_t>(g_iters) * kDepth * 2 + kThreads * kKeys);
  CHECK(depth == 0);
  ss.stop();
  std::printf("%s: %zu threads x %d iterations x %zu in flight, %lu ring-full retries, %lu sleeps\n",
              g_fail ? "FAILED" : "all shard stress tests passed", kThreads, g_iters, kDepth,
              g_full.load(), g_waits.load());
  return g_fail ? 1 : 0;
}
