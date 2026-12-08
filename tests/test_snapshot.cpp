// Snapshot + compaction tests (ShardLog). Real files in a temp dir; the four steps of the compaction
// protocol are interrupted deterministically through wal::g_hooks.crash_step, and I/O failures are
// injected through the same hooks. Every case is checked against a std::map model.
#include <cerrno>
#include <cstring>
#include <vector>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>

#include "persist/shard_log.hpp"
#include "util/crc32c.hpp"

using namespace kvx;
namespace fs = std::filesystem;
using Model = std::map<std::string, std::string>;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

static std::string slurp(const fs::path& p) { std::ifstream f(p, std::ios::binary); std::ostringstream s; s << f.rdbuf(); return s.str(); }
static void spit(const fs::path& p, const std::string& d) { std::ofstream f(p, std::ios::binary | std::ios::trunc); f << d; }
static std::set<std::string> listing(const fs::path& d) {
  std::set<std::string> s;
  for (auto& e : fs::directory_iterator(d)) s.insert(e.path().filename().string() + ":" + std::to_string(fs::file_size(e.path())));
  return s;
}

struct Fx {
  fs::path dir;
  ShardFiles files;
  Model model;      // what the log is supposed to contain
  Model recovered;  // what the last open replayed
  std::unique_ptr<ShardLog> log;

  explicit Fx(const char* name) {
    dir = fs::temp_directory_path() / ("kvx_test_snap_" + std::to_string(getpid()) + "_" + name);
    fs::remove_all(dir); fs::create_directories(dir);
    files = ShardFiles{dir.string(), 0};
  }
  ~Fx() { log.reset(); fs::remove_all(dir); }

  void open() {
    recovered.clear();
    log.reset();
    log = std::make_unique<ShardLog>(files, wal::Durability::None, [this](const wal::Record& r) {
      if (r.type == wal::Type::Put) recovered[std::string(r.key)] = std::string(r.value);
      else recovered.erase(std::string(r.key));
    });
  }
  void put(const std::string& k, const std::string& v) { log->wal().put(k, v, 0); CHECK(log->wal().commit(0)); model[k] = v; }
  void del(const std::string& k) { log->wal().del(k); CHECK(log->wal().commit(0)); model.erase(k); }
  void fill(int n, int salt) { for (int i = 0; i < n; ++i) put("k" + std::to_string(i % 37), "v" + std::to_string(salt * 1000 + i)); del("k3"); del("k5"); }
  ShardLog::Compaction compact() {
    return log->compact([this](const ShardLog::Sink& s) { for (auto& [k, v] : model) s(k, v, 0); });
  }
  bool same() { return recovered == model; }
};

static int fail_sync(int) { errno = EIO; return -1; }
static ssize_t fail_write(int, const void*, size_t) { errno = ENOSPC; return -1; }

static void test_roundtrip() {
  Fx f("rt");
  f.open(); f.fill(200, 1);
  CHECK(f.compact() == ShardLog::Compaction::Done);
  CHECK(f.log->generation() == 1 && fs::exists(f.files.snap()) && fs::exists(f.files.wal(1)) && !fs::exists(f.files.wal(0)));
  CHECK(f.log->wal().size() == 0);
  f.fill(50, 2);                       // writes after the snapshot go to the new log
  f.open(); CHECK(f.same()); CHECK(f.log->generation() == 1 && f.log->snapshot_entries() > 0);
  CHECK(f.compact() == ShardLog::Compaction::Done && f.log->generation() == 2);
  CHECK(!fs::exists(f.files.wal(1)) && fs::exists(f.files.wal(2)));
  f.open(); CHECK(f.same());
  f.model.clear(); f.log->wal().del("k0"); f.log->wal().commit(0);  // empty snapshot is legal
  for (auto& [k, v] : Model(f.recovered)) { f.log->wal().del(k); }
  f.log->wal().commit(0);
  CHECK(f.compact() == ShardLog::Compaction::Done);
  f.open(); CHECK(f.same() && f.recovered.empty());
}

