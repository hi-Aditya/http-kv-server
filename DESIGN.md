# KVX design

KVX is a persistent HTTP key-value server: epoll I/O threads in front of shared-nothing shard threads, each shard owning
a capped hash table and its own write-ahead log. This document states what the system promises and why it is built the way it is.
Quoted numbers are constants in the code; benchmark results live in the README.

## 1. Request path

1. **Accept.** Each I/O thread owns a `SO_REUSEPORT` listener, a level-triggered epoll set and its connections [`net/event_loop.cpp`].
   `--max-conns` (default 4096) is divided across I/O threads; beyond it a connection gets `503` and is closed.
2. **Read and parse.** One `recv` per ready connection per loop pass into a per-connection buffer capped at 8 KiB header + 1 MiB body
   [`http/http.hpp`]. The parser is incremental and allocation-free (views into the buffer); chunked bodies (501), oversized headers (431) and bodies (413) are rejected before buffering past the limits.
3. **Route.** `/health` and `/metrics` are answered locally. `/kv/<key>` (percent-decoded, 1-256 bytes) becomes a `KvCall`; the shard is
   `(hash(key, seed) * nshards) >> 64`.
4. **Hand-off.** The I/O thread pushes a `Req` (op, key view, value view, response buffer pointer) into the SPSC ring for that (I/O thread, shard) pair.
   A full ring is answered `503 overloaded`; nothing queues unboundedly. At most **one request per connection is in flight**, so responses stay in
   order and the key/value views into the read buffer stay valid until the completion returns.
5. **Execute.** The shard thread pops up to 64 requests per ring per pass, runs each against its `Store`, appends the response straight into the
   connection's response string, and appends each mutation to its WAL buffer.
6. **Commit and release.** One `write` (and in `always` mode one `fdatasync`) for the whole batch, then completions are pushed and each I/O thread is woken. The
   I/O thread swaps the response into the write buffer and `send`s it (§5 for what "acknowledged" means).

**Backpressure** is bounded at every stage: read buffer <= 1 MiB + 8 KiB; write buffer stops accepting new pipelined requests above 256 KiB unsent
(and `EPOLLIN` is dropped, so TCP flow-control pushes back); one in-flight request per connection; bounded rings; connection cap; idle timeout
(`--idle-ms`, default 60 s, no read/write progress). Worst case per connection is roughly 3.3 MiB (read buffer + a 1 MiB response from the shard + write buffer),
which `--mem-mb` does **not** count; `--max-conns` is the knob that bounds it.

## 2. Concurrency model

* **Shared-nothing.** One thread and one `Store` per shard; a key lives in exactly one shard. No lock, atomic read-modify-write or shared counter is on the data path.
* **Rings.** For every (I/O thread, shard) pair there is one SPSC request ring and one SPSC completion ring, so each ring has exactly one producer and one consumer.
  The producer/consumer indices sit on separate cache lines and each side caches the other's index [`util/spsc_ring.hpp`]. Completion rings cannot overflow:
  `done_slots >= max connections per I/O thread` and a connection has one request in flight (enforced in `Server`).
* **Sleep protocol** [`util/notifier.hpp`]. A thread that finds nothing to do *announces* sleep (seq_cst store), *re-checks* its rings (seq_cst load), then blocks on its eventfd.
  A producer does a seq_cst tail store in `push()` and then checks the flag. In the seq_cst total order either the consumer sees the item or the producer sees the flag,
  so no wake-up is lost; a late write costs one spurious wake-up. I/O threads additionally poll completion rings every pass.
* **Ordering guarantee.** All operations on one key are serialised by its shard in ring-arrival order. Per-key linearizability is checked for single-writer keys (§7);
  there are no cross-key operations, so there is no cross-shard ordering to define.
* **Shutdown.** I/O loops stop first and wait for in-flight requests; only then do shards drain, issue a final `fdatasync` and exit.

## 3. Store

Chained hash table with intrusive 32-byte entry headers [`store/store.cpp`]; no `std::unordered_map` on the hot path. Seeded multiply-mix hash.
* **Memory cap.** `--mem-mb` (default 256) is split evenly across shards. Accounted bytes = glibc malloc chunk size of each entry (header + key + value) plus the bucket array;
  `used <= cap` is checked after every operation in tests. A value larger than a shard's share gets `413`. RSS can exceed the cap through allocator fragmentation (tested bound `2x cap + 12 MB`, ADR-5).
