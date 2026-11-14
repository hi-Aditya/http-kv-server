# KVX

A persistent, concurrent HTTP key-value server in C++20 (epoll, sharded store, per-shard WAL).
Work in progress, built milestone by milestone; see `DECISIONS.md`. Current state: **M4** (epoll I/O threads + shared-nothing shard threads over SPSC rings, capped CLOCK store with TTL, per-shard WAL with group commit and crash recovery).

## Build and test
```bash
cmake --preset release && cmake --build --preset release
ctest --preset release                      # unit, WAL, shard stress, functional (1 and 3 I/O threads), 25-kill crash smoke
cmake --preset asan && cmake --build --preset asan && ctest --preset asan
cmake --preset tsan && cmake --build --preset tsan && ctest --preset tsan
scripts/loc.sh                              # source-size budget check
```

## Run
```bash
build/release/kvx --port 8080 [--bind 127.0.0.1] [--max-conns 4096] [--idle-ms 60000] [--mem-mb 256] [--shards 4] [--io-threads 1] [--ring-slots N]
       [--data-dir DIR] [--durability always|everysec|none] [--max-batch N]
curl -X PUT --data-binary hello localhost:8080/kv/greeting   # 201 new / 200 overwrite
curl localhost:8080/kv/greeting                              # 200 value / 404
curl -X DELETE localhost:8080/kv/greeting                    # 204 / 404
curl -X PUT --data-binary tmp 'localhost:8080/kv/session?ttl=30'  # expires after 30 s
curl localhost:8080/health ; curl localhost:8080/metrics
```
Keys are percent-decoded, 1-256 bytes. Values up to 1 MiB (413 if larger than the memory cap allows). No chunked requests (501).
When `--mem-mb` is reached, older entries are evicted (CLOCK); see ADR-4/5/6 in `DECISIONS.md` for what the cap does and does not count.

## Benchmarks
```bash
cmake --build --preset release --target bench_store
taskset -c 2 build/release/bench_store 1000000 64 5 | tee bench/results/store.csv
```

### Throughput vs shard count (run on your machine)
`--io-threads` must be > 1 for shards to matter; keep client threads off the server's cores.
```bash
cmake --build --preset release --target loadgen && mkdir -p bench/results
for S in 1 2 4 8; do
  taskset -c 0-3 build/release/kvx --port 7000 --shards $S --io-threads 2 --mem-mb 2048 & P=$!; sleep 1
  taskset -c 4-7 build/release/loadgen 7000 4 32 12 100000 64 90 2 | tail -1 | tee -a bench/results/shards.csv
  kill -TERM $P; wait $P
done
```
(Server on cores 0-3, client on 4-7 of an 8-core machine; repeat with `--io-threads 1/2/3` too.)

## Persistence
`--data-dir DIR` turns persistence on (without it KVX is an in-memory cache). One WAL per shard, `META` pins shard count and hash seed
(changing `--shards` on an existing directory is refused), `LOCK` stops two servers sharing a directory. Modes (`--durability`, default `always`):

| mode | acknowledged means | fdatasync |
|---|---|---|
| `always` | on stable storage | once per batch (group commit), before any response of the batch |
| `everysec` | in the OS page cache | at most once a second |
| `none` | in the OS page cache | only at clean shutdown |

A process crash loses no acknowledged write in any mode; a power loss can lose the unsynced tail in `everysec`/`none`. Recovery truncates and logs a torn tail
and refuses to start on any other damage. After a `write`/`fdatasync` failure the shard answers writes 503 until restart. Details: `DECISIONS.md` ADR-11..14.

## Crash-consistency harness (`kill -9`)
```bash
python3 tests/crash_harness.py build/release/kvx --kills 500 --mode always   | tee bench/results/crash_always.txt
python3 tests/crash_harness.py build/release/kvx --kills 500 --mode everysec | tee bench/results/crash_everysec.txt
python3 tests/crash_harness.py build/release/kvx --kills 500 --mode none     | tee bench/results/crash_none.txt
```
Per-key single-writer clients; each restart verifies every key equals the last acknowledged write or the one in-flight write. Per-client `I`/`A` logs and
the server log are kept in the printed log directory. The final `RESULT` line is the evidence (`violations=0`). SIGKILL kills the process, not the machine,
so this validates write-ahead ordering, replay and torn-tail handling, not `fdatasync` itself.

### Group-commit gain (run on your machine)
```bash
for M in always everysec none; do   # fsync-durable write throughput; 128 connections, 100% writes
  taskset -c 0-3 build/release/kvx --port 7000 --shards 4 --io-threads 2 --data-dir /path/on/the/disk/you/care/about/$M --durability $M --mem-mb 2048 & P=$!; sleep 1
  taskset -c 4-7 build/release/loadgen 7000 4 32 12 100000 64 0 2 | tail -1 | tee -a bench/results/wal_modes.csv
  curl -s localhost:7000/metrics | grep -E 'kvx_wal_(commits|records|fsyncs|fsync_nanoseconds)_total' | tee -a bench/results/wal_modes_metrics.txt
  kill -TERM $P; wait $P
done
```
The mean batch size is `records / commits`. The per-request-fsync baseline for the *same* load is `--durability always --max-batch 1` (one fsync per request, no batching):
```bash
taskset -c 0-3 build/release/kvx --port 7000 --shards 4 --io-threads 2 --data-dir /path/on/the/disk/you/care/about/b1 --durability always --max-batch 1 --mem-mb 2048 &
# same loadgen line as above; Z = ops/s(always) / ops/s(always --max-batch 1)
```
