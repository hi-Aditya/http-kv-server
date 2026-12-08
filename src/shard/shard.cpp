#include "shard/shard.hpp"

#include <poll.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <optional>
#include <stdexcept>

#include "persist/shard_log.hpp"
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
  Shard(ShardSet& set, size_t id, const StoreConfig& cfg, const std::string& data_dir, wal::Durability dur, uint64_t snap_min)
      : set_(set), id_(id), store_(cfg), snap_min_(snap_min), touched_(set.nio_, 0) {
    done_.reserve(kBatchPerRing * set.nio_);
    if (!data_dir.empty()) recover(data_dir, dur);
    publish();  // so the limit and the recovered state are visible before the first request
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
            expired_.load(std::memory_order_relaxed), requests_.load(std::memory_order_relaxed), depth,
            wal_commits_.load(std::memory_order_relaxed), wal_records_.load(std::memory_order_relaxed),
            wal_bytes_.load(std::memory_order_relaxed), wal_syncs_.load(std::memory_order_relaxed),
            wal_sync_ns_.load(std::memory_order_relaxed), read_only_.load(std::memory_order_relaxed),
            wal_size_.load(std::memory_order_relaxed), snapshots_.load(std::memory_order_relaxed),
            snapshot_failures_.load(std::memory_order_relaxed), snapshot_ns_.load(std::memory_order_relaxed),
            snapshot_last_ns_.load(std::memory_order_relaxed), snapshot_last_bytes_.load(std::memory_order_relaxed)};
  }

  Notifier notifier;

 private:
  // Loads the snapshot and replays the log into the store. A put whose expiry has passed is a
  // delete: it supersedes any older value of the key. Entries the store refuses (e.g. restarted
  // with a smaller --mem-mb) are counted and skipped; nothing on disk is rewritten here except
  // torn-tail truncation and leftovers of an interrupted compaction.
  void recover(const std::string& dir, wal::Durability dur) {
    const int64_t now = clock_ms(CLOCK_REALTIME);
    uint64_t skipped = 0;
    log_.emplace(ShardFiles{dir, id_}, dur, [&](const wal::Record& r) {
      if (r.type == wal::Type::Del || (r.expire_ms != 0 && r.expire_ms <= now)) { store_.del(r.key, now); return; }
      const PutResult pr = store_.put(r.key, r.value, r.expire_ms ? r.expire_ms - now : 0, now);
      if (pr == PutResult::TooLarge || pr == PutResult::NoMemory) ++skipped;
    });
    const wal::RecoveryInfo& ri = wal().recovery();
    KVX_INFO("shard %zu: recovered generation %lu: %lu snapshot entries + %lu log records%s%s, %zu keys%s", id_,
             static_cast<unsigned long>(log_->generation()), static_cast<unsigned long>(log_->snapshot_entries()),
             static_cast<unsigned long>(ri.records), ri.torn_reason ? ", truncated torn tail: " : "", ri.torn_reason ? ri.torn_reason : "",
             store_.stats().keys, skipped ? " (some entries did not fit the memory limit)" : "");
    trigger_ = std::max<uint64_t>(snap_min_, log_->snapshot_bytes());
  }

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
    if (log_) {
      const wal::Stats& w = wal().stats();
      wal_commits_.store(w.commits, std::memory_order_relaxed);
      wal_records_.store(w.records, std::memory_order_relaxed);
      wal_bytes_.store(w.bytes, std::memory_order_relaxed);
      wal_syncs_.store(w.syncs, std::memory_order_relaxed);
      wal_sync_ns_.store(w.sync_ns, std::memory_order_relaxed);
      read_only_.store(w.latched, std::memory_order_relaxed);
      wal_size_.store(wal().size(), std::memory_order_relaxed);
      snapshots_.store(snaps_, std::memory_order_relaxed);
      snapshot_failures_.store(snap_failures_, std::memory_order_relaxed);
      snapshot_ns_.store(snap_ns_, std::memory_order_relaxed);
      snapshot_last_ns_.store(snap_last_ns_, std::memory_order_relaxed);
      snapshot_last_bytes_.store(log_->snapshot_bytes(), std::memory_order_relaxed);
    }
  }

  // Group commit: drain a batch, apply it, append the batch's mutations to the WAL, make them
  // durable with ONE write (+ one fdatasync in `always` mode), and only then release the batch's
  // responses. If the commit fails, every write of the batch is answered 503 instead (the log is
  // latched, so the shard is read-only from now on). Note the failed batch's writes stay applied
  // in memory: they are never acknowledged, but a later read in this process may observe them.
  size_t run_batch() {
    const int64_t wall = clock_ms(CLOCK_REALTIME);
    const bool read_only = log_ && wal().latched();
    size_t n = 0;
    for (size_t io = 0; io < set_.nio_; ++io) {
      SpscRing<Req>& ring = *set_.req_[io * set_.n_ + id_];
      Req r;
      for (int k = 0; k < kBatchPerRing && n < set_.max_batch_ && ring.pop(r); ++k, ++n) {
        const http::Mutation m = http::execute(store_, r.call, r.value, r.keep_alive, wall, read_only, *r.out);
        if (log_ && m.kind == http::Mutation::Put) wal().put(r.call.key, r.value, m.expire_ms);
        else if (log_ && m.kind == http::Mutation::Del) wal().del(r.call.key);
        done_.push_back({io, r.tag, r.out, r.keep_alive, m.kind != http::Mutation::None});
      }
    }
    if (n == 0) return 0;
    if (log_ && wal().pending() > 0 && !wal().commit(clock_ms(CLOCK_MONOTONIC))) {
      for (const Pending& d : done_)
        if (d.mutated) {
          d.out->clear();
          http::append_response(*d.out, 503, "durability failure: shard is read-only\n", d.keep_alive);
        }
    }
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

  // Stop-the-world compaction between batches: the batch's responses are already released and no
  // request is being served, so the store is quiescent while ShardLog writes it out. The pause is
  // proportional to this shard's share of --mem-mb (measured: kvx_snapshot_last_nanoseconds_max).
  void maybe_compact() {
    if (!log_ || snap_min_ == 0 || wal().latched() || wal().size() < trigger_) return;
    const uint64_t before = wal().size();
    const int64_t wall = clock_ms(CLOCK_REALTIME);
    const auto t0 = std::chrono::steady_clock::now();
    const ShardLog::Compaction r = log_->compact([&](const ShardLog::Sink& sink) { store_.for_each(wall, sink); });
    snap_last_ns_ = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    snap_ns_ += snap_last_ns_;
    if (r == ShardLog::Compaction::Done) {
      ++snaps_;
      trigger_ = std::max<uint64_t>(snap_min_, log_->snapshot_bytes());
      KVX_INFO("shard %zu: snapshot generation %lu: %lu bytes, log was %lu bytes, paused %.1f ms", id_, static_cast<unsigned long>(log_->generation()),
               static_cast<unsigned long>(log_->snapshot_bytes()), static_cast<unsigned long>(before), static_cast<double>(snap_last_ns_) / 1e6);
    } else {
      ++snap_failures_;  // Aborted: try again after another threshold of log growth; Latched: the log's own latch stops writes
      trigger_ = before + std::max<uint64_t>(snap_min_, log_->snapshot_bytes());
    }
    publish();
  }

  void loop() {
    int64_t last_sweep = clock_ms(CLOCK_MONOTONIC);
    for (;;) {
      const size_t n = run_batch();
      maybe_compact();
      const int64_t now = clock_ms(CLOCK_MONOTONIC);
      if (now - last_sweep >= 10) {  // active expiry: <= 1024 buckets per 10 ms
        last_sweep = now;
        if (store_.has_ttl()) { store_.sweep(clock_ms(CLOCK_REALTIME), 1024); publish(); }
      }
      if (log_) wal().maybe_sync(now);  // everysec: also covers an idle shard (see the poll timeout below)
      if (n) continue;
      if (stop_.load(std::memory_order_seq_cst)) break;  // queues empty and producers have quiesced
      notifier.announce_sleep();
      if (stop_.load(std::memory_order_seq_cst) || requests_pending()) { notifier.cancel_sleep(); continue; }
      publish();
      pollfd pfd{notifier.fd(), POLLIN, 0};
      int timeout = store_.has_ttl() ? 10 : -1;  // TTL entries need the sweep tick
      if (log_) {
        const int t = wal().ms_until_sync(now);  // everysec: wake in time for the next fdatasync
        if (t >= 0 && (timeout < 0 || t < timeout)) timeout = t;
      }
      const int rc = poll(&pfd, 1, timeout);
      notifier.cancel_sleep();
      if (rc > 0) notifier.drain();
    }
    if (log_) { wal().final_sync(); publish(); }
  }

  ShardSet& set_;
  const size_t id_;
  Store store_;
  std::atomic<bool> stop_{false};
  std::thread thread_;
  struct Pending { size_t io; void* tag; std::string* out; bool keep_alive, mutated; };
  std::vector<Pending> done_;  // the batch being released
  wal::Wal& wal() { return log_->wal(); }
  std::optional<ShardLog> log_;
  uint64_t snap_min_, trigger_ = 0;  // compact when the log reaches trigger_ bytes (0 = never)
  uint64_t snaps_ = 0, snap_failures_ = 0, snap_ns_ = 0, snap_last_ns_ = 0;
  std::vector<char> touched_;
  std::atomic<uint64_t> keys_{0}, mem_used_{0}, mem_limit_{0}, evictions_{0}, expired_{0}, requests_{0};
  std::atomic<uint64_t> wal_commits_{0}, wal_records_{0}, wal_bytes_{0}, wal_syncs_{0}, wal_sync_ns_{0}, read_only_{0};
  std::atomic<uint64_t> wal_size_{0}, snapshots_{0}, snapshot_failures_{0}, snapshot_ns_{0}, snapshot_last_ns_{0}, snapshot_last_bytes_{0};
};

ShardSet::ShardSet(const Options& opt) : n_(opt.shards), nio_(opt.io_threads), max_batch_(opt.max_batch), seed_(opt.seed) {
  if (n_ == 0 || nio_ == 0 || max_batch_ == 0) throw std::invalid_argument("need at least one shard and one I/O thread");
  const size_t per_shard = opt.mem_limit / n_;
  if (per_shard < kMinShardMem) throw std::invalid_argument("memory limit too small for this many shards (64 KiB each)");
  for (size_t io = 0; io < nio_; ++io) {
    io_notif_.push_back(std::make_unique<Notifier>());
    for (size_t s = 0; s < n_; ++s) req_.push_back(std::make_unique<SpscRing<Req>>(opt.req_slots));
  }
  for (size_t s = 0; s < n_; ++s)
    for (size_t io = 0; io < nio_; ++io) done_.push_back(std::make_unique<SpscRing<Done>>(opt.done_slots));
  for (size_t s = 0; s < n_; ++s)
    shards_.push_back(std::make_unique<Shard>(*this, s, StoreConfig{per_shard, seed_}, opt.data_dir, opt.durability, opt.snapshot_bytes));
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
