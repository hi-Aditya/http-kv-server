#!/usr/bin/env bash
# Full KVX benchmark matrix -> bench/results/{matrix.csv,redis.csv,env.txt}.
#   bench/run_all.sh DATA_ROOT        DATA_ROOT must be on the disk whose fsync you want to measure.
# Env: OUT (output dir, default bench/results; use a different one per repetition), SRV_CPUS (default 0-3), CLI_CPUS (4-7), SECS (12 per run, first 2 s are warm-up), PORT (7000).
# The last four columns are WAL counters over the measured window only (see loadgen.cpp).
# Compaction is off (--snapshot-kb 0) so these rows stay comparable with earlier results; bench/snapshot_pause.sh measures it.
# Every row is one fresh server process and one loadgen run: closed loop, 4 client threads x 32
# connections = 128 connections, uniform random keys. Raw output is the deliverable: commit it.
set -euo pipefail
cd "$(dirname "$0")/.."
DATA=${1:?usage: bench/run_all.sh DATA_ROOT}
BIN=build/release OUT=${OUT:-bench/results}
SRV=${SRV_CPUS:-0-3} CLI=${CLI_CPUS:-4-7} SECS=${SECS:-12} PORT=${PORT:-7000}
mkdir -p "$OUT" "$DATA"
{ date -u; uname -a; lscpu | sed -n '1,20p'; g++ --version | head -1; df -T "$DATA" | tail -1; git rev-parse HEAD; } > "$OUT/env.txt" 2>&1
echo "sweep,shards,io_threads,durability,max_batch,threads,conns,keys,value_bytes,read_pct,secs,ops_per_s,p50_us,p99_us,p999_us,max_us,errors,wal_commits,wal_records,wal_fsyncs,wal_fsync_ns" > "$OUT/matrix.csv"

# run SWEEP SHARDS IO_THREADS DURABILITY(off|always|everysec|none) MAX_BATCH VALUE_BYTES READ_PCT
run() {
  local sweep=$1 sh=$2 io=$3 dur=$4 mb=$5 val=$6 rd=$7 args=() keys=100000 pid row
  [ "$val" -gt 4096 ] && keys=20000
  if [ "$dur" != off ]; then rm -rf "$DATA/run"; args=(--data-dir "$DATA/run" --durability "$dur"); fi
  taskset -c "$SRV" $BIN/kvx --port "$PORT" --shards "$sh" --io-threads "$io" --max-batch "$mb" --mem-mb 4096 --snapshot-kb 0 "${args[@]}" > /dev/null 2> "$OUT/last_server.log" &
  pid=$!
  for _ in $(seq 100); do curl -sf "localhost:$PORT/health" > /dev/null && break; sleep 0.1; done
  row=$(taskset -c "$CLI" $BIN/loadgen "$PORT" 4 32 "$SECS" "$keys" "$val" "$rd" 2 | tail -1) || row="FAILED"
  echo "$sweep,$sh,$io,$dur,$mb,$row" | tee -a "$OUT/matrix.csv"
  kill -TERM "$pid"; wait "$pid" || true
}
U=1000000   # "unlimited" batch size (the default behaviour)

for sh in 1 2 4 8;   do run shards  $sh 4 off $U 64 90; done          # A: scaling with shard count
for io in 1 2 4;     do run io      4 $io off $U 64 90; done          # B: I/O threads (shards fixed)
for d in off none everysec always; do run durability 4 2 $d $U 64 0; done   # C: write-only, per mode
run durability 4 2 always 1 64 0                                      #    always, per-request fsync baseline
for d in everysec always; do run single 1 1 $d $U 64 0; done          #    one shard + one I/O thread (vs Redis)
run single 1 1 always 1 64 0
for sh in 1 2 8;     do run walshards $sh 2 always $U 64 0; done        # does `always` scale with shards? (4 is in C)
for v in 64 1024 16384; do run value 4 2 off $U $v 90; done           # D: value size
for r in 100 50 0;   do run mix   4 2 off $U 64 $r; done              # E: read/write mix

RS=$(command -v redis-server || command -v valkey-server || true)      # Valkey is a Redis fork; its version is recorded below
RB=$(command -v redis-benchmark || command -v valkey-benchmark || true)
if [ -n "$RS" ] && [ -n "$RB" ]; then   # F: Redis-compatible server, same disk
  { echo "# server: $("$RS" --version)"; } > "$OUT/redis.csv"
  for pol in always everysec; do
    rm -rf "$DATA/redis"; mkdir -p "$DATA/redis"
    taskset -c "$SRV" "$RS" --port 7001 --dir "$DATA/redis" --appendonly yes --appendfsync "$pol" --save "" > /dev/null &
    rp=$!; sleep 1
    echo "# appendfsync=$pol SET, 128 clients, 64 B values, 100000 keys, pipeline 1" >> "$OUT/redis.csv"
    taskset -c "$CLI" "$RB" -p 7001 -t set -n 500000 -c 128 -d 64 -r 100000 --csv >> "$OUT/redis.csv"
    kill -TERM "$rp"; wait "$rp" || true
  done
fi
echo "done: $OUT"
