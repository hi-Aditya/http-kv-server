// WAL / recovery / META unit tests. Real files in a temp dir; failures are injected through
// wal::g_hooks (no simulated filesystem).
#include <poll.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "persist/data_dir.hpp"
#include "persist/wal.hpp"
#include "shard/shard.hpp"

using namespace kvx;
namespace fs = std::filesystem;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

static std::string read_file(const fs::path& p) { std::ifstream f(p, std::ios::binary); std::ostringstream s; s << f.rdbuf(); return s.str(); }
static void write_file(const fs::path& p, const std::string& d) { std::ofstream f(p, std::ios::binary | std::ios::trunc); f << d; }
static fs::path fresh_dir(const char* name) {
  fs::path d = fs::temp_directory_path() / ("kvx_test_wal_" + std::to_string(getpid()) + "_" + name);
  fs::remove_all(d); fs::create_directories(d);
  return d;
}

static std::string show(const wal::Record& r) {
  return (r.type == wal::Type::Put ? "P:" : "D:") + std::string(r.key) + "=" + std::string(r.value) + "@" + std::to_string(r.expire_ms);
}
struct Opened { std::vector<std::string> recs; const char* torn; uint64_t size_after; };
static Opened open_collect(const fs::path& p) {
  Opened o;
  wal::Wal w(p.string(), wal::Durability::None, [&](const wal::Record& r) { o.recs.push_back(show(r)); });
  o.torn = w.recovery().torn_reason;
  o.size_after = fs::file_size(p);
  return o;
}
static bool opens_ok(const fs::path& p) { try { open_collect(p); return true; } catch (const std::runtime_error&) { return false; } }

static void test_crc_and_format() {
  const std::string nine = "123456789";
  CHECK(crc32c(nine.data(), 9) == 0xE3069283u && crc32c_sw(nine.data(), 9) == 0xE3069283u);
  CHECK(crc32c(std::string(32, '\0').data(), 32) == 0x8A9136AAu);
  CHECK(crc32c(std::string(32, '\xff').data(), 32) == 0x62A8AB43u);
  std::mt19937 rng(1);
  std::string buf(300, 0);
  for (char& c : buf) c = static_cast<char>(rng());
  for (size_t n = 0; n <= 300; n += 7) {
    CHECK(crc32c(buf.data(), n) == crc32c_sw(buf.data(), n));                                  // hardware == software
    CHECK(crc32c(buf.data() + n / 2, n - n / 2, crc32c(buf.data(), n / 2)) == crc32c(buf.data(), n));  // chaining
  }
  std::string rec;
  wal::encode(rec, wal::Type::Put, "key", "value", 1234);
  wal::Record r; size_t total = 0;
  CHECK(wal::decode(rec, r, total) == wal::Status::Ok && total == rec.size() && show(r) == "P:key=value@1234");
  for (size_t i = 0; i < rec.size(); ++i) {  // any single flipped byte must be detected
    std::string bad = rec; bad[i] = static_cast<char>(bad[i] ^ 0x40);
    CHECK(wal::decode(bad, r, total) != wal::Status::Ok);
  }
  for (size_t n = 0; n < rec.size(); ++n) CHECK(wal::decode(std::string_view(rec).substr(0, n), r, total) == wal::Status::Incomplete);
  std::string del;
  wal::encode(del, wal::Type::Del, "gone", {}, 0);
  CHECK(wal::decode(del, r, total) == wal::Status::Ok && show(r) == "D:gone=@0");
}

// Builds a log of `n` records through the real Wal API; returns the expected records and the
// byte offset at which each record ends.
static void build_log(const fs::path& p, int n, std::vector<std::string>& exp, std::vector<size_t>& ends) {
  fs::remove(p);
  wal::Wal w(p.string(), wal::Durability::None, [](const wal::Record&) {});
  for (int i = 0; i < n; ++i) {
    const std::string k = "key" + std::to_string(i), v(static_cast<size_t>(i * 13 % 70) + (i == 5 ? 3000 : 0), static_cast<char>('a' + i));
    if (i % 4 == 3) { w.del(k); exp.push_back("D:" + k + "=@0"); }
    else { w.put(k, v, i % 3 == 0 ? 0 : 9000000000000 + i); exp.push_back("P:" + k + "=" + v + "@" + std::to_string(i % 3 == 0 ? 0 : 9000000000000 + i)); }
    CHECK(w.commit(0));
    ends.push_back(fs::file_size(p));
  }
}

