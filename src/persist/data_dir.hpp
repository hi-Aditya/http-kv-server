#pragma once
#include <cstdint>
#include <string>

#include "util/fd.hpp"

namespace kvx {

// The data directory: an exclusive lock plus the META file (shard count + hash seed).
//   * LOCK is flock()ed for the life of the object: a second server on the same directory, or a
//     leftover process, fails fast instead of interleaving two writers into one log.
//   * META pins the shard count and hash seed. Keys are placed by hash(seed) and shard count, so a
//     different value would silently route existing keys to the wrong shard: refuse instead.
//     (There is no resharding.) A missing META next to existing shard-*.wal files is also refused.
// Throws std::runtime_error with an actionable message, std::system_error on I/O errors.
class DataDir {
 public:
  DataDir(const std::string& dir, uint32_t shards, uint64_t fresh_seed);
  uint64_t seed() const { return seed_; }
  std::string wal_path(size_t shard) const { return dir_ + "/shard-" + std::to_string(shard) + ".wal"; }

 private:
  std::string dir_;
  Fd lock_;
  uint64_t seed_ = 0;
};

}  // namespace kvx