static void test_expiry_in_snapshot() {
  Fx f("exp");
  f.open();
  f.log->compact([](const ShardLog::Sink& s) { s("a", "1", 123456789); s("b", "2", 0); });
  Model got; std::map<std::string, int64_t> exp;
  f.log.reset();
  ShardLog l(f.files, wal::Durability::None, [&](const wal::Record& r) { got[std::string(r.key)] = std::string(r.value); exp[std::string(r.key)] = r.expire_ms; });
  CHECK(got.size() == 2 && exp["a"] == 123456789 && exp["b"] == 0);
}

static void test_crash_at_every_step() {
  for (int step = 1; step <= 4; ++step) {
    for (int round = 0; round < 2; ++round) {   // round 1: crash during a compaction that follows a completed one
      Fx f(("crash" + std::to_string(step) + "_" + std::to_string(round)).c_str());
      f.open(); f.fill(120, 1);
      if (round) { CHECK(f.compact() == ShardLog::Compaction::Done); f.fill(60, 2); }
      wal::g_hooks.crash_step = step;
      bool crashed = false;
      try { f.compact(); } catch (const wal::SimulatedCrash&) { crashed = true; }
      wal::g_hooks = wal::Hooks{};
      CHECK(crashed);
      f.open();                                   // recover from whatever the crash left
      CHECK(f.same());
      CHECK(!fs::exists(f.files.snap_tmp()));
      f.fill(30, 3);                              // and the store keeps working
      CHECK(f.compact() == ShardLog::Compaction::Done);
      f.open(); CHECK(f.same());
      int logs = 0;
      for (auto& e : fs::directory_iterator(f.dir)) if (e.path().extension() == ".wal") ++logs;
      CHECK(logs == 1);                           // exactly one live log, no leftovers
    }
  }
}

static void test_corrupt_snapshot_refused() {
  Fx base("corrupt");
  base.open(); base.fill(100, 1);
  CHECK(base.compact() == ShardLog::Compaction::Done);
  base.fill(10, 2);
  base.log.reset();
  const std::string good = slurp(base.files.snap());
  auto set_crc = [](std::string& s) { uint32_t c = crc32c(s.data(), 24); std::memcpy(&s[24], &c, 4); };

  struct Case { const char* name; std::string bytes; };
  std::vector<Case> cases;
  { auto s = good; s[0] ^= 1; cases.push_back({"bad magic", s}); }
  { auto s = good; s[12] ^= 1; cases.push_back({"header byte flipped, crc stale", s}); }
  { auto s = good; uint64_t c; std::memcpy(&c, &s[16], 8); ++c; std::memcpy(&s[16], &c, 8); set_crc(s); cases.push_back({"count too high", s}); }
  { auto s = good; uint64_t c; std::memcpy(&c, &s[16], 8); --c; std::memcpy(&s[16], &c, 8); set_crc(s); cases.push_back({"count too low", s}); }
  { auto s = good; uint64_t g = 0; std::memcpy(&s[8], &g, 8); set_crc(s); cases.push_back({"generation 0", s}); }
  { auto s = good; s.resize(s.size() - 3); cases.push_back({"truncated", s}); }
  { auto s = good; s.resize(10); cases.push_back({"shorter than header", s}); }
  { auto s = good; s += "x"; cases.push_back({"trailing garbage", s}); }
  { auto s = good; s[s.size() / 2] ^= 0x40; cases.push_back({"record byte flipped", s}); }
  for (auto& c : cases) {
    spit(base.files.snap(), c.bytes);
    const auto before = listing(base.dir);
    bool refused = false;
    try { base.open(); } catch (const std::runtime_error&) { refused = true; }
    if (!refused) std::printf("not refused: %s\n", c.name);
    CHECK(refused);
    CHECK(listing(base.dir) == before);           // refusing modifies nothing
  }
  spit(base.files.snap(), good);
  base.open(); CHECK(base.same());                // the untouched snapshot still loads
}

