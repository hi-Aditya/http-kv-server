# KVX

A persistent, concurrent HTTP key-value server in C++20: epoll I/O threads, shared-nothing sharded store with lock-free SPSC hand-off,
CLOCK eviction under a hard memory cap, TTL, and a per-shard write-ahead log with group commit and CRC-checked crash recovery.
No dependencies beyond the C++ standard library and Linux.

```
                 ┌──────────── I/O thread i  (epoll, SO_REUSEPORT listener) ────────────┐
  HTTP/1.1  ───▶ │ accept · recv · incremental parse · route · send · backpressure       │
  keep-alive     └───────┬───────────────────────────────────────────────▲──────────────┘
                         │ shard = (hash(key) · nshards) >> 64            │ SPSC completion ring
                         │ SPSC request ring, one per (io i, shard s)     │ + eventfd wake-up
                         ▼                                                │
                 ┌──────────────────── shard thread s ──────────────────────────────────┐
                 │ Store: chained table · CLOCK eviction · memory cap · TTL (lazy+sweep) │
                 │ batch:  apply ─▶ append to WAL ─▶ write (+fdatasync) ─▶ release replies │
                 └───────────────────────────────┬──────────────────────────────────────┘
                                                 ▼
                               <data-dir>/shard-s.wal      META (shards, seed) · LOCK
```
Design rationale, durability contract and failure modes: [`DESIGN.md`](DESIGN.md). One-paragraph decision records: [`DECISIONS.md`](DECISIONS.md).

## Build, test
```bash
cmake --preset release && cmake --build --preset release
ctest --preset release     # unit (parser, store, WAL), shard stress, functional x2 (1 and 3 I/O threads), 25-kill crash smoke
cmake --preset asan && cmake --build --preset asan && ctest --preset asan     # ASan + UBSan
cmake --preset tsan && cmake --build --preset tsan && ctest --preset tsan     # ThreadSanitizer
```
Needs a C++20 compiler (developed with GCC), CMake >= 3.21, Ninja, Python 3 (tests), Linux.

## Run
```bash
build/release/kvx --port 8080 --shards 4 --io-threads 2 --mem-mb 1024 --data-dir /var/lib/kvx --durability always
curl -X PUT --data-binary hello localhost:8080/kv/greeting           # 201 created / 200 replaced
curl -X PUT --data-binary tmp 'localhost:8080/kv/session?ttl=30'     # expires after 30 s
curl localhost:8080/kv/greeting                                      # 200 + value / 404
curl -X DELETE localhost:8080/kv/greeting                            # 204 / 404
curl localhost:8080/health ; curl localhost:8080/metrics             # Prometheus text
```
| flag | default | meaning |
|---|---|---|
| `--bind IPV4`, `--port N` | 127.0.0.1, 8080 | listen address (`--port 0` = ephemeral, printed on startup) |
| `--shards N` / `--io-threads N` | 4 / 1 | shard threads / I/O threads (with one I/O thread, the I/O thread can cap scaling) |
| `--mem-mb N` | 256 | hard cap for entries + bucket arrays, split evenly across shards |
| `--max-conns N`, `--idle-ms N` | 4096, 60000 | connection cap (503 beyond it), idle-connection timeout |
| `--ring-slots N` | max conns per I/O thread | request-ring size; smaller values shed load with 503 sooner |
| `--data-dir DIR` | (none: in-memory only) | enables the WAL; creates `META`, `LOCK`, `shard-<i>.wal` |
| `--durability MODE` | `always` | `always`, `everysec` or `none` (below) |
| `--max-batch N` | unlimited | requests per group commit; `1` = per-request fsync (benchmark baseline) |