* **Eviction.** CLOCK over buckets: the hand clears reference bits and evicts the first entry whose bit is clear; a hit sets one byte; a fresh insert starts with the bit clear,
  so a one-pass flood evicts itself rather than the hot set. Eviction follows hash order, not recency order: approximate by design.
* **TTL.** `PUT ?ttl=<seconds>`; absolute unix-ms expiry. Lazy on access and when the CLOCK hand passes, plus an active sweep of at most 1024 buckets per 10 ms per shard,
  skipped when no entry has a TTL.
* **Growth.** Stop-the-world rehash (relink only) at load > 1, refused if it would not fit under the cap or the bucket array would exceed a quarter of it. Tables never shrink.

## 4. Durability contract

Persistence is enabled with `--data-dir`. Each shard appends to its own log file; there is no global log, LSN or WAL thread. A record is `len | crc32c | type | body`
(CRC covers the length bytes); only state changes are logged (stored PUTs with absolute expiry, DELETEs of live keys). Evictions and expiries are derived state and are not logged.

| `--durability` | A write is acknowledged when | `fdatasync` |
|---|---|---|
| `always` (default) | the batch is on stable storage | once per batch, before any of its responses is released (group commit) |
| `everysec` | the batch is in the OS page cache | at most once per second, also while idle |
| `none` | the batch is in the OS page cache | only at clean shutdown |

**What this guarantees.** (a) In every mode, `write(2)` completes before the acknowledgement, so a *process* crash (`kill -9`, OOM, segfault) loses no acknowledged write.
(b) In `always`, an acknowledged write also survives power loss, assuming the device honours flushes. (c) In `everysec`/`none`, up to a second (`none`: unbounded) of acknowledged writes can be lost on power loss.
(d) After recovery every key holds its last acknowledged value, or, for the one operation that was in flight at the crash, either outcome. (e) An acknowledged write can still be
evicted or expire later; the contract is "replayed", not "resident forever".

**Recovery** replays each shard's log before sockets are bound. Only the end of a log may be damaged by a crash, so: an incomplete record, a zero-filled tail, or a CRC mismatch on the last record
(or followed only by zeros) is truncated (`ftruncate` + `fsync`) and logged; any other damage (CRC mismatch mid-log, absurd length, unknown type under a valid CRC) makes the server **refuse to start**, touching nothing.
Replay treats an already-expired PUT as a DELETE. `META` (magic, shard count, hash seed, CRC) pins the placement function: a different `--shards`, or WAL files without META, are refused (no resharding).
`LOCK` is `flock`ed so two servers cannot share a directory.

**Snapshots and compaction.** Per shard the state is `snapshot(g) + replay(log(g))`. Files: `shard-<i>.wal` (generation 0, the name used before snapshots), `shard-<i>.<g>.wal`, `shard-<i>.snap` (header: magic, generation, entry count, CRC; then PUT records with absolute expiry), `shard-<i>.snap.tmp`.
When the log reaches `max(--snapshot-kb, last snapshot size)` (so recovery reads at most about 2x the snapshot), the shard, between batches and with all replies already released, runs: (1) write `snap.tmp`, fsync; (2) create the empty `log(g+1)`, fsync the directory; (3) rename `snap.tmp` to `snap`, fsync the directory, **the commit point**; (4) delete `log(g)`, fsync the directory.
A crash before (3) recovers generation g and deletes the temp file and the empty orphan log; after (3) it recovers g+1 and deletes the stale `log(g)`. Recovery decides every refusal before it modifies anything: a snapshot is written whole and renamed only after its fsync, so it is never "torn", and any damage to it (header, record, count, trailing bytes), a missing log for the snapshot's generation, or a non-empty log of a newer generation makes the server refuse to start.
Only live entries are written (expired ones are skipped); eviction and expiry semantics are unchanged.

**Failure latch.** A failed `write` or `fdatasync` latches that shard read-only for the life of the process: the batch's writes are answered 503, later writes are refused without being applied, reads keep working, and the fsync is never retried
(a failed fsync may have dropped the dirty pages, so a retry could "succeed" without the data on disk). The failed batch stays applied in memory but is never acknowledged; restart to recover.

## 5. Failure modes

