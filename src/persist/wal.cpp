#include "persist/wal.hpp"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <stdexcept>

#include "util/log.hpp"

namespace kvx::wal {
namespace {

constexpr int64_t kSyncIntervalMs = 1000;

bool all_zero(std::string_view s) {
  return std::all_of(s.begin(), s.end(), [](char c) { return c == 0; });
}

void fsync_dir(const std::string& path) {
  const size_t slash = path.rfind('/');
  const std::string dir = slash == std::string::npos ? "." : path.substr(0, std::max<size_t>(slash, 1));
  Fd d = own(open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC), "open wal dir");
  if (fsync(d.get()) < 0) throw_errno("fsync wal dir");
}

// Replays the log and returns the offset where valid data ends. Torn-tail rules (only the end of
// the file may be damaged, because only the end was being written when a crash happened):
//   * fewer than 8 bytes, or a record that extends past EOF             -> incomplete record
//   * a zero length field with nothing but zeros to EOF                 -> zero fill
//   * a CRC mismatch on the record that ends at EOF (or is followed
//     only by zeros)                                                    -> bad CRC on last record
// Everything else (CRC mismatch mid-file, absurd length, unknown type or malformed body under a
// valid CRC) is corruption of acknowledged data: refuse, do not guess.
size_t scan(const std::string& path, int fd, const Wal::Apply& apply, RecoveryInfo& info, size_t& file_size) {
  struct stat st;
  if (fstat(fd, &st) < 0) throw_errno("fstat wal");
  file_size = static_cast<size_t>(st.st_size);
  if (file_size == 0) return 0;
  void* m = mmap(nullptr, file_size, PROT_READ, MAP_PRIVATE, fd, 0);
  if (m == MAP_FAILED) throw_errno("mmap wal");
  struct Unmap { void* p; size_t n; ~Unmap() { munmap(p, n); } } guard{m, file_size};

  const std::string_view all(static_cast<const char*>(m), file_size);
  size_t off = 0;
  auto torn = [&](const char* why) {
    info.torn_bytes = file_size - off;
    info.torn_reason = why;
    return off;
  };
  auto corrupt = [&](const char* why) -> size_t {
    throw std::runtime_error(path + ": corrupt WAL at offset " + std::to_string(off) + " (" + why +
                             "); refusing to start, nothing was modified");
  };
  while (off < file_size) {
    const std::string_view rest = all.substr(off);
    Record r;
    size_t total;
    switch (decode(rest, r, total)) {
      case Status::Ok:
        apply(r);
        ++info.records;
        off += total;
        break;
      case Status::Incomplete:
        return torn("incomplete record");
      case Status::BadLen: {
        uint32_t len;
        std::memcpy(&len, rest.data(), 4);
        if (len == 0 && all_zero(rest)) return torn("zero fill");
        return corrupt("invalid record length");
      }
      case Status::BadCrc:
        if (total == rest.size() || all_zero(rest.substr(total))) return torn("bad crc on last record");
        return corrupt("CRC mismatch before end of log");
      case Status::BadBody:
        return corrupt("malformed record under a valid CRC");
    }
  }
  return off;
}

}  // namespace

Wal::Wal(const std::string& path, Durability d, const Apply& apply) : path_(path), dur_(d) {
  fd_ = own(open(path.c_str(), O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0644), "open wal");
  size_t size = 0;
  const size_t valid = scan(path, fd_.get(), apply, rec_, size);
  if (valid < size) {
    KVX_WARN("%s: torn tail (%s): truncating %zu bytes at offset %zu, %lu records recovered", path.c_str(),
             rec_.torn_reason, size - valid, valid, static_cast<unsigned long>(rec_.records));
    if (ftruncate(fd_.get(), static_cast<off_t>(valid)) < 0) throw_errno("ftruncate wal");
    if (fsync(fd_.get()) < 0) throw_errno("fsync wal after truncate");
  }
  good_size_ = valid;
  fsync_dir(path);  // the file's directory entry must be durable before we ack anything into it
}

void Wal::latch(const char* what, int err) {
  latched_ = true;
  st_.latched = true;
  KVX_WARN("%s: %s failed (%s): shard is now read-only, restart to recover", path_.c_str(), what, std::strerror(err));
}

bool Wal::do_sync() {
  const auto t0 = std::chrono::steady_clock::now();
  if (g_hooks.sync(fd_.get()) < 0) {
    latch("fdatasync", errno);  // never retried: see class comment
    return false;
  }
  st_.sync_ns += static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
  ++st_.syncs;
  dirty_ = false;
  return true;
}

bool Wal::commit(int64_t now_ms) {
  if (pending_ == 0) return !latched_;
  const uint64_t n = pending_;
  pending_ = 0;
  if (latched_) { buf_.clear(); return false; }
  size_t off = 0;
  while (off < buf_.size()) {
    const ssize_t w = g_hooks.write(fd_.get(), buf_.data() + off, buf_.size() - off);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) {
      latch("write", w < 0 ? errno : EIO);
      if (ftruncate(fd_.get(), static_cast<off_t>(good_size_)) < 0) KVX_WARN("%s: could not drop the partial batch", path_.c_str());
      buf_.clear();
      return false;
    }
    off += static_cast<size_t>(w);
  }
  good_size_ += buf_.size();
  ++st_.commits;
  st_.records += n;
  st_.bytes += buf_.size();
  buf_.clear();
  if (buf_.capacity() > (1u << 20)) std::string().swap(buf_);
  dirty_ = true;
  if (dur_ == Durability::Always) return do_sync();
  if (dur_ == Durability::EverySec) return maybe_sync(now_ms);
  return true;
}

bool Wal::maybe_sync(int64_t now_ms) {
  if (latched_) return false;
  if (dur_ != Durability::EverySec || !dirty_ || now_ms - last_sync_ms_ < kSyncIntervalMs) return true;
  last_sync_ms_ = now_ms;
  return do_sync();
}

int Wal::ms_until_sync(int64_t now_ms) const {
  if (latched_ || dur_ != Durability::EverySec || !dirty_) return -1;
  return static_cast<int>(std::max<int64_t>(0, last_sync_ms_ + kSyncIntervalMs - now_ms));
}

void Wal::final_sync() {
  if (!latched_ && dirty_) do_sync();
}

}  // namespace kvx::wal
