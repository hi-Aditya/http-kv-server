#include "persist/data_dir.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>

#include <cstring>
#include <stdexcept>

#include "util/crc32c.hpp"

namespace kvx {
namespace {

constexpr char kMagic[8] = {'K', 'V', 'X', 'M', 'E', 'T', 'A', '1'};
constexpr size_t kMetaSize = 8 + 4 + 8 + 4;  // magic | shards u32 | seed u64 | crc32c of the first 20 bytes

void fsync_fd(int fd, const char* what) {
  if (fsync(fd) < 0) throw_errno(what);
}

bool has_wal_files(const std::string& dir) {
  DIR* d = opendir(dir.c_str());
  if (!d) throw_errno("opendir data dir");
  bool found = false;
  while (const dirent* e = readdir(d))
    if (std::strncmp(e->d_name, "shard-", 6) == 0) found = true;
  closedir(d);
  return found;
}

}  // namespace

DataDir::DataDir(const std::string& dir, uint32_t shards, uint64_t fresh_seed) : dir_(dir) {
  if (mkdir(dir.c_str(), 0755) < 0 && errno != EEXIST) throw_errno("mkdir data dir");
  Fd dfd = own(open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC), "open data dir");
  lock_ = own(open((dir + "/LOCK").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644), "open LOCK");
  if (flock(lock_.get(), LOCK_EX | LOCK_NB) < 0) {
    if (errno == EWOULDBLOCK) throw std::runtime_error(dir + ": data directory is locked by another process");
    throw_errno("flock");
  }

  const std::string meta = dir + "/META";
  Fd mf(open(meta.c_str(), O_RDONLY | O_CLOEXEC));
  if (mf.get() >= 0) {
    unsigned char b[kMetaSize + 1];
    const ssize_t n = read(mf.get(), b, sizeof b);
    uint32_t crc, sh;
    if (n != static_cast<ssize_t>(kMetaSize) || std::memcmp(b, kMagic, 8) != 0) throw std::runtime_error(meta + ": not a valid META file");
    std::memcpy(&crc, b + 20, 4);
    if (crc != crc32c(b, 20)) throw std::runtime_error(meta + ": META checksum mismatch");
    std::memcpy(&sh, b + 8, 4);
    std::memcpy(&seed_, b + 12, 8);
    if (sh != shards)
      throw std::runtime_error(dir + ": created with " + std::to_string(sh) + " shards but started with --shards " +
                               std::to_string(shards) + "; resharding is not supported");
    return;
  }
  if (errno != ENOENT) throw_errno("open META");
  if (has_wal_files(dir)) throw std::runtime_error(dir + ": shard WAL files exist but META is missing; refusing to guess the shard count and hash seed");

  seed_ = fresh_seed;
  unsigned char b[kMetaSize];
  std::memcpy(b, kMagic, 8);
  std::memcpy(b + 8, &shards, 4);
  std::memcpy(b + 12, &seed_, 8);
  const uint32_t crc = crc32c(b, 20);
  std::memcpy(b + 20, &crc, 4);
  const std::string tmp = meta + ".tmp";
  {
    Fd t = own(open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644), "create META.tmp");
    if (write(t.get(), b, kMetaSize) != static_cast<ssize_t>(kMetaSize)) throw_errno("write META");
    fsync_fd(t.get(), "fsync META");
  }
  if (rename(tmp.c_str(), meta.c_str()) < 0) throw_errno("rename META");
  fsync_fd(dfd.get(), "fsync data dir");
}

}  // namespace kvx
