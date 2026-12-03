#include "lsm/sstable_format.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/coding.h"
#include "lsm/crc32c.h"
#include "lsm/internal_key.h"

namespace lsm {
namespace {

using std::string_literals::operator""s;

std::string Key(std::string_view user_key, SequenceNumber seq) {
  return std::string(InternalKey(user_key, seq, kTypeValue).Encode());
}

std::string FlipBit(std::string s, std::size_t bit) {
  s[bit / 8] = static_cast<char>(s[bit / 8] ^ (1 << (bit % 8)));
  return s;
}

TEST(BlockHandleTest, RoundTripAndTruncation) {
  for (const std::uint64_t v :
       {std::uint64_t{0}, std::uint64_t{300},
        std::numeric_limits<std::uint64_t>::max()}) {
    const BlockHandle handle{v, v / 2};
    std::string buf;
    PutBlockHandle(&buf, handle);
    std::string_view input = buf;
    BlockHandle decoded;
    ASSERT_TRUE(GetBlockHandle(&input, &decoded));
    EXPECT_EQ(decoded, handle);
    EXPECT_TRUE(input.empty());
    for (std::size_t n = 0; n < buf.size(); ++n) {
      input = std::string_view(buf).substr(0, n);
      EXPECT_FALSE(GetBlockHandle(&input, &decoded));
      EXPECT_EQ(input.size(), n);
    }
  }
}

TEST(FooterTest, LayoutAndRoundTrip) {
  const Footer footer{{0x0102, 0x03}, {0x0405, 0x06}};
  const std::string buf = footer.Encode();
  ASSERT_EQ(buf.size(), kFooterSize);
  EXPECT_EQ(buf.substr(0, 36),
            "\x02\x01\0\0\0\0\0\0" "\x03\0\0\0\0\0\0\0"
            "\x05\x04\0\0\0\0\0\0" "\x06\0\0\0\0\0\0\0"
            "\x01\0\0\0"s);
  EXPECT_EQ(DecodeFixed32(buf.data() + 36),
            crc32c::Mask(crc32c::Value(buf.data(), 36)));
  EXPECT_EQ(buf.substr(40), "1EERTMSL");

  Footer decoded;
  ASSERT_TRUE(Footer::Decode(buf, &decoded).ok());
  EXPECT_EQ(decoded.filter, footer.filter);
  EXPECT_EQ(decoded.index, footer.index);
}

TEST(FooterTest, RejectsWrongSizeAndEveryBitFlip) {
  const std::string buf = Footer{{1, 2}, {3, 4}}.Encode();
  Footer decoded;
  for (std::size_t n = 0; n < kFooterSize; ++n) {
    EXPECT_TRUE(Footer::Decode(buf.substr(0, n), &decoded).IsCorruption());
  }
  EXPECT_TRUE(Footer::Decode(buf + "x", &decoded).IsCorruption());
  for (std::size_t bit = 0; bit < kFooterSize * 8; ++bit) {
    EXPECT_TRUE(Footer::Decode(FlipBit(buf, bit), &decoded).IsCorruption())
        << bit;
  }
}

TEST(FooterTest, RejectsUnknownVersionWithValidCrc) {
  std::string buf = Footer{{1, 2}, {3, 4}}.Encode().substr(0, 32);
  PutFixed32(&buf, kSSTableFormatVersion + 1);
  PutFixed32(&buf, crc32c::Mask(crc32c::Value(buf.data(), buf.size())));
  PutFixed64(&buf, kSSTableMagic);
  Footer decoded;
  const Status s = Footer::Decode(buf, &decoded);
  EXPECT_TRUE(s.IsCorruption());
  EXPECT_NE(s.message().find("version"), std::string::npos);
}

TEST(BlockTrailerTest, RoundTripAndEveryBitFlip) {
  for (const std::string& contents : {""s, "block\0contents"s}) {
    std::string block = contents;
    AppendBlockTrailer(&block, block);
    EXPECT_EQ(block.size(), contents.size() + kBlockTrailerSize);
    std::string_view verified;
    ASSERT_TRUE(VerifyBlock(block, &verified).ok());
    EXPECT_EQ(verified, contents);
    for (std::size_t bit = 0; bit < block.size() * 8; ++bit) {
      EXPECT_TRUE(VerifyBlock(FlipBit(block, bit), &verified).IsCorruption());
    }
    for (std::size_t n = 0; n < block.size(); ++n) {
      EXPECT_TRUE(VerifyBlock(block.substr(0, n), &verified).IsCorruption());
    }
  }
}

TEST(DataEntryTest, LayoutRoundTripAndTruncation) {
  const std::string key = Key("k\0"s, 5);
  std::string buf;
  PutDataEntry(&buf, key, "v\0w"s);
  EXPECT_EQ(buf, "\x0A\x03" + key + "v\0w"s);
  std::string_view input = buf;
  DataEntry entry;
  ASSERT_TRUE(GetDataEntry(&input, &entry));
  EXPECT_EQ(entry.internal_key, key);
  EXPECT_EQ(entry.value, "v\0w"s);
  EXPECT_TRUE(input.empty());
  for (std::size_t n = 0; n < buf.size(); ++n) {
    // Exactly sized, so ASan catches over-reads.
    const std::vector<char> heap(buf.begin(),
                                 buf.begin() + static_cast<std::ptrdiff_t>(n));
    input = std::string_view(heap.data(), heap.size());
    EXPECT_FALSE(GetDataEntry(&input, &entry));
    EXPECT_EQ(input.size(), n);
  }
}

TEST(DataEntryTest, RejectsBadLengthsAndKeys) {
  const auto rejected = [](std::uint32_t klen, std::uint32_t vlen,
                           const std::string& rest) {
    std::string buf;
    PutVarint32(&buf, klen);
    PutVarint32(&buf, vlen);
    buf += rest;
    std::string_view input = buf;
    DataEntry entry;
    return !GetDataEntry(&input, &entry);
  };
  const std::string key = Key("k", 5);
  const auto klen = static_cast<std::uint32_t>(key.size());
  constexpr std::uint32_t kMax = std::numeric_limits<std::uint32_t>::max();
  EXPECT_FALSE(rejected(klen, 1, key + "v"));
  EXPECT_TRUE(rejected(klen, 2, key + "v"));
  EXPECT_TRUE(rejected(kMax, 1, key + "v"));
  EXPECT_TRUE(rejected(klen, kMax, key + "v"));
  EXPECT_TRUE(rejected(kMax, kMax, key + "v"));
  EXPECT_TRUE(rejected(7, 0, std::string(7, 'x')));  // No room for a tag.
  std::string bad_type = key;
  bad_type[1] = 2;
  EXPECT_TRUE(rejected(klen, 1, bad_type + "v"));
}

TEST(IndexEntryTest, RoundTripAndTruncation) {
  const std::string key = Key("key", 9);
  const BlockHandle handle{123456789, 4100};
  std::string buf;
  PutIndexEntry(&buf, key, handle);
  std::string_view input = buf;
  IndexEntry entry;
  ASSERT_TRUE(GetIndexEntry(&input, &entry));
  EXPECT_EQ(entry.last_key, key);
  EXPECT_EQ(entry.handle, handle);
  EXPECT_TRUE(input.empty());
  for (std::size_t n = 0; n < buf.size(); ++n) {
    input = std::string_view(buf).substr(0, n);
    EXPECT_FALSE(GetIndexEntry(&input, &entry));
    EXPECT_EQ(input.size(), n);
  }
  buf.clear();
  PutIndexEntry(&buf, "short", handle);
  input = buf;
  EXPECT_FALSE(GetIndexEntry(&input, &entry));
}

}  // namespace
}  // namespace lsm
