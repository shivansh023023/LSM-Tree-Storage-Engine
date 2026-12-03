#include "lsm/crc32c.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace lsm::crc32c {
namespace {

std::uint32_t Crc(std::string_view s) { return Value(s.data(), s.size()); }

std::string Pattern(std::size_t n) {
  std::string s;
  for (std::size_t i = 0; i < n; ++i) {
    s.push_back(static_cast<char>((i * 131 + 7) & 0xFF));
  }
  return s;
}

TEST(Crc32cTest, CheckValue) { EXPECT_EQ(Crc("123456789"), 0xE3069283U); }

TEST(Crc32cTest, EmptyInput) {
  EXPECT_EQ(Value(nullptr, 0), 0U);
  EXPECT_EQ(Extend(0x12345678U, nullptr, 0), 0x12345678U);
}

// RFC 3720, appendix B.4.
TEST(Crc32cTest, Rfc3720Vectors) {
  EXPECT_EQ(Crc(std::string(32, '\x00')), 0x8A9136AAU);
  EXPECT_EQ(Crc(std::string(32, '\xFF')), 0x62A8AB43U);

  std::string ascending;
  std::string descending;
  for (int i = 0; i < 32; ++i) {
    ascending.push_back(static_cast<char>(i));
    descending.push_back(static_cast<char>(31 - i));
  }
  EXPECT_EQ(Crc(ascending), 0x46DD794EU);
  EXPECT_EQ(Crc(descending), 0x113FDB5CU);

  // An iSCSI SCSI Read (10) command PDU.
  constexpr unsigned char kRead10[48] = {
      0x01, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00,
      0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00, 0x18, 0x28, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  EXPECT_EQ(Value(reinterpret_cast<const char*>(kRead10), sizeof(kRead10)),
            0xD9963A56U);
}

TEST(Crc32cTest, ExtendMatchesValueAtEverySplit) {
  const std::string data = Pattern(100);
  const std::uint32_t whole = Crc(data);
  for (std::size_t split = 0; split <= data.size(); ++split) {
    const std::uint32_t head = Value(data.data(), split);
    EXPECT_EQ(Extend(head, data.data() + split, data.size() - split), whole)
        << "split=" << split;
  }
}

TEST(Crc32cTest, ExtendByteByByte) {
  const std::string data = Pattern(300);
  std::uint32_t crc = 0;
  for (const char& c : data) {
    crc = Extend(crc, &c, 1);
  }
  EXPECT_EQ(crc, Crc(data));
}

TEST(Crc32cTest, MaskRoundTrip) {
  for (const std::uint32_t crc :
       {0U, 1U, 0x7FFFU, 0x8000U, 0x80000000U, 0xFFFFFFFFU, kMaskDelta,
        Crc("foo")}) {
    EXPECT_EQ(Unmask(Mask(crc)), crc);
    EXPECT_EQ(Mask(Unmask(crc)), crc);
  }
}

TEST(Crc32cTest, MaskKnownValuesAndChangesCrc) {
  EXPECT_EQ(Mask(0), 0xA282EAD8U);
  EXPECT_EQ(Mask(0x8000U), 0xA282EAD9U);  // Rotated right by 15.
  const std::uint32_t crc = Crc("foo");
  EXPECT_NE(Mask(crc), crc);
  EXPECT_NE(Mask(Mask(crc)), crc);
  EXPECT_EQ(Unmask(Unmask(Mask(Mask(crc)))), crc);
}

TEST(Crc32cTest, DetectsEverySingleBitFlip) {
  const std::string original = Pattern(128);
  const std::uint32_t expected = Crc(original);
  for (std::size_t bit = 0; bit < original.size() * 8; ++bit) {
    std::string flipped = original;
    flipped[bit / 8] = static_cast<char>(
        static_cast<unsigned char>(flipped[bit / 8]) ^ (1U << (bit % 8)));
    EXPECT_NE(Crc(flipped), expected) << "bit=" << bit;
  }
}

}  // namespace
}  // namespace lsm::crc32c
