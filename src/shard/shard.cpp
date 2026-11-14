#include "shard/shard.hpp"

#include <poll.h>

#include <cstdlib>
#include <ctime>
#include <stdexcept>

#include "util/hash.hpp"
#include "util/log.hpp"

namespace kvx {
namespace {
constexpr int kBatchPerRing = 64;  // fairness bound per ring per pass
constexpr size_t kMinShardMem = 64 * 1024;

int64_t clock_ms(clockid_t id) {
  timespec ts;
  clock_gettime(id, &ts);
  return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
}  // namespace

class ShardSet::Shard {
 public:
  Shard(ShardSet& set, size_t id, const StoreConfig& cfg)
      : set_(set), id_(id), store_(cfg), touched_(set.nio_, 0) {
    done_.reserve(kBatchPerRing * set.nio_);
    publish();  // so the limit is visible before the first request
  }

  void start() { thread_ = std::thread([this] { loop(); }); }
  void request_stop() {
    stop_.store(true, std::memory_order_seq_cst);  // seq_cst: pairs with announce_sleep + re-check
    notifier.notify();
  }
  void join() { if (thread_.joinable()) thread_.join(); }
  ShardSnapshot snapshot() const {
    size_t depth = 0;
    for (size_t io = 0; io < set_.nio_; ++io) depth += set_.req_[io * set_.n_ + id_]->size_approx();
    return {keys_.load(std::memory_order_relaxed), mem_used_.load(std::memory_order_relaxed),
            mem_limit_.load(std::memory_order_relaxed), evictions_.load(std::memory_order_relaxed),
            expired_.load(std::memory_order_relaxed), requests_.load(std::memory_order_relaxed), depth};
  }

  Notifier notifier;

 private:
  bool requests_pending() const {
    for (size_t io = 0; io < set_.nio_; ++io)
      if (!set_.req_[io * set_.n_ + id_]->empty_seq_cst()) return true;
    return false;
  }

  void publish() {
    const Store::Stats s = store_.stats();
    keys_.store(s.keys, std::memory_order_relaxed);
    mem_used_.store(s.mem_used, std::memory_order_relaxed);
    mem_limit_.store(s.mem_limit, std::memory_order_relaxed);
    evictions_.store(s.evictions, std::memory_order_relaxed);
    expired_.store(s.expired, std::memory_order_relaxed);
  }

  // Drain a batch, apply it, publish stats, then release every response. M4 inserts the WAL
  // append + fsync between "apply" and "release" (group commit).
  size_t run_batch() {
    const int64_t wall = clock_ms(CLOCK_REALTIME);
    size_t n = 0;
    for (size_t io = 0; io < set_.nio_; ++io) {
      SpscRing<Req>& ring = *set_.req_[io * set_.n_ + id_];
      Req r;
      for (int k = 0; k < kBatchPerRing && ring.pop(r); ++k, ++n) {
        http::execute(store_, r.call, r.value, r.keep_alive, wall, *r.out);
        done_.push_back({io, r.tag});
      }
    }
    if (n == 0) return 0;
    requests_.store(requests_.load(std::memory_order_relaxed) + n, std::memory_order_relaxed);
    publish();  // before release: a client that saw its response also sees stats that include it
    for (const auto& d : done_) {
      if (!set_.done_[id_ * set_.nio_ + d.io]->push(Done{d.tag})) {  // sizing rule makes this impossible
        KVX_WARN("shard %zu: completion ring full (invariant violated)", id_);
        std::abort();
      }
      touched_[d.io] = 1;
    }
    done_.clear();
    for (size_t io = 0; io < set_.nio_; ++io)
      if (touched_[io]) { touched_[io] = 0; set_.io_notif_[io]->notify(); }
    return n;
  }

  void loop() {
    int64_t last_sweep = clock_ms(CLOCK_MONOTONIC);
    for (;;) {
      const size_t n = run_batch();
      const int64_t now = clock_ms(CLOCK_MONOTONIC);
      if (now - last_sweep >= 10) {  // active expiry: <= 1024 buckets per 10 ms
        last_sweep = now;
        if (store_.has_ttl()) { store_.sweep(clock_ms(CLOCK_REALTIME), 1024); publish(); }
      }
      if (n) continue;
      if (stop_.load(std::memory_order_seq_cst)) break;  // queues empty and producers have quiesced
      notifier.announce_sleep();
      if (stop_.load(std::memory_order_seq_cst) || requests_pending()) { notifier.cancel_sleep(); continue; }
      publish();
      pollfd pfd{notifier.fd(), POLLIN, 0};
      const int rc = poll(&pfd, 1, store_.has_ttl() ? 10 : -1);  // TTL entries need the sweep tick
      notifier.cancel_sleep();
      if (rc > 0) notifier.drain();
    }
  }

  ShardSet& set_;
  const size_t id_;
  Store store_;
  std::atomic<bool> stop_{false};
  std::thread thread_;
  struct Pending { size_t io; void* tag; };
  std::vector<Pending> done_;  // the batch being released
  std::vector<char> touched_;
  std::atomic<uint64_t> keys_{0}, mem_used_{0}, mem_limit_{0}, evictions_{0}, expired_{0}, requests_{0};
};

ShardSet::ShardSet(const Options& opt) : n_(opt.shards), nio_(opt.io_threads), seed_(opt.seed) {
  if (n_ == 0 || nio_ == 0) throw std::invalid_argument("need at least one shard and one I/O thread");
  const size_t per_shard = opt.mem_limit / n_;
  if (per_shard < kMinShardMem) throw std::invalid_argument("memory limit too small for this many shards (64 KiB each)");
  for (size_t io = 0; io < nio_; ++io) {
    io_notif_.push_back(std::make_unique<Notifier>());
    for (size_t s = 0; s < n_; ++s) req_.push_back(std::make_unique<SpscRing<Req>>(opt.req_slots));
  }
  for (size_t s = 0; s < n_; ++s)
    for (size_t io = 0; io < nio_; ++io) done_.push_back(std::make_unique<SpscRing<Done>>(opt.done_slots));
  for (size_t s = 0; s < n_; ++s) shards_.push_back(std::make_unique<Shard>(*this, s, StoreConfig{per_shard, seed_}));
}

ShardSet::~ShardSet() { stop(); }

void ShardSet::start() {
  if (started_) return;
  started_ = true;
  for (auto& s : shards_) s->start();
}

void ShardSet::stop() {
  if (!started_) return;
  started_ = false;
  for (auto& s : shards_) s->request_stop();
  for (auto& s : shards_) s->join();
}

size_t ShardSet::route(std::string_view key) const {
  // High bits pick the shard; the store uses the low bits for its buckets.
  return static_cast<size_t>((static_cast<__uint128_t>(hash_bytes(key, seed_)) * n_) >> 64);
}

void ShardSet::kick(size_t shard) { shards_[shard]->notifier.notify(); }

bool ShardSet::done_pending(size_t io) const {
  for (size_t s = 0; s < n_; ++s)
    if (!done_[s * nio_ + io]->empty_seq_cst()) return true;
  return false;
}

ShardSnapshot ShardSet::snapshot(size_t shard) const { return shards_[shard]->snapshot(); }

}  // namespace kvx
