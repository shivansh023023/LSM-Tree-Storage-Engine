#include "lsm/crc32c.h"

#include <array>
#include <cstring>

#if defined(__x86_64__) || defined(_M_X64)
#include <nmmintrin.h>
#define LSM_CRC32C_X86 1
#endif

namespace lsm::crc32c {
namespace {

constexpr std::uint32_t kPolynomial = 0x82F63B78U;

constexpr std::array<std::uint32_t, 256> MakeTable() {
  std::array<std::uint32_t, 256> table{};
  for (std::uint32_t i = 0; i < 256; ++i) {
    std::uint32_t crc = i;
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc >> 1) ^ ((crc & 1) != 0 ? kPolynomial : 0);
    }
    table[i] = crc;
  }
  return table;
}

constexpr std::array<std::uint32_t, 256> kTable = MakeTable();

#ifdef LSM_CRC32C_X86

// The SSE4.2 crc32 instruction computes exactly this CRC. Compiled for SSE4.2
// here only, and called only after checking the CPU, so that the library still
// runs on CPUs without it.
__attribute__((target("sse4.2"))) std::uint32_t ExtendSSE42(
    std::uint32_t init_crc, const char* data, std::size_t n) noexcept {
  std::uint64_t crc = ~init_crc;
  for (; n >= 8; data += 8, n -= 8) {
    std::uint64_t word = 0;
    std::memcpy(&word, data, 8);  // Unaligned and alias-safe.
    crc = _mm_crc32_u64(crc, word);
  }
  auto crc32 = static_cast<std::uint32_t>(crc);
  for (; n > 0; ++data, --n) {
    crc32 = _mm_crc32_u8(crc32, static_cast<unsigned char>(*data));
  }
  return ~crc32;
}

bool DetectSSE42() noexcept {
  __builtin_cpu_init();  // Needed if called before static initialization.
  return __builtin_cpu_supports("sse4.2") != 0;
}

#endif

}  // namespace

std::uint32_t ExtendSoftware(std::uint32_t init_crc, const char* data,
                             std::size_t n) noexcept {
  std::uint32_t crc = ~init_crc;
  for (std::size_t i = 0; i < n; ++i) {
    crc = kTable[(crc ^ static_cast<unsigned char>(data[i])) & 0xFF] ^
          (crc >> 8);
  }
  return ~crc;
}

bool HasHardwareCRC32C() noexcept {
#ifdef LSM_CRC32C_X86
  static const bool has_sse42 = DetectSSE42();
  return has_sse42;
#else
  return false;
#endif
}

std::uint32_t Extend(std::uint32_t init_crc, const char* data,
                     std::size_t n) noexcept {
#ifdef LSM_CRC32C_X86
  if (HasHardwareCRC32C()) {
    return ExtendSSE42(init_crc, data, n);
  }
#endif
  return ExtendSoftware(init_crc, data, n);
}

}  // namespace lsm::crc32c
