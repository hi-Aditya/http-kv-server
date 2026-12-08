#pragma once
#include <bit>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

#include "util/crc32c.hpp"

namespace kvx::wal {

static_assert(std::endian::native == std::endian::little, "WAL format is little-endian");

// Record: | len u32 | crc u32 | type u8 | body ... |, len = 1 + body size (everything after crc).
// crc = CRC32C over the four len bytes followed by type + body, so a damaged length is caught too.
//   Put body: expire_ms i64 (absolute unix ms, 0 = none) | klen u16 | vlen u32 | key | value
//   Del body: klen u16 | key
enum class Type : uint8_t { Put = 1, Del = 2 };

struct Record {
  Type type = Type::Put;
  int64_t expire_ms = 0;
  std::string_view key, value;
};

inline constexpr size_t kPrefix = 8;                       // len + crc
inline constexpr size_t kMaxValue = 1u << 20;              // == http::kMaxBody; larger values are never logged
inline constexpr size_t kMaxLen = 1 + 14 + 65535 + kMaxValue;

inline void put_u(std::string& s, uint64_t v, size_t bytes) { s.append(reinterpret_cast<const char*>(&v), bytes); }

// Appends one record to `out`.
inline void encode(std::string& out, Type type, std::string_view key, std::string_view value, int64_t expire_ms) {
  const size_t start = out.size();
  const size_t body = type == Type::Put ? 14 + key.size() + value.size() : 2 + key.size();
  put_u(out, 1 + body, 4);
  put_u(out, 0, 4);  // crc placeholder
  out.push_back(static_cast<char>(type));
  if (type == Type::Put) {
    put_u(out, static_cast<uint64_t>(expire_ms), 8);
    put_u(out, key.size(), 2);
    put_u(out, value.size(), 4);
  } else {
    put_u(out, key.size(), 2);
  }
  out.append(key);
  if (type == Type::Put) out.append(value);
  uint32_t crc = crc32c(out.data() + start, 4);
  crc = crc32c(out.data() + start + kPrefix, out.size() - start - kPrefix, crc);
  std::memcpy(out.data() + start + 4, &crc, 4);
}

enum class Status { Ok, Incomplete, BadLen, BadCrc, BadBody };

// Decodes the record at the start of `buf`. `total` (bytes of the whole record) is set whenever
// the length field was readable and sane, i.e. for Ok, BadCrc and BadBody.
inline Status decode(std::string_view buf, Record& rec, size_t& total) {
  total = 0;
  if (buf.size() < kPrefix) return Status::Incomplete;
  uint32_t len, crc;
  std::memcpy(&len, buf.data(), 4);
  std::memcpy(&crc, buf.data() + 4, 4);
  if (len < 1 || len > kMaxLen) return Status::BadLen;
  if (buf.size() - kPrefix < len) return Status::Incomplete;
  total = kPrefix + len;
  uint32_t want = crc32c(buf.data(), 4);
  want = crc32c(buf.data() + kPrefix, len, want);
  if (want != crc) return Status::BadCrc;

  std::string_view b = buf.substr(kPrefix, len);
  const auto type = static_cast<Type>(b[0]);
  b.remove_prefix(1);
  uint16_t klen;
  uint32_t vlen = 0;
  if (type == Type::Put) {
    if (b.size() < 14) return Status::BadBody;
    std::memcpy(&rec.expire_ms, b.data(), 8);
    std::memcpy(&klen, b.data() + 8, 2);
    std::memcpy(&vlen, b.data() + 10, 4);
    b.remove_prefix(14);
  } else if (type == Type::Del) {
    if (b.size() < 2) return Status::BadBody;
    std::memcpy(&klen, b.data(), 2);
    rec.expire_ms = 0;
    b.remove_prefix(2);
  } else {
    return Status::BadBody;
  }
  if (b.size() != static_cast<size_t>(klen) + vlen || vlen > kMaxValue) return Status::BadBody;
  rec.type = type;
  rec.key = b.substr(0, klen);
  rec.value = b.substr(klen);
  return Status::Ok;
}

}  // namespace kvx::wal
