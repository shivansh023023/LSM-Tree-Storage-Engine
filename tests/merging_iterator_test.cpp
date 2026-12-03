#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "lsm/internal_key.h"
#include "lsm/iterator.h"
#include "lsm/memtable.h"
#include "lsm/sstable.h"
#include "test_util.h"

namespace lsm {
namespace {

using Entry = std::pair<std::string, std::string>;  // Internal key, value.
using Children = std::vector<std::unique_ptr<Iterator>>;

std::string Key(std::string_view user_key, SequenceNumber seq,
                ValueType type = kTypeValue) {
  return std::string(InternalKey(user_key, seq, type).Encode());
}

// Yields sorted entries; after `fail_after` of them, fails with Corruption.
class VectorIterator final : public Iterator {
 public:
  static constexpr std::size_t kNever = ~std::size_t{0};

  explicit VectorIterator(std::vector<Entry> entries,
                          std::size_t fail_after = kNever)
      : entries_(std::move(entries)), fail_after_(fail_after) {
    pos_ = entries_.size();
  }

  [[nodiscard]] bool Valid() const override {
    return started_ && pos_ < entries_.size() && pos_ < fail_after_;
  }
  void SeekToFirst() override {
    started_ = true;
    pos_ = 0;
  }
  void Seek(std::string_view target) override {
    started_ = true;
    pos_ = 0;
    while (Valid() &&
           InternalKeyComparator().Compare(entries_[pos_].first, target) < 0) {
      ++pos_;
    }
  }
  void Next() override { ++pos_; }
  [[nodiscard]] std::string_view key() const override {
    return entries_[pos_].first;
  }
  [[nodiscard]] std::string_view value() const override {
    return entries_[pos_].second;
  }
  [[nodiscard]] Status status() const override {
    return started_ && pos_ >= fail_after_ ? Status::Corruption("injected")
                                           : Status::OK();
  }

 private:
  std::vector<Entry> entries_;
  std::size_t fail_after_;
  std::size_t pos_ = 0;
  bool started_ = false;
};

std::unique_ptr<Iterator> FromVector(
    std::vector<Entry> entries,
    std::size_t fail_after = VectorIterator::kNever) {
  return std::make_unique<VectorIterator>(std::move(entries), fail_after);
}

std::vector<Entry> Drain(Iterator* it) {
  std::vector<Entry> result;
  for (; it->Valid(); it->Next()) {
    result.emplace_back(it->key(), it->value());
  }
  return result;
}

TEST(MergingIteratorTest, NoChildren) {
  const auto it = NewMergingIterator({});
  EXPECT_FALSE(it->Valid());
  it->SeekToFirst();
  EXPECT_FALSE(it->Valid());
  it->Seek(Key("a", 1));
  EXPECT_FALSE(it->Valid());
  EXPECT_TRUE(it->status().ok());
}

TEST(MergingIteratorTest, OneChildAndEmptyChildren) {
  const std::vector<Entry> entries = {{Key("a", 1), "1"}, {Key("b", 2), "2"}};
  Children children;
  children.push_back(FromVector({}));
  children.push_back(FromVector(entries));
  children.push_back(FromVector({}));
  const auto it = NewMergingIterator(std::move(children));
  EXPECT_FALSE(it->Valid());  // Until the first seek.
  it->SeekToFirst();
  EXPECT_EQ(Drain(it.get()), entries);
  EXPECT_TRUE(it->status().ok());
  it->SeekToFirst();  // Can be restarted.
  EXPECT_EQ(Drain(it.get()), entries);
}

TEST(MergingIteratorTest, FiveOverlappingChildren) {
  // Every child has a version of every key; sequence numbers interleave.
  std::vector<Entry> all;
  Children children;
  for (std::size_t c = 0; c < 5; ++c) {
    std::vector<Entry> entries;
    for (const char* user_key : {"a", "b", "c", "d"}) {
      for (std::size_t round = 3; round-- > 0;) {
        const SequenceNumber seq = round * 5 + c + 1;
        entries.emplace_back(
            Key(user_key, seq, seq % 4 == 0 ? kTypeDeletion : kTypeValue),
            std::to_string(seq));
      }
    }
    all.insert(all.end(), entries.begin(), entries.end());
    children.push_back(FromVector(std::move(entries)));
  }
  std::sort(all.begin(), all.end(), [](const Entry& a, const Entry& b) {
    return InternalKeyComparator().Compare(a.first, b.first) < 0;
  });
  const auto it = NewMergingIterator(std::move(children));
  it->SeekToFirst();
  EXPECT_EQ(Drain(it.get()), all);

  // Seek to each entry, and between versions.
  for (std::size_t i = 0; i < all.size(); ++i) {
    it->Seek(all[i].first);
    EXPECT_EQ(Drain(it.get()),
              std::vector<Entry>(
                  all.begin() + static_cast<std::ptrdiff_t>(i), all.end()));
  }
  it->Seek(Key("", kMaxSequenceNumber));  // Before the first.
  EXPECT_EQ(Drain(it.get()).size(), all.size());
  it->Seek(Key("bb", 1));
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), Key("c", 15));
  it->Seek(Key("z", 1));  // Past the last.
  EXPECT_FALSE(it->Valid());
  EXPECT_TRUE(it->status().ok());
}