| Event | Behaviour |
|---|---|
| `kill -9` / OOM / panic mid-batch | Unacknowledged writes of the batch may or may not survive, each atomically; acknowledged writes survive. Torn tail truncated at restart. |
| Power loss | `always`: as above. `everysec`/`none`: the unsynced tail is lost; recovery truncates the incomplete tail. |
| Disk full / EIO on `write` | Partial batch truncated away, shard latched, writes 503. |
| `fdatasync` fails | Shard latched, batch 503, no retry. |
| Snapshot write fails (disk full, EIO) | Temp file removed, shard keeps its old log and stays writable; retried after the log grows by another threshold. |
| Directory fsync fails after the snapshot rename | Which generation survives power loss is unknown: shard latched read-only (like a failed `fdatasync`). |
| Corrupt WAL (not the tail) or any damage to a snapshot; wrong `--shards`; bad or missing META; second server on the dir | Refuse to start, naming file and offset; nothing modified. |
| Slow or stalled reader | Reads pause at 256 KiB unsent output; idle timeout reclaims the connection; other connections unaffected. |
| Wall-clock jump | Backward: expiry delayed; forward: keys expire early. Sweep cadence uses the monotonic clock. |

## 6. Trade-offs (deliberate) and known limits

* **Static memory split** across shards: one shard can evict while another has room (hash skew), and the largest value is about one shard's share. A shared budget would need an atomic on the data path.
* **Hot keys do not scale across shards**: a key is one shard. Pipelining on one connection does not parallelise either, because a connection has one request in flight.
* **Level-triggered epoll**, because backpressure is implemented by toggling `EPOLLIN`; edge-triggered would need per-socket "unread data" bookkeeping.
* **HTTP/1.1** costs throughput versus a binary protocol; chosen for debuggability (`curl`).
* **Compaction is stop-the-world per shard**: while a shard writes its snapshot it serves nothing, so the pause is proportional to its live data (about its memory share at worst). Other shards continue. Measured on one shard (README): 81 ms for a 15.9 MB snapshot, 207 ms for 63.9 MB, 848 ms for 256.5 MB.
* **`--max-conns` is per I/O thread**; `SO_REUSEPORT` hashing decides placement, so one thread can reject while another has room. A latched shard's reads may observe its failed batch until restart.
* **A corrupted length field** in a middle record that points past EOF is indistinguishable from a torn tail; recovery truncates there and logs the byte count.
* **Per-shard WALs share one device.** Measured (README, C2): with all shards fsyncing to one NVMe/ext4 file system, more shards give smaller batches and slower fsyncs, so durable write throughput is highest with one shard. Independent logs remove software coordination, not the device.
* **`everysec` fsyncs on the shard thread**, which stalls that shard for the length of the sync (26-36 ms measured). A background sync thread would avoid this; it is not built.
* **`--max-batch 1` is a benchmark baseline, not a mode:** the batch loop visits rings in fixed order, so with a batch of one the second I/O thread can starve. The default is unaffected (64 per ring per pass).
* No auth, TLS, replication or IPv6.

## 7. Verification

| Claim | Evidence |
|---|---|
| Parser, store, WAL | Unit tests: parser rejections; store vs `std::unordered_map` over 200k random ops; WAL truncated at every byte offset, every torn-tail/refusal rule, META, injected `fdatasync`/`write` failures, expiry replay |
| No races, no memory errors | ASan/UBSan and TSan run the whole suite, including the server with 1 and 3 I/O threads |
| Per-key linearizability (single writer), sleep protocol | `tests/test_shards.cpp`: 4 threads x 8 requests in flight against tiny rings; each read must match an operation between the last acknowledged and last issued one and never go backwards. Disabling `notify()` trips its lost-wake-up watchdog |
| Crash consistency | `tests/crash_harness.py`: SIGKILL at random points, single-writer clients with issued/acknowledged logs, every key checked after every restart (results in README: 1,500 kills over the three modes plus 100 large-value kills with 16 real torn tails, 0 lost acknowledged writes). A deliberately lossy server is caught immediately |
| Backpressure | Slow-reader test: a non-reading client pipelining 400 x 512 KiB GETs gets ~6 served; RSS growth is within noise |

**Not demonstrated:** `fdatasync` durability against real power loss (SIGKILL leaves the page cache intact; argued from the code and the failure-injection test), behaviour on filesystems with unusual flush semantics, and any multi-writer-per-key ordering beyond what a single shard thread serialises trivially.
