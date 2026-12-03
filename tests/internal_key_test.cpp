#include "lsm/internal_key.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace lsm {
namespace {

using std::string_view_literals::operator""sv;

std::string Key(std::string_view user_key, SequenceNumber seq,
                ValueType type = kTypeValue) {
  return std::string(InternalKey(user_key, seq, type).Encode());
}

// Checks a < b in every direction.
void ExpectBefore(const std::string& a, const std::string& b) {
  const InternalKeyComparator cmp;
  EXPECT_LT(cmp.Compare(a, b), 0);
  EXPECT_GT(cmp.Compare(b, a), 0);
  EXPECT_TRUE(cmp(a, b));
  EXPECT_FALSE(cmp(b, a));
}

TEST(InternalKeyTest, RoundTrip) {
  for (const std::string_view user_key :
       {""sv, "a"sv, "hello"sv, "a\0b\xFF"sv}) {
    for (const SequenceNumber seq :
         {SequenceNumber{0}, SequenceNumber{1}, SequenceNumber{255},
          SequenceNumber{256}, SequenceNumber{1} << 32, kMaxSequenceNumber}) {
      for (const ValueType type : {kTypeDeletion, kTypeValue}) {
        const std::string encoded = Key(user_key, seq, type);
        EXPECT_EQ(encoded.size(), user_key.size() + kTagSize);
        ParsedInternalKey parsed;
        ASSERT_TRUE(ParseInternalKey(encoded, &parsed));
        EXPECT_EQ(parsed.user_key, user_key);
        EXPECT_EQ(parsed.sequence, seq);
        EXPECT_EQ(parsed.type, type);
        EXPECT_EQ(ExtractUserKey(encoded), user_key);
        EXPECT_EQ(ExtractTag(encoded), PackTag(seq, type));
      }
    }
  }
}

TEST(InternalKeyTest, EncodedBytes) {
  EXPECT_EQ(Key("ab", 0x0203, kTypeValue),
            "ab\x01\x03\x02\x00\x00\x00\x00\x00"sv);
  EXPECT_EQ(Key("", kMaxSequenceNumber, kTypeDeletion),
            "\x00\xFF\xFF\xFF\xFF\xFF\xFF\xFF"sv);
}

TEST(InternalKeyTest, ParseRejectsMalformed) {
  ParsedInternalKey parsed;
  parsed.sequence = 42;
  for (std::size_t n = 0; n < kTagSize; ++n) {
    EXPECT_FALSE(ParseInternalKey(std::string(n, '\0'), &parsed));
  }
  for (int type = 2; type < 256; ++type) {
    std::string encoded = Key("k", 7);
    encoded[1] = static_cast<char>(type);
    EXPECT_FALSE(ParseInternalKey(encoded, &parsed)) << type;
  }
  EXPECT_EQ(parsed.sequence, 42U);
}

TEST(InternalKeyTest, OrdersUserKeysAscending) {
  ExpectBefore(Key("a", 1), Key("b", 1));
  ExpectBefore(Key("a", 1), Key("b", 100));
  ExpectBefore(Key("a", 100), Key("b", 1));
  ExpectBefore(Key("", 1), Key("a", 1));
}

TEST(InternalKeyTest, OrdersPrefixFirstWhateverTheTag) {
  // The tag bytes must not be compared against longer user keys.
  ExpectBefore(Key("a", kMaxSequenceNumber), Key("aa", 1));
  ExpectBefore(Key("a", 1), Key("a\0"sv, kMaxSequenceNumber));
}

TEST(InternalKeyTest, OrdersUserKeysAsUnsignedBytes) {
  ExpectBefore(Key("\x7F", 1), Key("\x80", 1));
  ExpectBefore(Key("a", 1), Key("\xFF", 1));
}

TEST(InternalKeyTest, OrdersNewestFirst) {
  ExpectBefore(Key("k", 2), Key("k", 1));
  ExpectBefore(Key("k", kMaxSequenceNumber), Key("k", 0));
  // memcmp on the little-endian tag would order these the other way.
  ExpectBefore(Key("k", 256), Key("k", 255));
  ExpectBefore(Key("k", 257), Key("k", 2));
}

TEST(InternalKeyTest, OrdersValueBeforeDeletionAtSameSequence) {
  ExpectBefore(Key("k", 5, kTypeValue), Key("k", 5, kTypeDeletion));
  // The sequence number takes precedence over the type.
  ExpectBefore(Key("k", 6, kTypeDeletion), Key("k", 5, kTypeValue));
}

TEST(InternalKeyTest, EqualKeysCompareEqual) {
  const InternalKeyComparator cmp;
  EXPECT_EQ(cmp.Compare(Key("k", 5), Key("k", 5)), 0);
  EXPECT_FALSE(cmp(Key("k", 5), Key("k", 5)));
}

TEST(InternalKeyTest, SortsMixedKeys) {
  const std::vector<std::string> expected = {
      Key("a", 9), Key("a", 3, kTypeDeletion), Key("a", 1),
      Key("ab", 2), Key("b", 7, kTypeValue), Key("b", 7, kTypeDeletion)};
  std::vector<std::string> keys(expected.rbegin(), expected.rend());
  std::sort(keys.begin(), keys.end(), InternalKeyComparator());
  EXPECT_EQ(keys, expected);
}

TEST(InternalKeyTest, LookupKeySeeksToNewestVisible) {
  const InternalKeyComparator cmp;
  const LookupKey lookup("k", 5);
  EXPECT_EQ(lookup.user_key(), "k");
  EXPECT_LT(cmp.Compare(Key("k", 6), lookup.internal_key()), 0);
  EXPECT_LT(cmp.Compare(Key("k", 6, kTypeDeletion), lookup.internal_key()), 0);
  EXPECT_GE(cmp.Compare(Key("k", 5), lookup.internal_key()), 0);
  EXPECT_GE(cmp.Compare(Key("k", 5, kTypeDeletion), lookup.internal_key()), 0);
  EXPECT_GE(cmp.Compare(Key("k", 4), lookup.internal_key()), 0);
}

}  // namespace
}  // namespace lsm