static void test_leftovers_and_orphans() {
  Fx f("left");
  f.open(); f.fill(60, 1);
  CHECK(f.compact() == ShardLog::Compaction::Done);   // gen 1
  f.fill(20, 2);
  f.log.reset();
  const auto settled = listing(f.dir);

  spit(f.files.wal(0), "stale generation-0 log with junk that must never be replayed");
  spit(f.files.snap_tmp(), "half written snapshot");
  spit(f.files.wal(2), "");                            // orphan from a crash after step 2
  f.open(); CHECK(f.same());
  CHECK(listing(f.dir) == settled);                    // all three leftovers deleted

  spit(f.files.wal(2), "not empty");                   // newer than the snapshot and non-empty: cannot be explained
  const auto before = listing(f.dir);
  bool refused = false;
  try { f.open(); } catch (const std::runtime_error&) { refused = true; }
  CHECK(refused && listing(f.dir) == before);
  fs::remove(f.files.wal(2));

  fs::rename(f.files.wal(1), f.dir / "moved");         // snapshot says gen 1, its log is gone
  refused = false;
  try { f.open(); } catch (const std::runtime_error&) { refused = true; }
  CHECK(refused);
  fs::rename(f.dir / "moved", f.files.wal(1));
  f.open(); CHECK(f.same());
}

static void test_legacy_dir_without_snapshot() {
  Fx f("legacy");
  f.open(); f.fill(40, 1);                             // generation 0, file shard-0.wal, no snapshot
  CHECK(f.log->generation() == 0 && fs::exists(f.dir / "shard-0.wal") && !fs::exists(f.files.snap()));
  f.open(); CHECK(f.same());
}

static void test_failures() {
  {  // write error while writing the snapshot: aborted, nothing changed, old log keeps working
    Fx f("failw");
    f.open(); f.fill(80, 1);
    wal::g_hooks.write = fail_write;
    CHECK(f.compact() == ShardLog::Compaction::Aborted);
    wal::g_hooks = wal::Hooks{};
    CHECK(!fs::exists(f.files.snap_tmp()) && !fs::exists(f.files.snap()) && !fs::exists(f.files.wal(1)));
    CHECK(f.log->generation() == 0 && !f.log->wal().latched());
    f.fill(20, 2);                                     // still writable
    CHECK(f.compact() == ShardLog::Compaction::Done);  // and the retry works
    f.open(); CHECK(f.same());
  }
  {  // fsync error on the snapshot file: same
    Fx f("fails");
    f.open(); f.fill(80, 1);
    wal::g_hooks.sync = fail_sync;
    CHECK(f.compact() == ShardLog::Compaction::Aborted);
    wal::g_hooks = wal::Hooks{};
    CHECK(!fs::exists(f.files.snap_tmp()) && !fs::exists(f.files.snap()) && !f.log->wal().latched());
    f.open(); CHECK(f.same());
  }
  {  // the directory fsync after the rename fails: which generation survives is unknown -> latched
    Fx f("faild");
    f.open(); f.fill(80, 1);
    wal::g_hooks.dir_sync = fail_sync;
    CHECK(f.compact() == ShardLog::Compaction::Latched);
    wal::g_hooks = wal::Hooks{};
    CHECK(f.log->wal().latched());
    f.log->wal().put("late", "x", 0);
    CHECK(!f.log->wal().commit(0));                    // never acknowledged
    f.open(); CHECK(f.same());                         // and a restart is consistent
  }
}

int main() {
  test_roundtrip();
  test_expiry_in_snapshot();
  test_crash_at_every_step();
  test_corrupt_snapshot_refused();
  test_leftovers_and_orphans();
  test_legacy_dir_without_snapshot();
  test_failures();
  std::printf(g_fail ? "%d FAILED\n" : "all snapshot tests passed\n", g_fail);
  return g_fail ? 1 : 0;
}
