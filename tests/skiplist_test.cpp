#include "lsm/skiplist.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <random>
#include <set>
#include <thread>
#include <vector>

#include "lsm/arena.h"

namespace lsm {
namespace {

using List = SkipList<std::uint64_t, std::less<>>;

std::vector<std::uint64_t> Contents(const List& list) {
  std::vector<std::uint64_t> keys;
  List::Iterator it(&list);
  for (it.SeekToFirst(); it.Valid(); it.Next()) {
    keys.push_back(it.key());
  }
  return keys;
}

TEST(ArenaTest, AllocationsAreAlignedAndDisjoint) {
  Arena arena;
  EXPECT_EQ(arena.MemoryUsage(), 0U);
  struct Piece {
    char* data;
    std::size_t size;
    char fill;
  };
  std::vector<Piece> pieces;
  std::size_t total = 0;
  for (std::size_t i = 0; i < 2000; ++i) {
    // Covers empty, small and dedicated-block sizes.
    const std::size_t size = i % 100 == 0 ? 5000 + i : i % 70;
    const std::size_t align = std::size_t{1} << (i % 5);
    char* const data = arena.Allocate(size, align);
    ASSERT_NE(data, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(data) % align, 0U);
    const char fill = static_cast<char>(i & 0xFF);
    std::memset(data, fill, size);
    pieces.push_back({data, size, fill});
    total += size;
    EXPECT_GE(arena.MemoryUsage(), total);
  }
  for (const Piece& p : pieces) {
    for (std::size_t i = 0; i < p.size; ++i) {
      ASSERT_EQ(p.data[i], p.fill);
    }
  }
}

TEST(SkipListTest, Empty) {
  Arena arena;
  const List list(&arena);
  EXPECT_FALSE(list.Contains(0));
  EXPECT_FALSE(list.Contains(10));
  List::Iterator it(&list);
  EXPECT_FALSE(it.Valid());
  it.SeekToFirst();
  EXPECT_FALSE(it.Valid());
  it.Seek(0);
  EXPECT_FALSE(it.Valid());
}

TEST(SkipListTest, SingleInsert) {
  Arena arena;
  List list(&arena);
  EXPECT_TRUE(list.Insert(5));
  EXPECT_TRUE(list.Contains(5));
  EXPECT_FALSE(list.Contains(4));
  EXPECT_FALSE(list.Contains(6));
  EXPECT_EQ(Contents(list), std::vector<std::uint64_t>{5});
}

TEST(SkipListTest, KeyEqualToHeadSentinelIsNotPresentUntilInserted) {
  Arena arena;
  List list(&arena);
  EXPECT_FALSE(list.Contains(0));
  EXPECT_TRUE(list.Insert(0));
  EXPECT_TRUE(list.Contains(0));
}

TEST(SkipListTest, DuplicateInsertIsRejected) {
  Arena arena;
  List list(&arena);
  EXPECT_TRUE(list.Insert(1));
  EXPECT_TRUE(list.Insert(2));
  const std::size_t usage = list.ApproximateMemoryUsage();
  EXPECT_FALSE(list.Insert(1));
  EXPECT_FALSE(list.Insert(2));
  EXPECT_EQ(list.ApproximateMemoryUsage(), usage);
  EXPECT_EQ(Contents(list), (std::vector<std::uint64_t>{1, 2}));
}

TEST(SkipListTest, AscendingAndDescendingInserts) {
  Arena arena;
  List up(&arena);
  List down(&arena);
  std::vector<std::uint64_t> expected;
  for (std::uint64_t i = 0; i < 1000; ++i) {
    expected.push_back(i);
    ASSERT_TRUE(up.Insert(i));
    ASSERT_TRUE(down.Insert(999 - i));
  }
  EXPECT_EQ(Contents(up), expected);
  EXPECT_EQ(Contents(down), expected);
}

TEST(SkipListTest, RandomInsertsMatchSet) {
  Arena arena;
  List list(&arena);
  std::set<std::uint64_t> model;
  std::mt19937_64 rng(12345);
  for (int i = 0; i < 5000; ++i) {
    const std::uint64_t key = rng() % 10000;
    EXPECT_EQ(list.Insert(key), model.insert(key).second);
  }
  ASSERT_GT(model.size(), 1000U);
  EXPECT_EQ(Contents(list),
            std::vector<std::uint64_t>(model.begin(), model.end()));

  List::Iterator it(&list);
  for (std::uint64_t key = 0; key <= 10001; ++key) {
    EXPECT_EQ(list.Contains(key), model.contains(key));
    const auto expected = model.lower_bound(key);
    it.Seek(key);
    ASSERT_EQ(it.Valid(), expected != model.end());
    if (it.Valid()) {
      EXPECT_EQ(it.key(), *expected);
    }
  }
}

TEST(SkipListTest, Seek) {
  Arena arena;
  List list(&arena);
  for (const std::uint64_t key : {30U, 10U, 20U}) {
    ASSERT_TRUE(list.Insert(key));
  }
  List::Iterator it(&list);

  it.Seek(20);  // Exact.
  ASSERT_TRUE(it.Valid());
  EXPECT_EQ(it.key(), 20U);

  it.Seek(11);  // Between keys.
  ASSERT_TRUE(it.Valid());
  EXPECT_EQ(it.key(), 20U);
  it.Next();
  ASSERT_TRUE(it.Valid());
  EXPECT_EQ(it.key(), 30U);
  it.Next();
  EXPECT_FALSE(it.Valid());

  it.Seek(1);  // Before the first; also backwards from the end.
  ASSERT_TRUE(it.Valid());
  EXPECT_EQ(it.key(), 10U);

  it.Seek(31);  // Past the last.
  EXPECT_FALSE(it.Valid());
}

TEST(SkipListTest, IteratorSeesLaterInserts) {
  Arena arena;
  List list(&arena);
  ASSERT_TRUE(list.Insert(1));
  List::Iterator it(&list);
  it.SeekToFirst();
  ASSERT_TRUE(list.Insert(2));
  it.Next();
  ASSERT_TRUE(it.Valid());
  EXPECT_EQ(it.key(), 2U);
}

TEST(SkipListTest, SameSeedGivesSameLayout) {
  Arena a;
  Arena b;
  List list_a(&a, {}, 7);
  List list_b(&b, {}, 7);
  for (std::uint64_t i = 0; i < 10000; ++i) {
    ASSERT_TRUE(list_a.Insert(i));
    ASSERT_TRUE(list_b.Insert(i));
    ASSERT_EQ(a.MemoryUsage(), b.MemoryUsage());
  }
}

TEST(SkipListTest, MemoryUsageGrowsAndIsBounded) {
  Arena arena;
  List list(&arena);
  const std::size_t before = list.ApproximateMemoryUsage();
  EXPECT_GT(before, 0U);
  constexpr std::size_t kCount = 10000;
  for (std::uint64_t i = 0; i < kCount; ++i) {
    ASSERT_TRUE(list.Insert(i));
  }
  const std::size_t growth = list.ApproximateMemoryUsage() - before;
  // Key plus an expected 4/3 links is about 19 bytes.
  EXPECT_GE(growth, kCount * 16);
  EXPECT_LE(growth, kCount * 24);
}

// One writer, several readers without locks. Run under TSan to check ordering.
TEST(SkipListTest, ConcurrentReadsDuringInserts) {
  Arena arena;
  List list(&arena);
  constexpr std::uint64_t kCount = 20000;
  std::atomic<std::uint64_t> inserted{0};
  std::atomic<bool> failed{false};

  std::vector<std::thread> readers;
  for (int r = 0; r < 3; ++r) {
    readers.emplace_back([&] {
      std::uint64_t visible = 0;
      while (visible < kCount && !failed) {
        visible = inserted.load(std::memory_order_acquire);
        if (visible > 0 &&
            !list.Contains((visible - 1) * 7919 % kCount)) {
          failed = true;
        }
        std::uint64_t seen = 0;
        std::uint64_t last = 0;
        List::Iterator it(&list);
        for (it.SeekToFirst(); it.Valid(); it.Next()) {
          if (seen > 0 && it.key() <= last) {
            failed = true;
          }
          last = it.key();
          ++seen;
        }
        if (seen < visible) {
          failed = true;
        }
      }
    });
  }
  for (std::uint64_t i = 0; i < kCount; ++i) {
    // 7919 is coprime to kCount, so this is a permutation.
    if (!list.Insert(i * 7919 % kCount)) {
      failed = true;
    }
    inserted.store(i + 1, std::memory_order_release);
  }
  for (std::thread& t : readers) {
    t.join();
  }
  EXPECT_FALSE(failed);
}

}  // namespace
}  // namespace lsm
