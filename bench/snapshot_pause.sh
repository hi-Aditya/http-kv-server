#!/usr/bin/env bash
# Snapshot pause and restart time versus data size -> $OUT/snapshot.csv (default bench/results).
#   bench/snapshot_pause.sh DATA_ROOT      DATA_ROOT should be on the disk you care about.
# Env: OUT, SRV_CPUS (0-3), CLI_CPUS (4-7), SECS (15), PORT (7000), VALUE (128 bytes), SNAP_KB (65536), SIZES ("100000 400000 1600000" distinct keys).
# One shard, `everysec`, write-only closed loop with uniform random keys over N keys, so the shard holds up to N entries
# and compacts whenever its log reaches max(SNAP_KB, last snapshot size). Columns come straight from /metrics:
#   snapshots, failures, last_pause_ns (the shard stopped for this long), last_snapshot_bytes, keys at the end;
# restart_ms is the time from starting the process again (SIGTERM first, so the log has been fsynced) until /health answers: snapshot load + log replay.
# The N keys are only reached if the run is long enough to write each of them; read `keys`, not N.
set -euo pipefail
cd "$(dirname "$0")/.."
DATA=${1:?usage: bench/snapshot_pause.sh DATA_ROOT}
BIN=build/release OUT=${OUT:-bench/results}
SRV=${SRV_CPUS:-0-3} CLI=${CLI_CPUS:-4-7} SECS=${SECS:-15} PORT=${PORT:-7000} VAL=${VALUE:-128} SNAP=${SNAP_KB:-65536}
mkdir -p "$OUT" "$DATA"
echo "keys_target,value_bytes,snapshot_kb,ops_per_s,snapshots,failures,last_pause_ns,last_snapshot_bytes,keys,restart_ms" > "$OUT/snapshot.csv"
metric() { curl -s "localhost:$PORT/metrics" | awk -v n="$1" '$1==n {print $2}'; }
waitup() { for _ in $(seq 6000); do curl -sf "localhost:$PORT/health" > /dev/null && return; sleep 0.01; done; }
for N in ${SIZES:-100000 400000 1600000}; do
  rm -rf "$DATA/run"
  start() { taskset -c "$SRV" $BIN/kvx --port "$PORT" --shards 1 --io-threads 2 --mem-mb 4096 --data-dir "$DATA/run" --durability everysec --snapshot-kb "$SNAP" > /dev/null 2> "$OUT/last_server.log" & pid=$!; }
  start; waitup
  row=$(taskset -c "$CLI" $BIN/loadgen "$PORT" 4 32 "$SECS" "$N" "$VAL" 0 2 | tail -1)
  ops=$(echo "$row" | cut -d, -f7)
  vals="$(metric kvx_snapshots_total),$(metric kvx_snapshot_failures_total),$(metric kvx_snapshot_last_nanoseconds_max),$(metric kvx_snapshot_last_bytes),$(metric kvx_keys)"
  kill -TERM "$pid"; wait "$pid" || true
  t0=$(date +%s%N); start; waitup; t1=$(date +%s%N)
  kill -TERM "$pid"; wait "$pid" || true
  echo "$N,$VAL,$SNAP,$ops,$vals,$(( (t1 - t0) / 1000000 ))" | tee -a "$OUT/snapshot.csv"
done
echo "done: $OUT/snapshot.csv"
