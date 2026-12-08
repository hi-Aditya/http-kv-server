#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <span>
#include <string>

namespace kvx {

// Single-writer counter readable from any thread: relaxed load + store, no lock prefix.
struct Counter {
  std::atomic<uint64_t> v{0};
  void inc(uint64_t n = 1) { v.store(v.load(std::memory_order_relaxed) + n, std::memory_order_relaxed); }
  void set(uint64_t x) { v.store(x, std::memory_order_relaxed); }
  uint64_t get() const { return v.load(std::memory_order_relaxed); }
};

// One per I/O thread (that thread is the only writer).
struct Metrics {
  Counter requests, bad_requests, overloaded;
  Counter conns_accepted, conns_rejected, conns_idle_closed, conns_active;
};

// Published by each shard thread after every batch.
struct ShardSnapshot {
  uint64_t keys = 0, mem_used = 0, mem_limit = 0, evictions = 0, expired = 0, requests = 0, queue_depth = 0;
  uint64_t wal_commits = 0, wal_records = 0, wal_bytes = 0, wal_syncs = 0, wal_sync_ns = 0, read_only = 0;
  uint64_t wal_size = 0, snapshots = 0, snapshot_failures = 0, snapshot_ns = 0, snapshot_last_ns = 0, snapshot_last_bytes = 0;
};

inline void render_metrics(std::string& out, std::span<const Metrics> io, std::span<const ShardSnapshot> sh) {
  auto line = [&](const char* name, const char* type, uint64_t v) {
    out += "# TYPE "; out += name; out += ' '; out += type; out += '\n';
    out += name; out += ' '; out += std::to_string(v); out += '\n';
  };
  auto sum_io = [&](Counter Metrics::*f) { uint64_t t = 0; for (const Metrics& m : io) t += (m.*f).get(); return t; };
  auto sum_sh = [&](uint64_t ShardSnapshot::*f) { uint64_t t = 0; for (const ShardSnapshot& s : sh) t += s.*f; return t; };
  line("kvx_requests_total", "counter", sum_io(&Metrics::requests));
  line("kvx_bad_requests_total", "counter", sum_io(&Metrics::bad_requests));
  line("kvx_overloaded_total", "counter", sum_io(&Metrics::overloaded));
  line("kvx_connections_accepted_total", "counter", sum_io(&Metrics::conns_accepted));
  line("kvx_connections_rejected_total", "counter", sum_io(&Metrics::conns_rejected));
  line("kvx_connections_idle_closed_total", "counter", sum_io(&Metrics::conns_idle_closed));
  line("kvx_connections_active", "gauge", sum_io(&Metrics::conns_active));
  line("kvx_keys", "gauge", sum_sh(&ShardSnapshot::keys));
  line("kvx_memory_used_bytes", "gauge", sum_sh(&ShardSnapshot::mem_used));
  line("kvx_memory_limit_bytes", "gauge", sum_sh(&ShardSnapshot::mem_limit));
  line("kvx_evictions_total", "counter", sum_sh(&ShardSnapshot::evictions));
  line("kvx_expired_total", "counter", sum_sh(&ShardSnapshot::expired));
  line("kvx_wal_commits_total", "counter", sum_sh(&ShardSnapshot::wal_commits));  // records/commits = mean group-commit size
  line("kvx_wal_records_total", "counter", sum_sh(&ShardSnapshot::wal_records));
  line("kvx_wal_bytes_total", "counter", sum_sh(&ShardSnapshot::wal_bytes));
  line("kvx_wal_fsyncs_total", "counter", sum_sh(&ShardSnapshot::wal_syncs));
  line("kvx_wal_fsync_nanoseconds_total", "counter", sum_sh(&ShardSnapshot::wal_sync_ns));  // / fsyncs = mean fsync time
  line("kvx_shards_read_only", "gauge", sum_sh(&ShardSnapshot::read_only));
  line("kvx_wal_size_bytes", "gauge", sum_sh(&ShardSnapshot::wal_size));  // current logs: bounded by compaction
  line("kvx_snapshots_total", "counter", sum_sh(&ShardSnapshot::snapshots));
  line("kvx_snapshot_failures_total", "counter", sum_sh(&ShardSnapshot::snapshot_failures));
  line("kvx_snapshot_nanoseconds_total", "counter", sum_sh(&ShardSnapshot::snapshot_ns));  // time shards were paused
  uint64_t longest = 0;
  for (const ShardSnapshot& s : sh) longest = std::max(longest, s.snapshot_last_ns);
  line("kvx_snapshot_last_nanoseconds_max", "gauge", longest);  // longest most-recent pause of any shard
  line("kvx_snapshot_last_bytes", "gauge", sum_sh(&ShardSnapshot::snapshot_last_bytes));
  out += "# TYPE kvx_shard_requests_total counter\n# TYPE kvx_shard_queue_depth gauge\n";
  for (size_t i = 0; i < sh.size(); ++i) {
    const std::string l = "{shard=\"" + std::to_string(i) + "\"} ";
    out += "kvx_shard_requests_total" + l + std::to_string(sh[i].requests) + '\n';
    out += "kvx_shard_queue_depth" + l + std::to_string(sh[i].queue_depth) + '\n';
  }
}

}  // namespace kvx
