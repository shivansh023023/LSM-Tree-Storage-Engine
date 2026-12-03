#include "lsm/db_iterator.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "lsm/file_util.h"
#include "lsm/memtable.h"
#include "test_util.h"

namespace lsm {
namespace {

using Pairs = std::vector<std::pair<std::string, std::string>>;

class DBIteratorTest : public ::testing::Test {
 protected:
  void Put(SequenceNumber seq, std::string_view key, std::string_view value) {
    ASSERT_TRUE(mem_.Add(seq, kTypeValue, key, value).ok());
  }
  void Delete(SequenceNumber seq, std::string_view key) {
    ASSERT_TRUE(mem_.Add(seq, kTypeDeletion, key, "").ok());
  }
  std::unique_ptr<Iterator> New(SequenceNumber snapshot = kMaxSequenceNumber) {
    return NewDBIterator(mem_.NewUniqueIterator(), snapshot);
  }
  static Pairs Drain(Iterator* it) {
    Pairs result;
    for (; it->Valid(); it->Next()) {
      result.emplace_back(it->key(), it->value());
    }
    EXPECT_TRUE(it->status().ok());
    return result;
  }
  Pairs Scan(SequenceNumber snapshot = kMaxSequenceNumber) {
    const auto it = New(snapshot);
    it->SeekToFirst();
    return Drain(it.get());
  }

  MemTable mem_;
};

TEST_F(DBIteratorTest, Empty) {
  const auto it = New();
  EXPECT_FALSE(it->Valid());
  EXPECT_TRUE(Scan().empty());
  it->Seek("a");
  EXPECT_FALSE(it->Valid());
}

TEST_F(DBIteratorTest, YieldsNewestVisibleAndHidesTombstones) {
  Put(1, "a", "a1");
  Put(2, "b", "b2");
  Put(3, "a", "a3");
  Delete(4, "b");
  Put(5, "c", "c5");
  Put(6, "b", "b6");
  Delete(7, "c");
  EXPECT_EQ(Scan(), (Pairs{{"a", "a3"}, {"b", "b6"}}));
  EXPECT_EQ(Scan(6), (Pairs{{"a", "a3"}, {"b", "b6"}, {"c", "c5"}}));
  EXPECT_EQ(Scan(4), (Pairs{{"a", "a3"}}));
  EXPECT_EQ(Scan(2), (Pairs{{"a", "a1"}, {"b", "b2"}}));
  EXPECT_EQ(Scan(0), Pairs{});
}

TEST_F(DBIteratorTest, OnlyTombstones) {
  Delete(1, "a");
  Delete(2, "b");
  EXPECT_TRUE(Scan().empty());
}

TEST_F(DBIteratorTest, EmptyKeyAndValueAreLive) {
  Put(1, "", "empty key");
  Put(2, std::string("\0", 1), "");
  EXPECT_EQ(Scan(), (Pairs{{"", "empty key"}, {std::string("\0", 1), ""}}));
}

TEST_F(DBIteratorTest, Seek) {
  Put(1, "b", "b");
  Delete(2, "d");
  Put(3, "f", "f");
  const auto it = New();
  it->Seek("a");
  EXPECT_EQ(Drain(it.get()), (Pairs{{"b", "b"}, {"f", "f"}}));
  it->Seek("b");
  EXPECT_EQ(it->key(), "b");
  it->Seek("d");  // Deleted: moves on.
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), "f");
  it->Seek("b");  // Backwards, to the key just decided.
  EXPECT_EQ(it->key(), "b");
  it->Seek("g");
  EXPECT_FALSE(it->Valid());
}

TEST_F(DBIteratorTest, PinnedObjectOutlivesInput) {
  auto mem = std::make_shared<MemTable>();
  ASSERT_TRUE(mem->Add(1, kTypeValue, "k", "v").ok());
  auto input = mem->NewUniqueIterator();
  const std::weak_ptr<MemTable> weak = mem;
  auto it = NewDBIterator(std::move(input), 1, std::move(mem));
  it->SeekToFirst();
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->value(), "v");
  it.reset();
  EXPECT_TRUE(weak.expired());
}

TEST(FileLockTest, ExcludesSecondHolder) {
  const test::TempDir dir;
  const std::string path = dir.File("LOCK");
  auto first = std::make_unique<FileLock>();
  ASSERT_TRUE(first->Acquire(path).ok());
  FileLock second;
  EXPECT_TRUE(second.Acquire(path).IsIOError());
  first.reset();
  EXPECT_TRUE(second.Acquire(path).ok());
  EXPECT_EQ(second.Acquire(path).code(), StatusCode::kInvalidArgument);
}

}  // namespace
}  // namespace lsm
