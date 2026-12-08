#!/usr/bin/env python3
"""Median-of-runs tables from bench/results/run*/matrix.csv (and redis.csv).

  bench/summarize.py [results_dir]        prints the README tables as markdown

Each run directory comes from `OUT=bench/results/runN bench/run_all.sh DATA_ROOT`. Cells show the median over
runs; ops/s also shows the min-max range. Batch size and mean fsync are pooled over runs
(sum of wal_records / sum of wal_commits, sum of wal_fsync_ns / sum of wal_fsyncs).
"""
import csv, glob, os, statistics as st, sys

root = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "results")
dirs = sorted(glob.glob(os.path.join(root, "run*")))
if not dirs: sys.exit(f"no run*/matrix.csv under {root}")
runs = [list(csv.DictReader(open(os.path.join(d, "matrix.csv")))) for d in dirs]

def rows(sweep, sh, io, dur, mb, val=64, rd=0):
    out = []
    for run in runs:
        m = [r for r in run if (r["sweep"], r["shards"], r["io_threads"], r["durability"], r["max_batch"], r["value_bytes"], r["read_pct"]) ==
             (sweep, str(sh), str(io), dur, str(mb), str(val), str(rd))]
        if len(m) != 1: sys.exit(f"expected one row per run for {(sweep, sh, io, dur, mb, val, rd)}, found {len(m)}")
        out.append(m[0])
    return out

def med(rs, f): return st.median(float(r[f]) for r in rs)
def n(x): return f"{x:,.0f}"
def ops(rs): v = [float(r["ops_per_s"]) for r in rs]; return f"{n(st.median(v))} ({n(min(v))}-{n(max(v))})"
def batch(rs):
    c = sum(float(r["wal_commits"]) for r in rs); return f"{sum(float(r['wal_records']) for r in rs) / c:.1f}" if c else "-"
def fsync(rs):
    c = sum(float(r["wal_fsyncs"]) for r in rs); return n(sum(float(r["wal_fsync_ns"]) for r in rs) / c / 1000) if c else "-"

U = 1000000
print(f"{len(runs)} runs: " + ", ".join(os.path.basename(d) for d in dirs) + "; ops/s = median (min-max)\n")
print("| A. shards (4 I/O threads, no WAL, 90% reads) | ops/s | p50 µs | p99 µs | p99.9 µs |\n|---|---|---|---|---|")
for sh in (1, 2, 4, 8):
    r = rows("shards", sh, 4, "off", U, 64, 90); print(f"| {sh} | {ops(r)} | {n(med(r,'p50_us'))} | {n(med(r,'p99_us'))} | {n(med(r,'p999_us'))} |")
print("\n| B. I/O threads (4 shards, no WAL, 90% reads) | ops/s | p99 µs |\n|---|---|---|")
for io in (1, 2, 4):
    r = rows("io", 4, io, "off", U, 64, 90); print(f"| {io} | {ops(r)} | {n(med(r,'p99_us'))} |")
print("\n| C. writes only, 4 shards, 2 I/O threads | ops/s | p99 µs | p99.9 µs | mean batch (records/commit) | mean fsync (µs) |\n|---|---|---|---|---|---|")
c = {}
for label, dur, mb in (("no WAL", "off", U), ("`none`", "none", U), ("`everysec`", "everysec", U), ("`always` (group commit)", "always", U), ("`always --max-batch 1` (per-request fsync)", "always", 1)):
    r = rows("durability", 4, 2, dur, mb); c[(dur, mb)] = r
    print(f"| {label} | {ops(r)} | {n(med(r,'p99_us'))} | {n(med(r,'p999_us'))} | {batch(r) if dur != 'off' else '-'} | {fsync(r) if dur in ('always', 'everysec') else '-'} |")
z = [float(a["ops_per_s"]) / float(b["ops_per_s"]) for a, b in zip(c[("always", U)], c[("always", 1)])]
print(f"| **group-commit gain: always / always --max-batch 1** | **{st.median(z):.1f}x** ({min(z):.1f}-{max(z):.1f}) | | | | |")
print("\n| C1. one shard + one I/O thread, writes only | ops/s | p99 µs | p99.9 µs | mean batch | mean fsync (µs) |\n|---|---|---|---|---|---|")
s = {}
for label, dur, mb in (("`everysec`", "everysec", U), ("`always` (group commit)", "always", U), ("`always --max-batch 1`", "always", 1)):
    r = rows("single", 1, 1, dur, mb); s[(dur, mb)] = r
    print(f"| {label} | {ops(r)} | {n(med(r,'p99_us'))} | {n(med(r,'p999_us'))} | {batch(r)} | {fsync(r) if dur != 'off' and mb == U or dur == 'always' else '-'} |")
z = [float(a["ops_per_s"]) / float(b["ops_per_s"]) for a, b in zip(s[("always", U)], s[("always", 1)])]
print(f"| **group-commit gain** | **{st.median(z):.1f}x** ({min(z):.1f}-{max(z):.1f}) | | | | |")
print("\n| C2. shards under `always` (2 I/O threads, writes only) | ops/s | p99 µs | records/commit | mean fsync (µs) |\n|---|---|---|---|---|")
for sh in (1, 2, 4, 8):
    r = c[("always", U)] if sh == 4 else rows("walshards", sh, 2, "always", U); print(f"| {sh} | {ops(r)} | {n(med(r,'p99_us'))} | {batch(r)} | {fsync(r)} |")
print("\n| D. value size (4 shards, 2 I/O, no WAL, 90% reads) | ops/s | p99 µs |\n|---|---|---|")
for v in (64, 1024, 16384):
    r = rows("value", 4, 2, "off", U, v, 90); print(f"| {v if v < 1024 else str(v // 1024) + ' KiB'}{' B' if v < 1024 else ''} | {ops(r)} | {n(med(r,'p99_us'))} |")
print("\n| E. read share (4 shards, 2 I/O, no WAL, 64 B) | ops/s | p99 µs |\n|---|---|---|")
for rd in (100, 50, 0):
    r = rows("mix", 4, 2, "off", U, 64, rd); print(f"| {rd}% reads | {ops(r)} | {n(med(r,'p99_us'))} |")

vk = {}
for d in dirs:
    p = os.path.join(d, "redis.csv")
    if not os.path.exists(p): continue
    pol = None
    for line in open(p):
        if line.startswith("# appendfsync="): pol = line.split("=")[1].split()[0]
        elif line.startswith('"SET"'):
            f = next(csv.reader([line])); vk.setdefault(pol, []).append((float(f[1]), float(f[6]) * 1000))
if vk:
    print("\n| F. vs Redis-compatible server (SET, 128 clients, 64 B, same disk) | ops/s | p99 µs |\n|---|---|---|")
    for dur in ("always", "everysec"):
        r = s[(dur, U)]; print(f"| KVX `{dur}`, 1 shard + 1 I/O thread | {ops(r)} | {n(med(r,'p99_us'))} |")
        v = vk.get(dur)
        if v: print(f"| Valkey/Redis `appendfsync {dur}` | {n(st.median(x for x, _ in v))} ({n(min(x for x, _ in v))}-{n(max(x for x, _ in v))}) | {n(st.median(y for _, y in v))} |")
