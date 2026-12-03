#include "lsm/coding.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace lsm {
namespace {

using std::string_view_literals::operator""sv;

constexpr std::uint32_t kMax32 = std::numeric_limits<std::uint32_t>::max();
constexpr std::uint64_t kMax64 = std::numeric_limits<std::uint64_t>::max();

std::vector<std::uint32_t> Values32() {
  std::vector<std::uint32_t> values = {0, 1, 127, 128, 16383, 16384, kMax32};
  for (unsigned shift = 0; shift < 32; ++shift) {
    const std::uint32_t power = std::uint32_t{1} << shift;
    values.insert(values.end(), {power - 1, power, power + 1});
  }
  return values;
}

std::vector<std::uint64_t> Values64() {
  std::vector<std::uint64_t> values = {0,     1,      127,   128,
                                       16383, 16384, kMax32, kMax64};
  for (unsigned shift = 0; shift < 64; ++shift) {
    const std::uint64_t power = std::uint64_t{1} << shift;
    values.insert(values.end(), {power - 1, power, power + 1});
  }
  return values;
}

// Each Expect*Rejected copies the bytes to an exactly sized heap buffer, so
// ASan reports any read past the end.
void ExpectVarint32Rejected(std::string_view bytes) {
  const std::vector<char> heap(bytes.begin(), bytes.end());
  std::string_view input(heap.data(), heap.size());
  std::uint32_t value = 42;
  EXPECT_FALSE(GetVarint32(&input, &value));
  EXPECT_EQ(value, 42U);
  EXPECT_EQ(input.data(), heap.data());
  EXPECT_EQ(input.size(), heap.size());
}

void ExpectVarint64Rejected(std::string_view bytes) {
  const std::vector<char> heap(bytes.begin(), bytes.end());
  std::string_view input(heap.data(), heap.size());
  std::uint64_t value = 42;
  EXPECT_FALSE(GetVarint64(&input, &value));
  EXPECT_EQ(value, 42U);
  EXPECT_EQ(input.data(), heap.data());
  EXPECT_EQ(input.size(), heap.size());
}

void ExpectSliceRejected(std::string_view bytes) {
  const std::vector<char> heap(bytes.begin(), bytes.end());
  std::string_view input(heap.data(), heap.size());
  std::string_view result = "untouched";
  EXPECT_FALSE(GetLengthPrefixedSlice(&input, &result));
  EXPECT_EQ(result, "untouched");
  EXPECT_EQ(input.data(), heap.data());
  EXPECT_EQ(input.size(), heap.size());
}

TEST(CodingTest, Fixed32RoundTrip) {
  for (const std::uint32_t v : Values32()) {
    std::string buf;
    PutFixed32(&buf, v);
    ASSERT_EQ(buf.size(), 4U);
    EXPECT_EQ(DecodeFixed32(buf.data()), v);
  }
}

TEST(CodingTest, Fixed64RoundTrip) {
  for (const std::uint64_t v : Values64()) {
    std::string buf;
    PutFixed64(&buf, v);
    ASSERT_EQ(buf.size(), 8U);
    EXPECT_EQ(DecodeFixed64(buf.data()), v);
  }
}

TEST(CodingTest, FixedIsLittleEndian) {
  std::string buf;
  PutFixed32(&buf, 0x84838281U);
  EXPECT_EQ(buf, "\x81\x82\x83\x84"sv);

  buf.clear();
  PutFixed64(&buf, 0x8887868584838281ULL);
  EXPECT_EQ(buf, "\x81\x82\x83\x84\x85\x86\x87\x88"sv);
}

TEST(CodingTest, FixedDecodesUnaligned) {
  std::string buf = "x";
  PutFixed64(&buf, 0x0123456789ABCDEFULL);
  PutFixed32(&buf, 0xDEADBEEFU);
  EXPECT_EQ(DecodeFixed64(buf.data() + 1), 0x0123456789ABCDEFULL);
  EXPECT_EQ(DecodeFixed32(buf.data() + 9), 0xDEADBEEFU);
}

TEST(CodingTest, Varint32RoundTripInSequence) {
  std::string buf;
  for (const std::uint32_t v : Values32()) {
    PutVarint32(&buf, v);
  }
  std::string_view input = buf;
  for (const std::uint32_t v : Values32()) {
    std::uint32_t decoded = 0;
    ASSERT_TRUE(GetVarint32(&input, &decoded));
    EXPECT_EQ(decoded, v);
  }
  EXPECT_TRUE(input.empty());
}

TEST(CodingTest, Varint64RoundTripInSequence) {
  std::string buf;
  for (const std::uint64_t v : Values64()) {
    PutVarint64(&buf, v);
  }
  std::string_view input = buf;
  for (const std::uint64_t v : Values64()) {
    std::uint64_t decoded = 0;
    ASSERT_TRUE(GetVarint64(&input, &decoded));
    EXPECT_EQ(decoded, v);
  }
  EXPECT_TRUE(input.empty());
}

TEST(CodingTest, VarintEncodedBytes) {
  const auto encode = [](std::uint64_t v) {
    std::string buf;
    PutVarint64(&buf, v);
    return buf;
  };
  EXPECT_EQ(encode(0), "\x00"sv);
  EXPECT_EQ(encode(127), "\x7F"sv);
  EXPECT_EQ(encode(128), "\x80\x01"sv);
  EXPECT_EQ(encode(300), "\xAC\x02"sv);
  EXPECT_EQ(encode(16383), "\xFF\x7F"sv);
  EXPECT_EQ(encode(16384), "\x80\x80\x01"sv);
  EXPECT_EQ(encode(kMax32).size(), static_cast<std::size_t>(kMaxVarint32Bytes));
  EXPECT_EQ(encode(kMax64).size(), static_cast<std::size_t>(kMaxVarint64Bytes));
}

TEST(CodingTest, Varint32And64EncodeIdentically) {
  for (const std::uint32_t v : Values32()) {
    std::string a;
    std::string b;
    PutVarint32(&a, v);
    PutVarint64(&b, v);
    EXPECT_EQ(a, b);
  }
}

TEST(CodingTest, VarintRejectsEveryTruncation) {
  ExpectVarint32Rejected(std::string_view());
  ExpectVarint64Rejected(std::string_view());
  for (const std::uint32_t v : Values32()) {
    std::string buf;
    PutVarint32(&buf, v);
    for (std::size_t n = 0; n < buf.size(); ++n) {
      ExpectVarint32Rejected(std::string_view(buf).substr(0, n));
    }
  }
  for (const std::uint64_t v : Values64()) {
    std::string buf;
    PutVarint64(&buf, v);
    for (std::size_t n = 0; n < buf.size(); ++n) {
      ExpectVarint64Rejected(std::string_view(buf).substr(0, n));
    }
  }
}

TEST(CodingTest, Varint32RejectsOverflow) {
  // 2^32, the first value that does not fit.
  std::string buf;
  PutVarint64(&buf, std::uint64_t{1} << 32);
  ExpectVarint32Rejected(buf);
  ExpectVarint32Rejected("\xFF\xFF\xFF\xFF\x1F"sv);
  // Too many bytes.
  ExpectVarint32Rejected("\x80\x80\x80\x80\x80\x00"sv);
  ExpectVarint32Rejected(std::string(64, '\xFF'));
}

TEST(CodingTest, Varint64RejectsOverflow) {
  // 2^64, the first value that does not fit.
  ExpectVarint64Rejected(std::string(9, '\x80') + '\x02');
  ExpectVarint64Rejected(std::string(9, '\xFF') + '\x7F');
  // Too many bytes.
  ExpectVarint64Rejected(std::string(10, '\x80') + '\x00');
  ExpectVarint64Rejected(std::string(64, '\xFF'));
}

TEST(CodingTest, VarintAcceptsZeroPadding) {
  std::string_view input = "\x81\x00"sv;
  std::uint32_t value = 0;
  ASSERT_TRUE(GetVarint32(&input, &value));
  EXPECT_EQ(value, 1U);
  EXPECT_TRUE(input.empty());
}

TEST(CodingTest, LengthPrefixedSliceRoundTrip) {
  const std::vector<std::string> slices = {
      "",
      "a",
      std::string("bin\0ary\0\xFF", 9),
      std::string(1, '\0'),
      std::string(127, 'x'),
      std::string(128, 'y'),
      std::string(100000, 'z'),
  };
  std::string buf;
  for (const std::string& s : slices) {
    PutLengthPrefixedSlice(&buf, s);
  }
  std::string_view input = buf;
  for (const std::string& s : slices) {
    std::string_view decoded;
    ASSERT_TRUE(GetLengthPrefixedSlice(&input, &decoded));
    EXPECT_EQ(decoded, s);
  }
  EXPECT_TRUE(input.empty());
}

TEST(CodingTest, LengthPrefixedSliceLayout) {
  std::string buf;
  PutLengthPrefixedSlice(&buf, "a\0b"sv);
  EXPECT_EQ(buf, "\x03" "a\0b"sv);
}

TEST(CodingTest, LengthPrefixedSliceRejectsEveryTruncation) {
  std::string buf;
  PutLengthPrefixedSlice(&buf, std::string(200, 'x'));
  for (std::size_t n = 0; n < buf.size(); ++n) {
    ExpectSliceRejected(std::string_view(buf).substr(0, n));
  }
}

TEST(CodingTest, LengthPrefixedSliceRejectsBadLength) {
  ExpectSliceRejected("\xFF\xFF\xFF\xFF\x0F" "abc"sv);  // UINT32_MAX.
  ExpectSliceRejected("\xFF\xFF\xFF\xFF\x1F" "abc"sv);  // Overflow.
}

}  // namespace
}  // namespace lsm
