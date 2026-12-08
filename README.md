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
                               <data-dir>/shard-s.snap + .g.wal   META · LOCK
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
| `--data-dir DIR` | (none: in-memory only) | enables persistence; creates `META`, `LOCK`, and per shard `shard-<i>.snap` + `shard-<i>.<gen>.wal` |
| `--durability MODE` | `always` | `always`, `everysec` or `none` (below) |
| `--snapshot-kb N` | 65536 | compact a shard (snapshot + fresh log) once its log reaches max(N KiB, size of its last snapshot); `0` = never |
| `--max-batch N` | unlimited | requests per group commit; `1` = per-request fsync (benchmark baseline) |

Keys: percent-decoded, 1-256 bytes. Values: up to 1 MiB (413 if larger than a shard's memory share). Chunked requests: 501. When the cap is reached, older entries are evicted (CLOCK).

## Durability
| mode | a write is acknowledged when | `fdatasync` |
|---|---|---|
| `always` | on stable storage | once per batch, before the batch's replies are released |
| `everysec` | in the OS page cache | at most once a second |
| `none` | in the OS page cache | only at clean shutdown |

A *process* crash loses no acknowledged write in any mode; power loss can lose the unsynced tail in `everysec`/`none`. Recovery truncates and logs a torn tail
and refuses to start on any other damage (a damaged snapshot is never skipped); after a `write`/`fdatasync` failure the shard answers writes 503 until restart; a different `--shards` on an existing directory is refused.

## Evidence
Everything below is reproducible with the commands shown; raw outputs are committed under `bench/results/`. Benchmark numbers are medians of three full runs (`bench/summarize.py` regenerates every table from the raw files); crash results are from single runs.

### Crash consistency (`kill -9`)
```bash
for M in always everysec none; do python3 tests/crash_harness.py build/release/kvx --kills 500 --mode $M | tee bench/results/crash_$M.txt; done
python3 tests/crash_harness.py build/release/kvx --kills 100 --mode always --value-max 250000 --log-dir ~/kvx-crash-big | tee bench/results/crash_always_big.txt   # provokes real torn tails
```
Per-key single-writer clients; after each of the N kills every key must equal its last acknowledged write or the one in-flight write. SIGKILL kills the process, not the machine:
this validates write-ahead ordering, replay and torn-tail handling, not `fdatasync` itself. That run does not compact (`--snapshot-kb` defaults to 64 MiB), so it writes about 25 MB per kill: give it a real disk (`--log-dir`), not a RAM-backed `/tmp`.

| mode | kills | keys verified | in-flight applied / lost | torn tails recovered | **lost acknowledged writes** |
|---|---|---|---|---|---|
| always | 500 | 24,048 | 94 / 3,879 | 0 | **0** |
| everysec | 500 | 24,048 | 103 / 3,861 | 0 | **0** |
| none | 500 | 24,048 | 117 / 3,857 | 0 | **0** |
| always, large values (up to 250 KB; 100 kills) | 100 | 4,848 | 468 / 332 | 16 | **0** |

The three small-value runs never produced a torn tail; the large-value run did, 16 times, and every one was truncated and logged by recovery. All four runs exited cleanly on SIGTERM.


### Snapshots and compaction
Each shard periodically writes a snapshot of its live entries, starts a fresh log and deletes the old one (DESIGN.md section 4); recovery loads the snapshot and replays the short log, so disk use and restart time are bounded by about twice the live data instead of growing with write history.
Tested by a deterministic crash at each of the four protocol steps, corruption and leftover-file cases, injected write/fsync failures, and the `kill -9` harness with a tiny threshold so kills land inside compactions:
```bash
python3 tests/crash_harness.py build/release/kvx --kills 500 --snapshot-kb 8 --keys 20     # many compactions per run; also try --mode everysec / none
```
Crash safety with compaction (`bench/results/crash_snap_<mode>.txt`; 500 `kill -9`s per mode, 4 shards, 8 clients x 20 keys, `--snapshot-kb 8` so kills land inside compactions; single runs). "Interrupted compactions" counts shard recoveries that found and cleaned leftovers of a compaction cut short by the kill:

| mode | kills | keys verified | in-flight applied / lost | interrupted compactions | **lost acknowledged writes** |
|---|---|---|---|---|---|
| always | 500 | 80,160 | 110 / 3,859 | 21 | **0** |
| everysec | 500 | 80,160 | 111 / 3,863 | 20 | **0** |
| none | 500 | 80,160 | 132 / 3,849 | 16 | **0** |

As before, SIGKILL kills the process, not the machine, so this tests the protocol's ordering and recovery, not `fsync` or power loss.

Pause and restart time, on the benchmark laptop (`bench/snapshot_pause.sh`; raw: `bench/results/snapshot.csv`; **one run, not a median of three**). One shard, `everysec`, 128 B values, write-only, default `--snapshot-kb 65536`; "pause" is the last compaction, during which the shard serves nothing:

| keys held | snapshot size | compactions in the run | pause | restart (load snapshot + replay log) |
|---|---|---|---|---|
| 100,000 | 15.9 MB | 6 | 81 ms | 86 ms |
| 400,000 | 63.9 MB | 6 | 207 ms | 247 ms |
| 1,600,000 | 256.5 MB | 4 | 848 ms | 566 ms |

The pause is roughly 3-5 ms per MB of snapshot (it includes the `fsync`) and grows with the data, so one shard holding a quarter-gigabyte stalls for most of a second: this is the cost of the stop-the-world design (DECISIONS.md, ADR-15), and with several shards each pauses only for its own share while the others keep serving. Not measured: a pause with more than one shard, the effect on tail latency of requests that arrive during a pause, or a different disk.

### Benchmarks
```bash
cmake --preset release && cmake --build --preset release
for i in 1 2 3; do OUT=bench/results/run$i bench/run_all.sh /path/on/the/disk/you/care/about; done   # ~8 min per run
python3 bench/summarize.py     # median-of-runs tables, as below
taskset -c 2 build/release/bench_store 1000000 64 5 | tee bench/results/store.csv    # store vs std::unordered_map
```
Closed-loop load: 4 client threads x 32 connections, one request in flight per connection, uniform keys (100,000; the 16 KiB rows use 20,000), 64 B values unless stated; every key is preloaded first, then 2 s warm-up (discarded) and 10 s measured.
Latency is send-to-last-byte at the client; closed loops understate tail latency under overload, so compare rows, not absolutes. Machine (`bench/results/run*/env.txt`): AMD Ryzen 5 3450U laptop (4 cores / 8 threads, 2.1 GHz max), NVMe ext4, GCC 16.2.1, Linux 7.3.6. The server is pinned to CPUs 0-3, which are two physical cores (four SMT threads); the load generator gets the other two cores. Absolute numbers shifted by up to 30% between sessions on this laptop (boost/thermal), so read the ratios and ranges, not single figures. The `wal_*` columns of `matrix.csv` are server-side counters over the measured window only (preload excluded); table C's batch size is `wal_records / wal_commits` and mean fsync is `wal_fsync_ns / wal_fsyncs`. Repeat a run into another directory with `OUT=bench/results/run2 bench/run_all.sh ...` and report medians.

| A. shards (4 I/O threads, no WAL, 90% reads) | ops/s | p50 µs | p99 µs | p99.9 µs |
|---|---|---|---|---|
| 1 | 220,347 (218,948-289,984) | 535 | 1,499 | 3,880 |
| 2 | 219,742 (218,514-285,818) | 526 | 1,996 | 4,624 |
| 4 | 208,115 (206,065-217,392) | 521 | 2,326 | 4,699 |
| 8 | 189,274 (188,657-192,806) | 561 | 2,646 | 4,752 |

| B. I/O threads (4 shards, no WAL, 90% reads) | ops/s | p99 µs |
|---|---|---|
| 1 | 89,806 (89,529-98,275) | 2,662 |
| 2 | 159,641 (156,710-165,705) | 1,821 |
| 4 | 211,506 (210,014-215,969) | 2,112 |

| C. writes only, 4 shards, 2 I/O threads | ops/s | p99 µs | p99.9 µs | mean batch (records/commit) | mean fsync (µs) |
|---|---|---|---|---|---|
| no WAL | 157,448 (154,367-158,322) | 1,937 | 3,402 | - | - |
| `none` | 148,081 (144,000-151,981) | 1,995 | 3,356 | 8.4 | - |
| `everysec` | 143,579 (140,951-145,496) | 2,081 | 4,865 | 8.0 | 26,169 |
| `always` (group commit) | 58,026 (56,382-58,918) | 3,676 | 8,386 | 17.9 | 1,165 |
| `always --max-batch 1` (per-request fsync) | 2,819 (2,688-2,827) | 106,218 | 5,972,341 | 1.0 | 1,368 |
| **group-commit gain: always / always --max-batch 1** | **20.9x** (20.5-21.0) | | | | |

| C1. one shard + one I/O thread, writes only | ops/s | p99 µs | p99.9 µs | mean batch | mean fsync (µs) |
|---|---|---|---|---|---|
| `everysec` | 104,131 (104,066-105,301) | 2,288 | 25,842 | 53.3 | 35,852 |
| `always` (group commit) | 83,739 (83,250-84,480) | 3,408 | 9,203 | 62.6 | 640 |
| `always --max-batch 1` | 1,348 (1,342-1,353) | 166,722 | 179,678 | 1.0 | 723 |
| **group-commit gain** | **62.4x** (61.8-62.4) | | | | |

| C2. shards under `always` (2 I/O threads, writes only) | ops/s | p99 µs | records/commit | mean fsync (µs) |
|---|---|---|---|---|
| 1 | 63,042 (62,540-64,814) | 13,410 | 62.4 | 818 |
| 2 | 52,443 (51,423-53,459) | 21,703 | 35.6 | 1,254 |
| 4 | 58,026 (56,382-58,918) | 3,676 | 17.9 | 1,165 |
| 8 | 52,543 (49,938-53,226) | 9,827 | 9.0 | 1,286 |

| D. value size (4 shards, 2 I/O, no WAL, 90% reads) | ops/s | p99 µs |
|---|---|---|
| 64 B | 203,822 (199,746-203,832) | 1,421 |
| 1 KiB | 184,897 (183,264-185,029) | 1,614 |
| 16 KiB | 59,962 (59,552-60,032) | 4,269 |

| E. read share (4 shards, 2 I/O, no WAL, 64 B) | ops/s | p99 µs |
|---|---|---|
| 100% reads | 183,490 (182,483-193,543) | 1,593 |
| 50% reads | 171,206 (169,562-180,637) | 1,678 |
| 0% reads | 160,352 (157,215-170,169) | 1,795 |

| F. vs Redis-compatible server (SET, 128 clients, 64 B, same disk) | ops/s | p99 µs |
|---|---|---|
| KVX `always`, 1 shard + 1 I/O thread | 83,739 (83,250-84,480) | 3,408 |
| Valkey/Redis `appendfsync always` | 48,833 (48,146-48,871) | 4,631 |
| KVX `everysec`, 1 shard + 1 I/O thread | 104,131 (104,066-105,301) | 2,288 |
| Valkey/Redis `appendfsync everysec` | 66,667 (63,727-66,997) | 2,783 |

| G. store micro-benchmark (1,000,000 keys, 64 B values, one thread, median of 5) | insert ns | get-hit ns | 90/10 mixed ns | heap B/key |
|---|---|---|---|---|
| `std::unordered_map<string,string>` | 571 | 356 | 392 | 220 |
| KVX `Store` | 267 | 328 | 333 | 136 |
| KVX `Store`, capped at half the data (evicting) | 258 | 307 | 356 | n/a |

What the tables show, and what they do not:
* **Group commit** turns one fsync per request into one per batch: 21x more write throughput with 4 shards (17.9 records per commit) and 62x with one shard (62.6 per commit) than `--max-batch 1`. The `--max-batch 1` rows' tail latencies (seconds at p99.9 with 4 shards) are not meaningful: that mode scans the rings in a fixed order and serves one request per pass, which probably starves the later I/O thread; compare their throughput only.
* **Durability cost** (4 shards, no WAL = 100%): `none` 94%, `everysec` 91%, `always` 37%.
* **I/O threads scale** (1 to 4: 2.4x); **shards do not** on this workload (1 to 8: 220k to 189k). A request is cheap in the store (~0.3 us) and expensive in syscalls, so the HTTP path, not the store, is the bottleneck: 100% vs 0% reads differs by only 13%. With the server on only two physical cores, extra shard threads most likely just add scheduling overhead (not isolated by an experiment).
* **Per-shard WALs do not add durable throughput on one device** (C2): one shard is fastest (63k). More shards split the same load into smaller batches (62 to 9 records per commit) and concurrent fsyncs on one ext4/NVMe take about 1.5x longer each (0.8 to 1.3 ms).
* **`everysec` has a latency price**: its once-a-second fsync runs on the shard thread (26-36 ms mean), so with one shard its p99.9 is about 26 ms (C1) against a 2 ms p99; spread over 4 shards the stalls are shorter and rarer (C: p99.9 4.9 ms).

Caveats for F (KVX was faster in this run, but this is not a ranking): the Redis-compatible server (name and version in `redis.csv`) is measured with its own `*-benchmark` over RESP and KVX with its own HTTP load generator, so client and protocol costs differ; Redis executes commands on one thread, hence the
1-shard/1-I/O-thread KVX rows (KVX uses one more thread for I/O); both run on the same cores and disk. Treat it as a sanity comparison, not a ranking.

## Layout
```
src/util      fd wrapper, SPSC ring, eventfd notifier, CRC32C, hash, log      src/shard     shard threads, batch loop, WAL integration
src/net       epoll I/O thread (accept, buffers, backpressure)                 src/persist   WAL format + recovery, META/LOCK
src/http      incremental parser, routing, request execution                   src/store     hash table, CLOCK, memory cap, TTL
tests/        unit tests, shard stress (linearizability), functional, kill -9 harness      bench/  store micro-benchmark, load generator, matrix runner, summarizer
```
