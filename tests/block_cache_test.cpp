#include "lsm/block_cache.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace lsm {
namespace {

using Value = ShardedLRUCache::Value;
constexpr std::size_t kOverhead = ShardedLRUCache::kEntryOverhead;

Value Block(std::size_t size, char fill = 'x') {
  return std::make_shared<const std::string>(size, fill);
}

// One shard, so that eviction order is fully predictable.
ShardedLRUCache OneShard(std::size_t entries, std::size_t block_size) {
  return ShardedLRUCache(entries * (block_size + kOverhead), 1);
}

TEST(BlockCacheTest, InsertAndLookup) {
  ShardedLRUCache cache(1 << 20);
  EXPECT_EQ(cache.Lookup(1, 0), nullptr);
  const Value block = Block(100, 'a');
  cache.Insert(1, 0, block);
  EXPECT_EQ(cache.Lookup(1, 0), block);
  // Each field of the key matters.
  EXPECT_EQ(cache.Lookup(1, 4096), nullptr);
  EXPECT_EQ(cache.Lookup(2, 0), nullptr);
  EXPECT_EQ(cache.hits(), 1U);
  EXPECT_EQ(cache.misses(), 3U);
  EXPECT_EQ(cache.usage(), 100 + kOverhead);
  EXPECT_EQ(cache.entries(), 1U);
  cache.Insert(1, 0, nullptr);  // Ignored.
  EXPECT_EQ(cache.entries(), 1U);
}

TEST(BlockCacheTest, EvictsLeastRecentlyUsed) {
  ShardedLRUCache cache = OneShard(3, 100);
  for (std::uint64_t i = 1; i <= 3; ++i) {
    cache.Insert(i, 0, Block(100));
  }
  ASSERT_NE(cache.Lookup(1, 0), nullptr);  // Now 2 is the oldest.
  cache.Insert(4, 0, Block(100));
  EXPECT_EQ(cache.Lookup(2, 0), nullptr);
  for (const std::uint64_t i : {1, 3, 4}) {
    EXPECT_NE(cache.Lookup(i, 0), nullptr) << i;
  }
  // Lookup order is now 1, 3, 4, so 1 goes next.
  cache.Insert(5, 0, Block(100));
  EXPECT_EQ(cache.Lookup(1, 0), nullptr);
  EXPECT_EQ(cache.entries(), 3U);
}

TEST(BlockCacheTest, ReinsertReplacesAndRefreshes) {
  ShardedLRUCache cache = OneShard(2, 100);
  cache.Insert(1, 0, Block(100, 'a'));
  cache.Insert(2, 0, Block(100, 'b'));
  cache.Insert(1, 0, Block(50, 'c'));  // Replaces, and becomes newest.
  EXPECT_EQ(*cache.Lookup(1, 0), std::string(50, 'c'));
  EXPECT_EQ(cache.entries(), 2U);
  EXPECT_EQ(cache.usage(), 150 + 2 * kOverhead);
  cache.Insert(3, 0, Block(100));
  EXPECT_EQ(cache.Lookup(2, 0), nullptr);
  EXPECT_NE(cache.Lookup(1, 0), nullptr);
}

TEST(BlockCacheTest, EnforcesByteCapacity) {
  ShardedLRUCache cache(64 * (1000 + kOverhead), 4);
  EXPECT_EQ(cache.capacity(), 64 * (1000 + kOverhead));
  std::mt19937_64 rng(1);
  for (std::uint64_t i = 0; i < 2000; ++i) {
    cache.Insert(i, rng(), Block(500 + rng() % 1000));
    ASSERT_LE(cache.usage(), cache.capacity());
  }
  EXPECT_GT(cache.usage(), cache.capacity() * 3 / 4);  // Still used.
}

TEST(BlockCacheTest, RejectsOversizedEntries) {
  ShardedLRUCache cache(4 * (1000 + kOverhead), 4);  // 1000 bytes per shard.
  cache.Insert(1, 0, Block(1000));
  EXPECT_NE(cache.Lookup(1, 0), nullptr);
  cache.Insert(2, 0, Block(1001));
  EXPECT_EQ(cache.Lookup(2, 0), nullptr);
  EXPECT_EQ(cache.entries(), 1U);

  ShardedLRUCache disabled(0);
  disabled.Insert(1, 0, Block(1));
  EXPECT_EQ(disabled.Lookup(1, 0), nullptr);
  EXPECT_EQ(disabled.usage(), 0U);
}

TEST(BlockCacheTest, EvictedValueStaysValidForHolder) {
  ShardedLRUCache cache = OneShard(1, 100);
  cache.Insert(1, 0, Block(100, 'a'));
  const Value held = cache.Lookup(1, 0);
  cache.Insert(2, 0, Block(100, 'b'));
  EXPECT_EQ(cache.Lookup(1, 0), nullptr);
  EXPECT_EQ(*held, std::string(100, 'a'));
}

TEST(BlockCacheTest, ShardCountIsPowerOfTwo) {
  EXPECT_EQ(ShardedLRUCache(1600, 16).capacity(), 1600U);
  EXPECT_EQ(ShardedLRUCache(1600, 10).capacity(), 1600U);  // 16 shards.
  EXPECT_EQ(ShardedLRUCache(1500, 10).capacity(), 1488U);  // 93 each.
  EXPECT_EQ(ShardedLRUCache(1500, 0).capacity(), 1500U);   // One.
}

// Run under TSan. Values carry their key, so a mix-up shows.
TEST(BlockCacheTest, ConcurrentUse) {
  ShardedLRUCache cache(200 * (64 + kOverhead));
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 8; ++t) {
    threads.emplace_back([&, t] {
      std::mt19937_64 rng(static_cast<std::uint64_t>(t));
      for (int i = 0; i < 20000; ++i) {
        const std::uint64_t file = rng() % 20;
        const std::uint64_t offset = rng() % 50;
        const std::string expected =
            std::to_string(file) + ":" + std::to_string(offset);
        if (const Value v = cache.Lookup(file, offset)) {
          if (v->substr(0, expected.size()) != expected) {
            ++failures;
          }
        } else {
          std::string block = expected;
          block.resize(64, '.');
          cache.Insert(file, offset,
                       std::make_shared<const std::string>(block));
        }
      }
    });
  }
  for (std::thread& t : threads) {
    t.join();
  }
  EXPECT_EQ(failures, 0);
  EXPECT_EQ(cache.hits() + cache.misses(), 8U * 20000U);
  EXPECT_GT(cache.hits(), 0U);
  EXPECT_LE(cache.usage(), cache.capacity());
}

}  // namespace
}  // namespace lsm
