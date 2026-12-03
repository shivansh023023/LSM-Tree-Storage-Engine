#include "lsm/bloom_filter.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <iostream>
#include <limits>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace lsm {
namespace {

using std::string_literals::operator""s;
using std::string_view_literals::operator""sv;

std::string Build(const std::vector<std::string>& keys,
                  std::size_t bits_per_key = kDefaultBloomBitsPerKey) {
  BloomFilterBuilder builder(bits_per_key);
  for (const std::string& key : keys) {
    builder.AddKey(key);
  }
  return builder.Finish();
}

std::vector<std::string> NumberedKeys(const std::string& prefix,
                                      std::size_t n) {
  std::vector<std::string> keys;
  for (std::size_t i = 0; i < n; ++i) {
    keys.push_back(prefix + std::to_string(i));
  }
  return keys;
}

std::size_t CountMatches(const std::string& filter,
                         const std::vector<std::string>& keys) {
  return static_cast<std::size_t>(
      std::count_if(keys.begin(), keys.end(), [&](const std::string& key) {
        return BloomFilterMayContain(filter, key);
      }));
}

int Probes(const std::string& filter) {
  return static_cast<unsigned char>(filter.back());
}

// Golden values come from an independent implementation of the spec.
TEST(Hash64Test, GoldenValues) {
  EXPECT_EQ(Hash64(""), 0xEFD01F60BA992926ULL);
  EXPECT_EQ(Hash64("a"), 0x82A2A958A9BECE5BULL);
  EXPECT_EQ(Hash64("foobar"), 0x2C22194922D1672BULL);
  EXPECT_EQ(Hash64("a\0b"sv), 0xAB78F5ECA36D0E2BULL);
  EXPECT_EQ(Hash64("\xFF\x80"), 0x0C1FBDA391C27E28ULL);
}

TEST(BloomFilterTest, GoldenBytes) {
  EXPECT_EQ(Build({"hello", "world"}),
            "\xF0\x07\x20\x84\x10\x42\x08\x00\x07"s);
  // 9 keys: 90 bits, rounded up to 96.
  EXPECT_EQ(Build(NumberedKeys("key", 9)),
            "\xF5\x4B\xFA\x31\x4D\xA6\x2C\x61\xFC\x8B\xB8\x85\x07"s);
}

TEST(BloomFilterTest, NoFalseNegatives) {
  std::vector<std::string> keys = NumberedKeys("key", 5000);
  std::mt19937_64 rng(99);
  while (keys.size() < 10000) {
    std::string key(rng() % 40, '\0');
    for (char& c : key) {
      c = static_cast<char>(rng() % 4 == 0 ? 0 : rng() & 0xFF);
    }
    keys.push_back(key);
  }
  EXPECT_EQ(CountMatches(Build(keys), keys), keys.size());
}

TEST(BloomFilterTest, NoFalseNegativesAtAnySize) {
  for (std::size_t n = 1; n < 300; ++n) {
    const std::vector<std::string> keys = NumberedKeys("k", n);
    EXPECT_EQ(CountMatches(Build(keys), keys), n);
  }
}

TEST(BloomFilterTest, FalsePositiveRate) {
  const std::string filter = Build(NumberedKeys("present", 10000));
  EXPECT_EQ(filter.size(), 12501U);
  constexpr std::size_t kQueries = 10000;
  const std::size_t hits =
      CountMatches(filter, NumberedKeys("absent", kQueries));
  const double percent =
      100.0 * static_cast<double>(hits) / static_cast<double>(kQueries);
  std::cout << "false positives: " << hits << "/" << kQueries << " = "
            << percent << "%\n";
  EXPECT_GT(percent, 0.0);
  EXPECT_LT(percent, 2.0);
}

// Tighter bounds over many more queries and several key shapes.
TEST(BloomFilterTest, FalsePositiveRateAcrossKeyShapes) {
  const auto pad = [](std::size_t i) {
    const std::string digits = std::to_string(i);
    return "user" + std::string(12 - digits.size(), '0') + digits;
  };
  std::vector<std::string> present;
  std::vector<std::string> absent;
  for (std::size_t i = 0; i < 10000; ++i) {
    present.push_back(pad(i * 2));  // Interleaved with the absent keys.
  }
  for (std::size_t i = 0; i < 200000; ++i) {
    absent.push_back(pad(i * 2 + 1));
  }
  const double percent =
      100.0 *
      static_cast<double>(CountMatches(Build(present), absent)) /
      static_cast<double>(absent.size());
  std::cout << "false positives (sequential keys): " << percent << "%\n";
  EXPECT_GT(percent, 0.5);
  EXPECT_LT(percent, 1.2);
}

TEST(BloomFilterTest, MoreBitsGiveFewerFalsePositives) {
  const std::vector<std::string> present = NumberedKeys("present", 5000);
  const std::vector<std::string> absent = NumberedKeys("absent", 50000);
  std::size_t last = absent.size();
  for (const std::size_t bits : {2U, 5U, 10U, 15U}) {
    const std::size_t hits = CountMatches(Build(present, bits), absent);
    EXPECT_LT(hits, last) << bits;
    last = hits;
  }
}

TEST(BloomFilterTest, EmptyKeySetMatchesNothing) {
  const std::string filter = Build({});
  EXPECT_EQ(filter, std::string(8, '\0') + "\x07");
  EXPECT_TRUE(IsValidBloomFilter(filter));
  EXPECT_EQ(CountMatches(filter, NumberedKeys("k", 1000)), 0U);
  EXPECT_FALSE(BloomFilterMayContain(filter, ""));
}

TEST(BloomFilterTest, SingleKey) {
  const std::string filter = Build({"only"});
  EXPECT_EQ(filter.size(), 9U);
  EXPECT_TRUE(BloomFilterMayContain(filter, "only"));
  EXPECT_LT(CountMatches(filter, NumberedKeys("k", 1000)), 10U);
  EXPECT_TRUE(BloomFilterMayContain(Build({""}), ""));
}

TEST(BloomFilterTest, DuplicatesAndOrderDoNotMatter) {
  const std::vector<std::string> keys = NumberedKeys("k", 100);
  std::vector<std::string> repeated(keys.rbegin(), keys.rend());
  repeated.insert(repeated.end(), keys.begin(), keys.end());
  EXPECT_EQ(Build(repeated), Build(keys));
}

TEST(BloomFilterTest, MatchAll) {
  const std::string filter = MatchAllBloomFilter();
  EXPECT_TRUE(IsValidBloomFilter(filter));
  EXPECT_EQ(CountMatches(filter, NumberedKeys("k", 1000)), 1000U);
}

TEST(BloomFilterTest, Deterministic) {
  const std::vector<std::string> keys = NumberedKeys("k", 10000);
  EXPECT_EQ(Build(keys), Build(keys));
}

TEST(BloomFilterTest, FinishResetsBuilder) {
  BloomFilterBuilder builder;
  builder.AddKey("first");
  EXPECT_EQ(builder.Finish(), Build({"first"}));
  builder.AddKey("second");
  EXPECT_EQ(builder.Finish(), Build({"second"}));
  EXPECT_EQ(builder.Finish(), Build({}));
}

TEST(BloomFilterTest, SizeAndProbesFollowBitsPerKey) {
  const std::vector<std::string> keys = NumberedKeys("k", 1000);
  struct Case {
    std::size_t bits_per_key;
    std::size_t bytes;
    int probes;
  };
  for (const Case& c : {Case{0, 125, 1},  // Clamped to 1.
                        Case{1, 125, 1}, Case{3, 375, 2}, Case{10, 1250, 7},
                        Case{20, 2500, 14}, Case{43, 5375, 30},
                        Case{64, 8000, 30}, Case{65, 8000, 30},
                        Case{std::numeric_limits<std::size_t>::max(), 8000,
                             30}}) {
    SCOPED_TRACE(c.bits_per_key);
    const std::string filter = Build(keys, c.bits_per_key);
    EXPECT_EQ(filter.size(), c.bytes + 1);
    EXPECT_EQ(Probes(filter), c.probes);
    EXPECT_TRUE(IsValidBloomFilter(filter));
    EXPECT_EQ(CountMatches(filter, keys), keys.size());
  }
}

// Exactly sized heap copies let ASan catch over-reads.
TEST(BloomFilterTest, MalformedFiltersAreRejectedAndNeverSkip) {
  const std::string good = Build(NumberedKeys("k", 4));
  ASSERT_EQ(good.size(), 9U);
  const auto expect_malformed = [](std::string_view bytes) {
    const std::vector<char> heap(bytes.begin(), bytes.end());
    const std::string_view filter(heap.data(), heap.size());
    EXPECT_FALSE(IsValidBloomFilter(filter));
    EXPECT_TRUE(BloomFilterMayContain(filter, "anything"));
    EXPECT_TRUE(BloomFilterMayContain(filter, ""));
  };
  for (std::size_t n = 0; n < good.size(); ++n) {
    expect_malformed(good.substr(0, n));
  }
  for (int probes = 0; probes < 256; ++probes) {
    std::string filter = good;
    filter.back() = static_cast<char>(probes);
    if (probes >= 1 && probes <= 30) {
      EXPECT_TRUE(IsValidBloomFilter(filter));
    } else {
      expect_malformed(filter);
    }
  }
}

TEST(BloomFilterTest, ArbitraryBytesAreSafe) {
  std::mt19937_64 rng(7);
  for (int i = 0; i < 2000; ++i) {
    std::vector<char> heap(rng() % 64);
    for (char& c : heap) {
      c = static_cast<char>(rng() & 0xFF);
    }
    const std::string_view filter(heap.data(), heap.size());
    const bool may_contain = BloomFilterMayContain(filter, "key");
    EXPECT_TRUE(may_contain || IsValidBloomFilter(filter));
  }
}

}  // namespace
}  // namespace lsm
