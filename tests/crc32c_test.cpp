#include "lsm/crc32c.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <random>
#include <string>
#include <string_view>
#include <vector>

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

// ---- Hardware against software ----

// Random bytes, so that every byte value and word pattern occurs.
std::vector<char> RandomBytes(std::size_t n, std::uint64_t seed) {
  std::mt19937_64 rng(seed);
  std::vector<char> bytes(n);
  for (char& c : bytes) {
    c = static_cast<char>(rng() & 0xFF);
  }
  return bytes;
}

TEST(Crc32cParityTest, HardwareIsUsedOnX86) {
#if defined(__x86_64__) || defined(_M_X64)
  EXPECT_TRUE(HasHardwareCRC32C());  // SSE4.2 dates from 2008.
#else
  EXPECT_FALSE(HasHardwareCRC32C());
#endif
}

TEST(Crc32cParityTest, SoftwareMatchesKnownValues) {
  EXPECT_EQ(ExtendSoftware(0, "123456789", 9), 0xE3069283U);
  const std::string zeros(32, '\0');
  EXPECT_EQ(ExtendSoftware(0, zeros.data(), zeros.size()), 0x8A9136AAU);
}

// Every length up to 256 covers every tail after the 8-byte words, and the
// larger ones cover block-sized inputs. Each length is tried at every offset
// from an 8-byte boundary, in an exactly sized copy, so that ASan and UBSan
// check every access.
TEST(Crc32cParityTest, EveryLengthAndAlignment) {
  std::vector<std::size_t> lengths;
  for (std::size_t n = 0; n <= 256; ++n) {
    lengths.push_back(n);
  }
  lengths.insert(lengths.end(), {4095, 4096, 4097, 65535, 65536});
  const std::vector<char> source = RandomBytes(65536 + 8, 1);
  for (const std::size_t n : lengths) {
    for (std::size_t offset = 0; offset < 8; ++offset) {
      // operator new aligns to 16, so data starts `offset` past a boundary.
      std::vector<char> buffer(offset + n);
      std::copy_n(source.begin() + static_cast<std::ptrdiff_t>(offset), n,
                  buffer.begin() + static_cast<std::ptrdiff_t>(offset));
      const char* const data = buffer.data() + offset;
      for (const std::uint32_t init : {0U, 0xFFFFFFFFU, 0x12345678U}) {
        ASSERT_EQ(Extend(init, data, n), ExtendSoftware(init, data, n))
            << "length " << n << ", offset " << offset << ", init " << init;
      }
    }
  }
}

TEST(Crc32cParityTest, RandomChunkedExtend) {
  std::mt19937_64 rng(2);
  for (int round = 0; round < 500; ++round) {
    const std::vector<char> data = RandomBytes(rng() % 5000, rng());
    const std::uint32_t whole = ExtendSoftware(0, data.data(), data.size());
    // Mixes the two implementations, since their states must be the same.
    std::uint32_t hardware = 0;
    std::uint32_t mixed = 0;
    std::size_t pos = 0;
    while (pos < data.size()) {
      const std::size_t chunk =
          std::min<std::size_t>(rng() % 70, data.size() - pos);
      hardware = Extend(hardware, data.data() + pos, chunk);
      mixed = rng() % 2 == 0 ? Extend(mixed, data.data() + pos, chunk)
                             : ExtendSoftware(mixed, data.data() + pos, chunk);
      pos += chunk;
    }
    ASSERT_EQ(hardware, whole) << "round " << round;
    ASSERT_EQ(mixed, whole) << "round " << round;
  }
}

TEST(Crc32cParityTest, DetectsEverySingleBitFlipLikeSoftware) {
  const std::vector<char> original = RandomBytes(4096, 3);
  const std::uint32_t expected = Extend(0, original.data(), original.size());
  std::vector<char> flipped = original;
  for (std::size_t bit = 0; bit < original.size() * 8; ++bit) {
    char& byte = flipped[bit / 8];
    byte = static_cast<char>(byte ^ (1 << (bit % 8)));
    const std::uint32_t crc = Extend(0, flipped.data(), flipped.size());
    ASSERT_NE(crc, expected) << bit;
    if (bit % 97 == 0) {
      ASSERT_EQ(crc, ExtendSoftware(0, flipped.data(), flipped.size()));
    }
    byte = static_cast<char>(byte ^ (1 << (bit % 8)));
  }
}

}  // namespace
}  // namespace lsm::crc32c
