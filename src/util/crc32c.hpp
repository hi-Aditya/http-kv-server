#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace kvx {
namespace crc_detail {
constexpr std::array<uint32_t, 256> make_table() {
  std::array<uint32_t, 256> t{};
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t c = i;
    for (int k = 0; k < 8; ++k) c = (c & 1) ? (c >> 1) ^ 0x82F63B78u : c >> 1;  // Castagnoli, reflected
    t[i] = c;
  }
  return t;
}
inline constexpr auto kTable = make_table();
}  // namespace crc_detail

// CRC32C. `seed` is a previous result, so crc32c(b, nb, crc32c(a, na)) == crc32c(a||b).
inline uint32_t crc32c_sw(const void* data, size_t n, uint32_t seed = 0) {
  const auto* p = static_cast<const unsigned char*>(data);
  uint32_t c = ~seed;
  while (n--) c = crc_detail::kTable[(c ^ *p++) & 0xFF] ^ (c >> 8);
  return ~c;
}

#if defined(__x86_64__) && defined(__GNUC__)
__attribute__((target("sse4.2"))) inline uint32_t crc32c_hw(const void* data, size_t n, uint32_t seed = 0) {
  const auto* p = static_cast<const unsigned char*>(data);
  unsigned long long c = ~seed & 0xFFFFFFFFu;
  while (n >= 8) {
    unsigned long long w;
    std::memcpy(&w, p, 8);
    c = __builtin_ia32_crc32di(c, w);
    p += 8;
    n -= 8;
  }
  auto c32 = static_cast<uint32_t>(c);
  while (n--) c32 = __builtin_ia32_crc32qi(c32, *p++);
  return ~c32;
}
inline uint32_t crc32c(const void* data, size_t n, uint32_t seed = 0) {
  static const bool hw = __builtin_cpu_supports("sse4.2");
  return hw ? crc32c_hw(data, n, seed) : crc32c_sw(data, n, seed);
}
#else
inline uint32_t crc32c(const void* data, size_t n, uint32_t seed = 0) { return crc32c_sw(data, n, seed); }
#endif

}  // namespace kvx
