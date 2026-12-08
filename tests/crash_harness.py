#!/usr/bin/env python3
"""KVX kill -9 crash-consistency harness.

  crash_harness.py <kvx-binary> [--kills 500] [--mode always|everysec|none] [--clients 8] ...

Each client thread owns its own keys (single writer per key) and performs the key's operations in
order: op n of a key is a DELETE if n % 5 == 0, else a PUT of a value that encodes (client, key, n).
So the state after op n is a pure function of n. Before sending op n the client appends `I key n`
to its log, and after a 200/201/204/404 response it appends `A key n` (append-only, unbuffered
files in --log-dir: the audit trail survives anything but the harness itself dying).

Loop: start server -> verify -> run clients for a random time -> SIGKILL the server -> repeat.
Verification after every restart, for every key, with acked = last acknowledged op and inflight =
the one op that was issued but never acknowledged (at most one, the client is sequential):
  recovered state must equal state(acked) or state(inflight)
Anything else is a violation: a lost acknowledged write, or a value nobody wrote. The observed
state then becomes the new baseline for that key (it is what the log really contains now).
Caveat: kill -9 kills the process, not the machine, so page-cache contents survive; this proves
the write-ahead and recovery logic (torn tails, replay, ordering), not fdatasync itself.
"""
import argparse, os, random, re, shutil, signal, socket, subprocess, sys, tempfile, threading, time

ap = argparse.ArgumentParser()
ap.add_argument("bin")
ap.add_argument("--kills", type=int, default=500)
ap.add_argument("--mode", default="always", choices=["always", "everysec", "none"])
ap.add_argument("--clients", type=int, default=8)
ap.add_argument("--keys", type=int, default=6, help="keys per client")
ap.add_argument("--shards", type=int, default=4)
ap.add_argument("--io-threads", type=int, default=2)
ap.add_argument("--value-max", type=int, default=300, help="values are padded by up to this many bytes (large => multi-page writes that SIGKILL can tear)")
ap.add_argument("--max-run", type=float, default=0.35, help="max seconds of load before each kill")
ap.add_argument("--seed", type=int, default=int(time.time()))
ap.add_argument("--snapshot-kb", type=int, default=0, help="compact a shard when its log reaches this size (0 = never); small values make kills land inside compactions")
ap.add_argument("--log-dir", default=None)
A = ap.parse_args()
rng = random.Random(A.seed)
log_dir = A.log_dir or tempfile.mkdtemp(prefix="kvx_crash_")
data_dir = os.path.join(log_dir, "data")
os.makedirs(log_dir, exist_ok=True)
free_gb = shutil.disk_usage(log_dir).f_bavail / 1e9 if hasattr(shutil.disk_usage(log_dir), "f_bavail") else shutil.disk_usage(log_dir).free / 1e9
print(f"seed={A.seed} mode={A.mode} log_dir={log_dir} free={free_gb:.1f}GB", flush=True)
if A.value_max >= 10000 and not A.snapshot_kb: print(f"note: the WAL is never compacted; large values grow it by roughly {A.value_max // 10000} MB per kill", flush=True)

def value(c, k, n): return f"c{c}k{k}n{n}:" + "x" * ((n * 37) % A.value_max)
def state(c, k, n): return None if n == 0 or n % 5 == 0 else value(c, k, n)

class Key:
    # Op numbers; 0 = initial (absent). seq never goes down, so an op number is never reused: a
    # lost in-flight op can not be confused with a later one. pending = the unacknowledged op, if any.
    def __init__(self): self.seq = self.acked = self.pending = 0
keys = {(c, k): Key() for c in range(A.clients) for k in range(A.keys)}
logs = [os.open(os.path.join(log_dir, f"client-{c}.log"), os.O_WRONLY | os.O_CREAT | os.O_TRUNC | os.O_APPEND, 0o644) for c in range(A.clients)]
server_log = open(os.path.join(log_dir, "server.log"), "ab", buffering=0)

def http(sock, method, path, body=b""):
    sock.sendall(f"{method} {path} HTTP/1.1\r\nHost: h\r\nContent-Length: {len(body)}\r\n\r\n".encode() + body)
    buf = b""
    while b"\r\n\r\n" not in buf:
        d = sock.recv(65536)
        if not d: raise ConnectionError("closed")
        buf += d
    head, rest = buf.split(b"\r\n\r\n", 1)
    status = int(head.split()[1])
    m = re.search(rb"Content-Length: (\d+)", head)
    n = int(m.group(1)) if m else 0
    while len(rest) < n:
        d = sock.recv(65536)
        if not d: raise ConnectionError("closed")
        rest += d
    return status, rest[:n]