static void test_torn_tail_every_offset(const fs::path& dir) {
  std::vector<std::string> exp; std::vector<size_t> ends;
  build_log(dir / "full.wal", 14, exp, ends);
  const std::string full = read_file(dir / "full.wal");
  for (size_t k = 0; k <= full.size(); ++k) {   // truncate at EVERY byte offset
    write_file(dir / "t.wal", full.substr(0, k));
    size_t whole = 0;
    while (whole < ends.size() && ends[whole] <= k) ++whole;
    const size_t keep = whole ? ends[whole - 1] : 0;
    Opened o = open_collect(dir / "t.wal");
    CHECK(o.recs == std::vector<std::string>(exp.begin(), exp.begin() + static_cast<long>(whole)));
    CHECK(o.size_after == keep && (o.torn == nullptr) == (k == keep));
    if (k % 37 == 0) {  // the log keeps working after recovery: append, reopen, nothing lost or duplicated
      { wal::Wal w((dir / "t.wal").string(), wal::Durability::None, [](const wal::Record&) {}); w.put("after", "x", 0); CHECK(w.commit(0)); }
      Opened again = open_collect(dir / "t.wal");
      CHECK(again.torn == nullptr && again.recs.size() == whole + 1 && again.recs.back() == "P:after=x@0");
    }
  }
}

static void test_other_torn_forms_and_corruption(const fs::path& dir) {
  std::vector<std::string> exp; std::vector<size_t> ends;
  build_log(dir / "full.wal", 10, exp, ends);
  const std::string full = read_file(dir / "full.wal");
  const size_t last_start = ends[ends.size() - 2], n9 = exp.size() - 1;
  auto expect_prefix = [&](const std::string& data, size_t records, size_t size_after, const char* reason, const char* what) {
    write_file(dir / "t.wal", data);
    Opened o = open_collect(dir / "t.wal");
    if (o.recs != std::vector<std::string>(exp.begin(), exp.begin() + static_cast<long>(records)) || o.size_after != size_after ||
        !o.torn || std::strcmp(o.torn, reason) != 0) { std::printf("FAIL: %s\n", what); ++g_fail; }
  };
  for (size_t z : {1u, 3u, 7u, 8u, 9u, 64u, 4096u})   // zero fill after the last record
    expect_prefix(full + std::string(z, '\0'), exp.size(), full.size(), z < 8 ? "incomplete record" : "zero fill", "zero fill tail");
  {  // last record torn mid-way, then zero-filled (file extended with zeros by the filesystem)
    std::string d = full.substr(0, last_start + (full.size() - last_start) / 2) + std::string(4096, '\0');
    expect_prefix(d, n9, last_start, "bad crc on last record", "torn record followed by zeros");
  }
  for (size_t off : {full.size() - 1, last_start + 5}) {  // flipped bit in last record's body / crc field
    std::string d = full; d[off] = static_cast<char>(d[off] ^ 1);
    expect_prefix(d, n9, last_start, "bad crc on last record", "bad crc on last record");
  }
  {  // damage anywhere before the last record must refuse, and must not touch the file
    for (size_t off : {size_t{9}, ends[1] + 6, ends[4] + 20}) {
      std::string d = full; d[off] = static_cast<char>(d[off] ^ 1);
      write_file(dir / "t.wal", d);
      CHECK(!opens_ok(dir / "t.wal") && read_file(dir / "t.wal") == d);
    }
    std::string d = full; std::memset(d.data() + ends[2], 0xFF, 4);  // absurd length mid-file
    write_file(dir / "t.wal", d);
    CHECK(!opens_ok(dir / "t.wal") && read_file(dir / "t.wal") == d);
    d = full.substr(0, ends[3]) + std::string(8, '\0') + full.substr(ends[3]);  // zero header, data after it
    write_file(dir / "t.wal", d);
    CHECK(!opens_ok(dir / "t.wal"));
  }
  {  // valid CRC but unknown record type: a writer bug or a newer format, never a torn tail
    std::string rec; wal::encode(rec, wal::Type::Del, "k", {}, 0);
    rec[8] = 9;
    uint32_t crc = crc32c(rec.data(), 4); crc = crc32c(rec.data() + 8, rec.size() - 8, crc);
    std::memcpy(rec.data() + 4, &crc, 4);
    write_file(dir / "t.wal", full.substr(0, ends[2]) + rec + full.substr(ends[2]));
    CHECK(!opens_ok(dir / "t.wal"));
  }
}