TEST(MergingIteratorTest, EqualKeysAreAllYieldedInChildOrder) {
  Children children;
  for (const char* value : {"first", "second", "third"}) {
    children.push_back(FromVector({{Key("k", 1), value}}));
  }
  const auto it = NewMergingIterator(std::move(children));
  it->SeekToFirst();
  EXPECT_EQ(Drain(it.get()),
            (std::vector<Entry>{{Key("k", 1), "first"},
                                {Key("k", 1), "second"},
                                {Key("k", 1), "third"}}));
}

TEST(MergingIteratorTest, ChildErrorStopsMergeAtOnce) {
  for (std::size_t fail_after = 0; fail_after <= 3; ++fail_after) {
    SCOPED_TRACE(fail_after);
    Children children;
    children.push_back(FromVector(
        {{Key("a", 1), ""}, {Key("c", 1), ""}, {Key("e", 1), ""}},
        fail_after));
    children.push_back(FromVector(
        {{Key("b", 1), ""}, {Key("d", 1), ""}, {Key("f", 1), ""}}));
    const auto it = NewMergingIterator(std::move(children));
    it->SeekToFirst();
    // The error is hit on advancing past the last good entry of the child.
    const std::size_t expected = fail_after == 0 ? 0 : fail_after * 2 - 1;
    EXPECT_EQ(Drain(it.get()).size(), expected);
    EXPECT_TRUE(it->status().IsCorruption());

    it->Seek(Key("z", 1));
    EXPECT_FALSE(it->Valid());
    EXPECT_TRUE(it->status().IsCorruption());
  }
}

TEST(MergingIteratorTest, MalformedSeekTargetIsRejected) {
  Children children;
  children.push_back(FromVector({{Key("a", 1), ""}}));
  const auto it = NewMergingIterator(std::move(children));
  it->Seek("short");
  EXPECT_FALSE(it->Valid());
  EXPECT_EQ(it->status().code(), StatusCode::kInvalidArgument);
  it->SeekToFirst();
  EXPECT_TRUE(it->Valid());
  EXPECT_TRUE(it->status().ok());
}

TEST(MergingIteratorTest, RandomSplitsMatchSortedInput) {
  std::mt19937_64 rng(11);
  for (std::size_t k = 1; k <= 12; ++k) {
    std::vector<std::vector<Entry>> parts(k);
    std::vector<Entry> all;
    for (SequenceNumber seq = 1; seq <= 500; ++seq) {
      const Entry e = {Key("k" + std::to_string(rng() % 50), seq),
                       std::to_string(seq)};
      all.push_back(e);
      parts[rng() % k].push_back(e);
    }
    const auto less = [](const Entry& a, const Entry& b) {
      return InternalKeyComparator().Compare(a.first, b.first) < 0;
    };
    std::sort(all.begin(), all.end(), less);
    Children children;
    for (auto& part : parts) {
      std::sort(part.begin(), part.end(), less);
      children.push_back(FromVector(std::move(part)));
    }
    const auto it = NewMergingIterator(std::move(children));
    it->SeekToFirst();
    EXPECT_EQ(Drain(it.get()), all);
  }
}

TEST(MergingIteratorTest, MergesMemTableAndSSTable) {
  const test::TempDir dir;
  MemTable mem;
  ASSERT_TRUE(mem.Add(10, kTypeValue, "a", "new").ok());
  ASSERT_TRUE(mem.Add(11, kTypeDeletion, "b", "").ok());
  std::unique_ptr<SSTableBuilder> builder;
  ASSERT_TRUE(SSTableBuilder::Create(dir.File("1.sst"), {}, &builder).ok());
  ASSERT_TRUE(builder->Add(Key("a", 1), "old").ok());
  ASSERT_TRUE(builder->Add(Key("c", 2), "c").ok());
  ASSERT_TRUE(builder->Finish().ok());
  std::unique_ptr<SSTableReader> table;
  ASSERT_TRUE(SSTableReader::Open(dir.File("1.sst"), &table).ok());

  Children children;
  children.push_back(mem.NewUniqueIterator());
  children.push_back(table->NewIterator());
  const auto it = NewMergingIterator(std::move(children));
  it->SeekToFirst();
  EXPECT_EQ(Drain(it.get()),
            (std::vector<Entry>{{Key("a", 10), "new"},
                                {Key("a", 1), "old"},
                                {Key("b", 11, kTypeDeletion), ""},
                                {Key("c", 2), "c"}}));
}

}  // namespace
}  // namespace lsm