def start_server():
    cmd = [A.bin, "--port", "0", "--data-dir", data_dir, "--durability", A.mode, "--shards", str(A.shards), "--io-threads", str(A.io_threads)]
    if A.snapshot_kb: cmd += ["--snapshot-kb", str(A.snapshot_kb)]
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=server_log, text=True)
    line = p.stdout.readline()
    m = re.match(r"listening \S+:(\d+)", line)
    if not m:
        p.wait()
        sys.exit(f"server failed to start (rc={p.returncode}); see {log_dir}/server.log")
    return p, int(m.group(1))

stats = dict(kills=0, verified_keys=0, inflight_applied=0, inflight_lost=0, issued_ops=0, torn_tail_recoveries=0, interrupted_compactions=0, violations=0)

def verify(port):
    s = socket.create_connection(("127.0.0.1", port), timeout=10)
    for (c, k), key in keys.items():
        st, body = http(s, "GET", f"/kv/c{c}k{k}")
        observed = body.decode() if st == 200 else None
        if st not in (200, 404): sys.exit(f"unexpected status {st} verifying c{c}k{k}")
        cands = [(key.acked, state(c, k, key.acked))]
        if key.pending: cands.append((key.pending, state(c, k, key.pending)))
        hit = next((n for n, v in cands if v == observed), None)
        if hit is None:
            stats["violations"] += 1
            print(f"VIOLATION c{c}k{k}: observed {observed[:40] if observed else None!r}; last acked op {key.acked} "
                  f"({'absent' if state(c, k, key.acked) is None else 'present'}), in-flight op {key.pending or None}", flush=True)
            sys.exit(1)
        if key.pending: stats["inflight_applied" if hit == key.pending else "inflight_lost"] += 1
        key.acked, key.pending = hit, 0   # the recovered state is the new baseline; the pending op is resolved
        stats["verified_keys"] += 1
    s.close()

bad = []

def client(c, port, stop):
    try:
        s = socket.create_connection(("127.0.0.1", port), timeout=10)
        r = random.Random(A.seed * 1000 + c + stats["kills"])
        while not stop.is_set():
            k = r.randrange(A.keys)
            key = keys[(c, k)]
            n = key.seq + 1
            os.write(logs[c], f"I {k} {n}\n".encode())
            key.seq = key.pending = n
            if n % 5 == 0: st, _ = http(s, "DELETE", f"/kv/c{c}k{k}")
            else: st, _ = http(s, "PUT", f"/kv/c{c}k{k}", value(c, k, n).encode())
            if st not in (200, 201, 204, 404):
                bad.append(st)   # e.g. 503: a shard latched read-only (disk full?); main() stops the run with the server log
                return
            key.acked, key.pending = n, 0
            os.write(logs[c], f"A {k} {n}\n".encode())
    except (ConnectionError, OSError):
        pass   # the server was killed under us: the op in flight stays issued-but-unacked

for i in range(A.kills + 1):
    p, port = start_server()
    server_log.flush()
    text = open(os.path.join(log_dir, "server.log"), errors="replace").read()
    stats["torn_tail_recoveries"] = text.count("torn tail")
    stats["interrupted_compactions"] = text.count("leftovers of an interrupted compaction")
    verify(port)
    if i == A.kills: break
    stop = threading.Event()
    ts = [threading.Thread(target=client, args=(c, port, stop)) for c in range(A.clients)]
    for t in ts: t.start()
    time.sleep(rng.uniform(0.02, A.max_run))
    p.send_signal(signal.SIGKILL)
    p.wait()
    stats["kills"] += 1
    stop.set()
    for t in ts: t.join()
    if bad:
        tail = open(os.path.join(log_dir, "server.log"), errors="replace").read().splitlines()[-5:]
        sys.exit(f"server answered a write with status {bad[0]} (not acknowledged). Last server.log lines:\n" + "\n".join(tail) +
                 f"\nIf this says 'No space left on device', point --log-dir at a bigger disk (it is {log_dir}).")
    if stats["kills"] % 50 == 0:
        print(f"  {stats['kills']} kills, {stats['violations']} violations, {sum(k.seq for k in keys.values())} ops issued", flush=True)

p.send_signal(signal.SIGTERM)   # the last server is stopped cleanly and must exit 0
rc = p.wait(30)
stats["issued_ops"] = sum(k.seq for k in keys.values())
print("RESULT " + " ".join(f"{k}={v}" for k, v in stats.items()) + f" clean_exit_rc={rc} mode={A.mode} seed={A.seed}", flush=True)
sys.exit(0 if stats["violations"] == 0 and rc == 0 else 1)
