#include "lsm/crc32c.h"

#include <array>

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

bool HasHardwareCRC32C() noexcept { return false; }

std::uint32_t Extend(std::uint32_t init_crc, const char* data,
                     std::size_t n) noexcept {
  return ExtendSoftware(init_crc, data, n);
}

}  // namespace lsm::crc32c
