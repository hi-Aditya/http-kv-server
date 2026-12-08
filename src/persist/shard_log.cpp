#include "persist/shard_log.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <cstring>
#include <stdexcept>
#include <system_error>
#include <vector>

#include "util/crc32c.hpp"
#include "util/log.hpp"

namespace kvx {
namespace {

// Snapshot file: header | Put records (the WAL record codec, absolute expiry) ... Nothing else.
//   header = magic "KVXSNAP1" | generation u64 (>= 1) | entry count u64 | crc32c of the first 24 bytes
// The count is written last (pwrite) and the file is renamed into place only after it is synced,
// so a published snapshot is complete. A snapshot is therefore never "torn": any damage at all
// (bad header, bad record, wrong count, stray bytes) means disk corruption and recovery refuses.
constexpr char kMagic[8] = {'K', 'V', 'X', 'S', 'N', 'A', 'P', '1'};
constexpr size_t kHeader = 8 + 8 + 8 + 4;
constexpr size_t kFlushAt = 1u << 20;

[[noreturn]] void refuse(const std::string& path, const std::string& why) {
  throw std::runtime_error(path + ": " + why + "; refusing to start, nothing was modified");
}

void write_all(int fd, const std::string& buf, const char* what) {
  size_t off = 0;
  while (off < buf.size()) {
    const ssize_t w = wal::g_hooks.write(fd, buf.data() + off, buf.size() - off);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) {
      if (w == 0) errno = EIO;
      throw_errno(what);
    }
    off += static_cast<size_t>(w);
  }
}

// Writes every entry to `path` and syncs it. Returns the file size. Throws std::system_error.
uint64_t write_snapshot(const std::string& path, uint64_t gen, const ShardLog::Source& entries) {
  Fd fd = own(open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644), "create snapshot");
  std::string buf(kHeader, '\0');  // placeholder, rewritten below
  uint64_t count = 0, total = 0;
  auto flush = [&] {
    write_all(fd.get(), buf, "write snapshot");
    total += buf.size();
    buf.clear();
  };
  entries([&](std::string_view k, std::string_view v, int64_t expire) {
    wal::encode(buf, wal::Type::Put, k, v, expire);
    ++count;
    if (buf.size() >= kFlushAt) flush();
  });
  flush();
  char h[kHeader];
  std::memcpy(h, kMagic, 8);
  std::memcpy(h + 8, &gen, 8);
  std::memcpy(h + 16, &count, 8);
  const uint32_t crc = crc32c(h, 24);
  std::memcpy(h + 24, &crc, 4);
  if (pwrite(fd.get(), h, kHeader, 0) != static_cast<ssize_t>(kHeader)) throw_errno("write snapshot header");
  if (wal::g_hooks.sync(fd.get()) < 0) throw_errno("fsync snapshot");
  return total;
}

struct Loaded { uint64_t gen = 0, entries = 0, bytes = 0; };

// gen == 0 in the result: there is no snapshot file.
Loaded load_snapshot(const std::string& path, const wal::Wal::Apply& apply) {
  Fd fd(open(path.c_str(), O_RDONLY | O_CLOEXEC));
  if (fd.get() < 0) {
    if (errno == ENOENT) return {};
    throw_errno("open snapshot");
  }
  struct stat st;
  if (fstat(fd.get(), &st) < 0) throw_errno("fstat snapshot");
  const size_t size = static_cast<size_t>(st.st_size);
  if (size < kHeader) refuse(path, "snapshot is shorter than its header");
  void* m = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd.get(), 0);
  if (m == MAP_FAILED) throw_errno("mmap snapshot");
  struct Unmap { void* p; size_t n; ~Unmap() { munmap(p, n); } } guard{m, size};
  const std::string_view all(static_cast<const char*>(m), size);

  uint32_t crc;
  Loaded out;
  uint64_t count;
  std::memcpy(&crc, all.data() + 24, 4);
  std::memcpy(&out.gen, all.data() + 8, 8);
  std::memcpy(&count, all.data() + 16, 8);
  if (std::memcmp(all.data(), kMagic, 8) != 0) refuse(path, "not a snapshot file (bad magic)");
  if (crc != crc32c(all.data(), 24)) refuse(path, "snapshot header checksum mismatch");
  if (out.gen == 0) refuse(path, "snapshot has generation 0");

  size_t off = kHeader;
  while (off < size) {
    wal::Record r;
    size_t total;
    if (wal::decode(all.substr(off), r, total) != wal::Status::Ok || r.type != wal::Type::Put)
      refuse(path, "damaged snapshot record at offset " + std::to_string(off));
    apply(r);
    ++out.entries;
    off += total;
  }
  if (out.entries != count)
    refuse(path, "snapshot holds " + std::to_string(out.entries) + " entries but its header says " + std::to_string(count));
  out.bytes = size;
  return out;
}

