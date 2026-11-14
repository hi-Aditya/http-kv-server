# KVX

A persistent, concurrent HTTP key-value server in C++20 (epoll, sharded store, per-shard WAL).
Work in progress, built milestone by milestone; see `DECISIONS.md`. Current state: **M3** (epoll I/O threads + shared-nothing shard threads over SPSC rings, capped CLOCK store with TTL).

## Build and test
```bash
cmake --preset release && cmake --build --preset release
ctest --preset release                      # unit, shard stress, functional (1 and 3 I/O threads)
cmake --preset asan && cmake --build --preset asan && ctest --preset asan
cmake --preset tsan && cmake --build --preset tsan && ctest --preset tsan
scripts/loc.sh                              # source-size budget check
```

## Run
```bash
build/release/kvx --port 8080 [--bind 127.0.0.1] [--max-conns 4096] [--idle-ms 60000] [--mem-mb 256] [--shards 4] [--io-threads 1] [--ring-slots N]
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
