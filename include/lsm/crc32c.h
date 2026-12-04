#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>

// CRC32C (Castagnoli, reflected polynomial 0x82F63B78).

namespace lsm::crc32c {

// CRC of A + B, where `init_crc` is the (unmasked) CRC of A and `data` is B.
// The CRC of empty input is 0, so Extend(0, data, n) == Value(data, n). Uses CPU
// instructions where available, otherwise ExtendSoftware().
[[nodiscard]] std::uint32_t Extend(std::uint32_t init_crc, const char* data,
                                   std::size_t n) noexcept;

// The portable, table-driven implementation, with results identical to
// Extend(). Exposed so that the two can be compared.
[[nodiscard]] std::uint32_t ExtendSoftware(std::uint32_t init_crc,
                                           const char* data,
                                           std::size_t n) noexcept;

// Whether Extend() uses CPU instructions on this machine.
[[nodiscard]] bool HasHardwareCRC32C() noexcept;

[[nodiscard]] inline std::uint32_t Value(const char* data,
                                         std::size_t n) noexcept {
  return Extend(0, data, n);
}

inline constexpr std::uint32_t kMaskDelta = 0xA282EAD8U;

// Checksums are masked before being stored, because a CRC computed over data
// that itself contains CRCs is weak.
[[nodiscard]] constexpr std::uint32_t Mask(std::uint32_t crc) noexcept {
  return std::rotr(crc, 15) + kMaskDelta;
}

[[nodiscard]] constexpr std::uint32_t Unmask(
    std::uint32_t masked_crc) noexcept {
  return std::rotl(masked_crc - kMaskDelta, 15);
}

}  // namespace lsm::crc32c