Keys: percent-decoded, 1-256 bytes. Values: up to 1 MiB (413 if larger than a shard's memory share). Chunked requests: 501. When the cap is reached, older entries are evicted (CLOCK).

## Durability
| mode | a write is acknowledged when | `fdatasync` |
|---|---|---|
| `always` | on stable storage | once per batch, before the batch's replies are released |
| `everysec` | in the OS page cache | at most once a second |
| `none` | in the OS page cache | only at clean shutdown |

A *process* crash loses no acknowledged write in any mode; power loss can lose the unsynced tail in `everysec`/`none`. Recovery truncates and logs a torn tail
and refuses to start on any other damage; after a `write`/`fdatasync` failure the shard answers writes 503 until restart; a different `--shards` on an existing directory is refused.

## Evidence
Everything below is reproducible with the commands shown; raw outputs are committed under `bench/results/`. **Tables are templates until filled from those files.**

### Crash consistency (`kill -9`)
```bash
for M in always everysec none; do python3 tests/crash_harness.py build/release/kvx --kills 500 --mode $M | tee bench/results/crash_$M.txt; done
python3 tests/crash_harness.py build/release/kvx --kills 100 --mode always --value-max 250000 --log-dir ~/kvx-crash-big | tee bench/results/crash_always_big.txt   # provokes real torn tails
```
Per-key single-writer clients; after each of the N kills every key must equal its last acknowledged write or the one in-flight write. SIGKILL kills the process, not the machine:
this validates write-ahead ordering, replay and torn-tail handling, not `fdatasync` itself. The WAL is never compacted, so the large-value run writes about 25 MB per kill: give it a real disk (`--log-dir`), not a RAM-backed `/tmp`.

| mode | kills | keys verified | in-flight applied / lost | torn tails recovered | **lost acknowledged writes** |
|---|---|---|---|---|---|
| always | … | … | … | … | … |
| everysec | … | … | … | … | … |
| none | … | … | … | … | … |
| always, large values | … | … | … | … | … |

### Benchmarks
```bash
cmake --preset release && cmake --build --preset release
bench/run_all.sh /path/on/the/disk/you/care/about     # ~5 min; SRV_CPUS=0-3 CLI_CPUS=4-7 by default; writes bench/results/*
taskset -c 2 build/release/bench_store 1000000 64 5 | tee bench/results/store.csv    # store vs std::unordered_map
```
Closed-loop load: 4 client threads x 32 connections, one request in flight per connection, uniform keys (100,000; the 16 KiB rows use 20,000), 64 B values unless stated; every key is preloaded first, then 2 s warm-up (discarded) and 10 s measured.
Latency is send-to-last-byte at the client; closed loops understate tail latency under overload, so compare rows, not absolutes. Machine: `bench/results/env.txt`. The `wal_*` columns of `matrix.csv` are server-side counters over the measured window only (preload excluded); table C's batch size is `wal_records / wal_commits` and mean fsync is `wal_fsync_ns / wal_fsyncs`. Repeat a run into another directory with `OUT=bench/results/run2 bench/run_all.sh ...` and report medians.

| A. shards (4 I/O threads, no WAL, 90% reads) | ops/s | p50 µs | p99 µs | p99.9 µs |
|---|---|---|---|---|
| 1 / 2 / 4 / 8 shards | … | … | … | … |

| B. I/O threads (4 shards) | ops/s | p99 µs |
|---|---|---|
| 1 / 2 / 4 | … | … |

| C. writes only, 4 shards, 2 I/O threads | ops/s | p99 µs | mean batch (records/commit) | mean fsync (µs) |
|---|---|---|---|---|
| no WAL | … | … | – | – |
| `none` | … | … | … | … |
| `everysec` | … | … | … | … |
| `always` (group commit) | … | … | … | … |
| `always --max-batch 1` (per-request fsync) | … | … | 1 | … |
| **group-commit gain Z = always / always --max-batch 1** | **…×** | | | |

| C2. shards under `always` (2 I/O threads, writes only) | ops/s | p99 µs | records/commit |
|---|---|---|---|
| 1 / 2 / 4 / 8 shards | … | … | … |

| D. value size / E. read share (4 shards, 2 I/O, no WAL) | ops/s | p99 µs |
|---|---|---|
| 64 B / 1 KiB / 16 KiB values (90% reads) | … | … |
| 100% / 50% / 0% reads (64 B) | … | … |

| F. vs Redis/Valkey (SET, 128 clients, 64 B, same disk) | ops/s | p99 |
|---|---|---|
| KVX `always`, 1 shard + 1 I/O thread | … | … |
| Redis/Valkey `appendfsync always` | … | … |
| KVX `everysec`, 1 shard + 1 I/O thread | … | … |
| Redis/Valkey `appendfsync everysec` | … | … |

Caveats for F: the Redis-compatible server (name and version in `redis.csv`) is measured with its own `*-benchmark` over RESP and KVX with its own HTTP load generator, so client and protocol costs differ; Redis executes commands on one thread, hence the
1-shard/1-I/O-thread KVX rows (KVX uses one more thread for I/O); both run on the same cores and disk. Treat it as a sanity comparison, not a ranking.

## Layout
```
src/util      fd wrapper, SPSC ring, eventfd notifier, CRC32C, hash, log      src/shard     shard threads, batch loop, WAL integration
src/net       epoll I/O thread (accept, buffers, backpressure)                 src/persist   WAL format + recovery, META/LOCK
src/http      incremental parser, routing, request execution                   src/store     hash table, CLOCK, memory cap, TTL
tests/        unit tests, shard stress (linearizability), functional, kill -9 harness      bench/  store micro-benchmark, load generator, matrix runner
```