static void test_data_dir() {
  fs::path d = fresh_dir("meta");
  { DataDir a(d.string(), 4, 777); CHECK(a.seed() == 777);
    bool locked = false;
    try { DataDir b(d.string(), 4, 1); } catch (const std::runtime_error& e) { locked = std::strstr(e.what(), "locked") != nullptr; }
    CHECK(locked); }
  { DataDir a(d.string(), 4, 999); CHECK(a.seed() == 777); }  // META wins over the fresh seed
  bool refused = false;
  try { DataDir a(d.string(), 8, 1); } catch (const std::runtime_error& e) { refused = std::strstr(e.what(), "4 shards") != nullptr; }
  CHECK(refused);
  std::string meta = read_file(d / "META");
  meta[14] = static_cast<char>(meta[14] ^ 1);  write_file(d / "META", meta);
  refused = false;
  try { DataDir a(d.string(), 4, 1); } catch (const std::runtime_error&) { refused = true; }
  CHECK(refused);
  fs::remove(d / "META"); write_file(d / "shard-0.wal", "");
  refused = false;
  try { DataDir a(d.string(), 4, 1); } catch (const std::runtime_error& e) { refused = std::strstr(e.what(), "META is missing") != nullptr; }
  CHECK(refused);
}

static int g_syncs = 0;
static int counting_sync(int) { ++g_syncs; return 0; }
static void test_durability_modes(const fs::path& dir) {
  auto run = [&](wal::Durability m, const std::vector<int64_t>& times) {
    fs::remove(dir / "m.wal"); g_syncs = 0;
    wal::g_hooks.sync = counting_sync;
    wal::Wal w((dir / "m.wal").string(), m, [](const wal::Record&) {});
    for (int64_t t : times) { w.put("k", "v", 0); CHECK(w.commit(t)); }
    return w;
  };
  { run(wal::Durability::Always, {0, 0, 0, 0, 0}); CHECK(g_syncs == 5); }
  { wal::Wal w = run(wal::Durability::None, {0, 1, 2, 3, 4}); CHECK(g_syncs == 0 && w.ms_until_sync(10) == -1); w.final_sync(); CHECK(g_syncs == 1); }
  { wal::Wal w = run(wal::Durability::EverySec, {5000, 5100, 5200});   // first commit is due, the rest are not
    CHECK(g_syncs == 1 && w.ms_until_sync(5200) == 800);
    CHECK(w.maybe_sync(5999) && g_syncs == 1 && w.maybe_sync(6000) && g_syncs == 2 && w.ms_until_sync(6000) == -1);
    w.maybe_sync(99999); CHECK(g_syncs == 2); }   // nothing dirty: no sync
  wal::g_hooks = wal::Hooks{};
}

// One request/response through a single-shard ShardSet, the way an I/O thread does it.
static std::string rt(ShardSet& ss, http::Op op, const std::string& key, const std::string& val = "") {
  std::string out;
  while (!ss.submit(0, 0, Req{&out, &out, {op, 0, key}, val, true})) std::this_thread::yield();
  ss.kick(0);
  bool done = false;
  Notifier& nt = ss.io_notifier(0);
  while (!done) {
    ss.poll_done(0, [&](void*) { done = true; });
    if (done) break;
    nt.announce_sleep();
    if (ss.done_pending(0)) { nt.cancel_sleep(); continue; }
    pollfd p{nt.fd(), POLLIN, 0};
    poll(&p, 1, 5000);
    nt.cancel_sleep();
    nt.drain();
  }
  return out;
}
static int st(const std::string& r) { return std::atoi(r.c_str() + 9); }
static std::string body(const std::string& r) { return r.substr(r.find("\r\n\r\n") + 4); }