// Generations of the shard's log files present in the directory (unordered).
std::vector<uint64_t> log_generations(const ShardFiles& f) {
  const std::string prefix = "shard-" + std::to_string(f.id) + ".";
  std::vector<uint64_t> gens;
  DIR* d = opendir(f.dir.c_str());
  if (!d) throw_errno("opendir data dir");
  while (const dirent* e = readdir(d)) {
    const std::string_view n = e->d_name;
    if (!n.starts_with(prefix)) continue;
    const std::string_view rest = n.substr(prefix.size());  // "wal" (generation 0) or "<digits>.wal"
    if (rest == "wal") { gens.push_back(0); continue; }
    if (!rest.ends_with(".wal")) continue;
    const std::string_view digits = rest.substr(0, rest.size() - 4);
    if (digits.empty() || digits.size() > 18 || digits[0] == '0' || digits.find_first_not_of("0123456789") != std::string_view::npos) continue;
    gens.push_back(std::strtoull(std::string(digits).c_str(), nullptr, 10));
  }
  closedir(d);
  return gens;
}

int dir_fsync(const std::string& dir) {
  const int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) return -1;
  const int rc = wal::g_hooks.dir_sync(fd);
  const int err = errno;
  close(fd);
  errno = err;
  return rc;
}

void unlink_quiet(const std::string& path) {
  if (unlink(path.c_str()) < 0 && errno != ENOENT) KVX_WARN("%s: could not delete: %s", path.c_str(), std::strerror(errno));
}

void crash_point(int step) {
  if (wal::g_hooks.crash_step == step) throw wal::SimulatedCrash{};
}

}  // namespace

std::string ShardFiles::wal(uint64_t gen) const {
  return dir + "/shard-" + std::to_string(id) + (gen == 0 ? "" : "." + std::to_string(gen)) + ".wal";
}

ShardLog::ShardLog(ShardFiles files, wal::Durability d, const wal::Wal::Apply& apply) : files_(std::move(files)), dur_(d) {
  const Loaded snap = load_snapshot(files_.snap(), apply);
  gen_ = snap.gen;
  snap_bytes_ = snap.bytes;
  snap_entries_ = snap.entries;

  // Which logs exist? Decide everything that can make us refuse before modifying anything.
  std::vector<uint64_t> leftovers;
  bool have_current = false;
  for (const uint64_t g : log_generations(files_)) {
    if (g == gen_) have_current = true;
    else if (g < gen_) leftovers.push_back(g);  // log(g) was superseded by the snapshot; step 4 never ran
    else {                                      // newer than the snapshot: step 2 ran, step 3 did not
      struct stat st;
      if (stat(files_.wal(g).c_str(), &st) < 0 || st.st_size != 0)
        refuse(files_.wal(g), "log of generation " + std::to_string(g) + " is newer than the snapshot (generation " + std::to_string(gen_) + ") and not empty");
      leftovers.push_back(g);
    }
  }
  if (gen_ > 0 && !have_current)
    refuse(files_.wal(gen_), "the snapshot is generation " + std::to_string(gen_) + " but its log file is missing");

  wal_.emplace(files_.wal(gen_), dur_, apply);  // replays, truncates a torn tail

  bool removed = false;
  if (unlink(files_.snap_tmp().c_str()) == 0) removed = true;
  for (const uint64_t g : leftovers) { unlink_quiet(files_.wal(g)); removed = true; }
  if (removed) {
    KVX_INFO("%s: removed leftovers of an interrupted compaction", files_.snap().c_str());
    if (dir_fsync(files_.dir) < 0) throw_errno("fsync data dir");
  }
}

ShardLog::Compaction ShardLog::compact(const Source& entries) {
  const uint64_t ng = gen_ + 1;
  const std::string tmp = files_.snap_tmp(), new_log = files_.wal(ng), old_log = files_.wal(gen_);

  uint64_t bytes = 0;
  try {
    bytes = write_snapshot(tmp, ng, entries);
  } catch (const std::system_error& e) {
    KVX_WARN("%s: snapshot failed (%s); compaction skipped, the log keeps growing", tmp.c_str(), e.what());
    unlink_quiet(tmp);
    return Compaction::Aborted;
  }
  crash_point(1);

  std::optional<wal::Wal> next;
  try {
    unlink_quiet(new_log);  // never a valid file: recovery deletes orphans, so this is only a defensive no-op
    next.emplace(new_log, dur_, [](const wal::Record&) {});  // creates it empty and fsyncs the directory
  } catch (const std::system_error& e) {
    KVX_WARN("%s: could not create the next log (%s); compaction skipped", new_log.c_str(), e.what());
    unlink_quiet(tmp);
    unlink_quiet(new_log);
    return Compaction::Aborted;
  }
  crash_point(2);

  if (rename(tmp.c_str(), files_.snap().c_str()) < 0) {
    KVX_WARN("%s: rename failed (%s); compaction skipped", tmp.c_str(), std::strerror(errno));
    unlink_quiet(tmp);
    unlink_quiet(new_log);
    return Compaction::Aborted;
  }
  crash_point(3);

  // From here on the new generation is the truth. Switch the in-memory log first, then make the
  // rename durable: writes are acknowledged into the new log only after this function returns.
  next->inherit(*wal_);
  wal_ = std::move(next);
  gen_ = ng;
  snap_bytes_ = bytes;
  if (dir_fsync(files_.dir) < 0) {
    wal_->fail("fsync of the data directory after the snapshot rename", errno);
    return Compaction::Latched;
  }

  unlink_quiet(old_log);
  if (dir_fsync(files_.dir) < 0) KVX_WARN("%s: fsync of the data directory failed after deleting the old log", files_.dir.c_str());
  crash_point(4);
  return Compaction::Done;
}

}  // namespace kvx