static ShardSet::Options shard_opts(const fs::path& wal_path) {
  ShardSet::Options o;
  o.shards = 1; o.io_threads = 1; o.req_slots = 8; o.done_slots = 8; o.mem_limit = 16u << 20; o.seed = 5;
  o.data_dir = wal_path.parent_path().string(); o.wal_paths = {wal_path.string()};
  return o;
}
static int fail_sync(int) { errno = EIO; return -1; }
static ssize_t fail_write(int, const void*, size_t) { errno = ENOSPC; return -1; }

static void test_latch_and_replay(const fs::path& dir) {
  const fs::path p = dir / "shard-0.wal";
  fs::remove(p);
  {
    ShardSet ss(shard_opts(p)); ss.start();
    CHECK(st(rt(ss, http::Op::Put, "a", "1")) == 201 && st(rt(ss, http::Op::Put, "z", "9")) == 201);
    wal::g_hooks.sync = fail_sync;                          // the disk "fails" on the next fdatasync
    CHECK(st(rt(ss, http::Op::Put, "b", "2")) == 503);      // the batch is not durable: not acknowledged
    CHECK(ss.snapshot(0).read_only == 1);
    CHECK(st(rt(ss, http::Op::Put, "c", "3")) == 503 && st(rt(ss, http::Op::Del, "a")) == 503);  // latched: writes refused
    CHECK(body(rt(ss, http::Op::Get, "a")) == "1");         // reads still served
    CHECK(st(rt(ss, http::Op::Get, "c")) == 404);           // a write refused while latched is never applied
    wal::g_hooks = wal::Hooks{};
    CHECK(st(rt(ss, http::Op::Put, "d", "4")) == 503);      // and the latch is permanent (no retry)
    ss.stop();
  }
  {
    ShardSet ss(shard_opts(p)); ss.start();                 // restart: every acknowledged write is there
    CHECK(body(rt(ss, http::Op::Get, "a")) == "1" && body(rt(ss, http::Op::Get, "z")) == "9");
    CHECK(st(rt(ss, http::Op::Get, "c")) == 404 && st(rt(ss, http::Op::Get, "d")) == 404);
    CHECK(ss.snapshot(0).read_only == 0 && st(rt(ss, http::Op::Put, "e", "5")) == 201);  // a fresh process is writable
    const uint64_t size = fs::file_size(p);
    wal::g_hooks.write = fail_write;                        // write failure: batch refused, partial data dropped
    CHECK(st(rt(ss, http::Op::Put, "f", "6")) == 503 && fs::file_size(p) == size && ss.snapshot(0).read_only == 1);
    wal::g_hooks = wal::Hooks{};
    ss.stop();
  }
  fs::remove(p);
  {  // expiry is replayed as an absolute time; an expired put supersedes (deletes) the older value
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    {
      wal::Wal w(p.string(), wal::Durability::None, [](const wal::Record&) {});
      w.put("old", "1", 0); w.put("old", "2", now - 1000); w.put("fresh", "x", now + 3600000); w.put("perm", "y", 0); w.del("never-existed");
      CHECK(w.commit(0));
    }
    ShardSet ss(shard_opts(p)); ss.start();
    CHECK(st(rt(ss, http::Op::Get, "old")) == 404 && body(rt(ss, http::Op::Get, "fresh")) == "x" && body(rt(ss, http::Op::Get, "perm")) == "y");
    ss.stop();
  }
}

int main() {
  const fs::path dir = fresh_dir("main");
  test_crc_and_format();
  test_torn_tail_every_offset(dir);
  test_other_torn_forms_and_corruption(dir);
  test_data_dir();
  test_durability_modes(dir);
  test_latch_and_replay(dir);
  fs::remove_all(dir);
  std::printf(g_fail ? "%d FAILED\n" : "all wal tests passed\n", g_fail);
  return g_fail ? 1 : 0;
}
