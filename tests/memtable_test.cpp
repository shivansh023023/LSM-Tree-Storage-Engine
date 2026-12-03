#include "lsm/memtable.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <map>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lsm {
namespace {

using std::string_view_literals::operator""sv;

void Put(MemTable* mem, SequenceNumber seq, std::string_view key,
         std::string_view value) {
  ASSERT_TRUE(mem->Add(seq, kTypeValue, key, value).ok());
}

void Delete(MemTable* mem, SequenceNumber seq, std::string_view key) {
  ASSERT_TRUE(mem->Add(seq, kTypeDeletion, key, {}).ok());
}

// "=<value>" if found, otherwise "TOMBSTONE" or "ABSENT".
std::string Lookup(const MemTable& mem, std::string_view key,
                   SequenceNumber snapshot = kMaxSequenceNumber) {
  std::string value = "untouched";
  bool tombstone = true;
  const Status s = mem.Get(key, snapshot, &value, &tombstone);
  if (s.ok()) {
    EXPECT_FALSE(tombstone);
    return "=" + value;
  }
  EXPECT_TRUE(s.IsNotFound()) << s.ToString();
  EXPECT_EQ(value, "untouched");
  return tombstone ? "TOMBSTONE" : "ABSENT";
}

TEST(MemTableTest, EmptyTable) {
  const MemTable mem;
  EXPECT_EQ(Lookup(mem, "k"), "ABSENT");
  EXPECT_EQ(Lookup(mem, ""), "ABSENT");
  MemTable::Iterator it = mem.NewIterator();
  EXPECT_FALSE(it.Valid());
  it.SeekToFirst();
  EXPECT_FALSE(it.Valid());
}

TEST(MemTableTest, PutThenGet) {
  MemTable mem;
  Put(&mem, 1, "b", "vb");
  Put(&mem, 2, "d", "vd");
  EXPECT_EQ(Lookup(mem, "b"), "=vb");
  EXPECT_EQ(Lookup(mem, "d"), "=vd");
  // Before, between, after, and prefix or extension of a present key.
  for (const std::string_view key : {"a", "c", "e", "", "bb"}) {
    EXPECT_EQ(Lookup(mem, key), "ABSENT") << key;
  }
}

TEST(MemTableTest, OverwriteReturnsNewest) {
  MemTable mem;
  Put(&mem, 1, "k", "v1");
  Put(&mem, 2, "k", "v2");
  Put(&mem, 300, "k", "v300");
  EXPECT_EQ(Lookup(mem, "k"), "=v300");
}

TEST(MemTableTest, SnapshotsSeeOlderVersions) {
  MemTable mem;
  Put(&mem, 10, "k", "v10");
  Put(&mem, 20, "k", "v20");
  EXPECT_EQ(Lookup(mem, "k", 0), "ABSENT");
  EXPECT_EQ(Lookup(mem, "k", 9), "ABSENT");
  EXPECT_EQ(Lookup(mem, "k", 10), "=v10");
  EXPECT_EQ(Lookup(mem, "k", 19), "=v10");
  EXPECT_EQ(Lookup(mem, "k", 20), "=v20");
  EXPECT_EQ(Lookup(mem, "k", ~SequenceNumber{0}), "=v20");
}

TEST(MemTableTest, InvisibleVersionDoesNotLeakNextKey) {
  MemTable mem;
  Put(&mem, 10, "a", "va");
  Put(&mem, 1, "b", "vb");
  EXPECT_EQ(Lookup(mem, "a", 5), "ABSENT");
  EXPECT_EQ(Lookup(mem, "b", 5), "=vb");
}

TEST(MemTableTest, TombstoneShadowsOlderValue) {
  MemTable mem;
  Put(&mem, 1, "k", "v1");
  Delete(&mem, 2, "k");
  EXPECT_EQ(Lookup(mem, "k"), "TOMBSTONE");
  EXPECT_EQ(Lookup(mem, "k", 2), "TOMBSTONE");
  EXPECT_EQ(Lookup(mem, "k", 1), "=v1");
}

TEST(MemTableTest, TombstoneWithoutOlderValue) {
  MemTable mem;
  Delete(&mem, 5, "k");
  EXPECT_EQ(Lookup(mem, "k"), "TOMBSTONE");
  EXPECT_EQ(Lookup(mem, "k", 4), "ABSENT");
  EXPECT_EQ(Lookup(mem, "j"), "ABSENT");
}

TEST(MemTableTest, PutAfterDeleteResurrects) {
  MemTable mem;
  Put(&mem, 1, "k", "v1");
  Delete(&mem, 2, "k");
  Put(&mem, 3, "k", "v3");
  EXPECT_EQ(Lookup(mem, "k"), "=v3");
  EXPECT_EQ(Lookup(mem, "k", 2), "TOMBSTONE");
  EXPECT_EQ(Lookup(mem, "k", 1), "=v1");
}

TEST(MemTableTest, TombstoneOutParamIsOptional) {
  MemTable mem;
  Delete(&mem, 1, "k");
  std::string value;
  EXPECT_TRUE(mem.Get("k", 1, &value).IsNotFound());
}

TEST(MemTableTest, EmptyValueIsNotATombstone) {
  MemTable mem;
  Put(&mem, 1, "k", "");
  EXPECT_EQ(Lookup(mem, "k"), "=");
}

TEST(MemTableTest, BinaryKeysAndValues) {
  MemTable mem;
  Put(&mem, 1, "a\0b"sv, "v\0\xFF"sv);
  Put(&mem, 2, "a"sv, "plain");
  Put(&mem, 3, "a\0"sv, "nul");
  Put(&mem, 4, "\xFF\xFF"sv, "high");
  EXPECT_EQ(Lookup(mem, "a\0b"sv), "=v\0\xFF"sv);
  EXPECT_EQ(Lookup(mem, "a"sv), "=plain");
  EXPECT_EQ(Lookup(mem, "a\0"sv), "=nul");
  EXPECT_EQ(Lookup(mem, "\xFF\xFF"sv), "=high");
  EXPECT_EQ(Lookup(mem, "a\0c"sv), "ABSENT");
}

TEST(MemTableTest, CopiesItsInputs) {
  MemTable mem;
  {
    std::string key = "key";
    std::string value(10000, 'v');
    Put(&mem, 1, key, value);
    key.assign("xxx");
    value.assign(10000, 'x');
  }
  EXPECT_EQ(Lookup(mem, "key"), "=" + std::string(10000, 'v'));
}

TEST(MemTableTest, AddRejectsBadInput) {
  MemTable mem;
  EXPECT_TRUE(mem.Add(kMaxSequenceNumber, kTypeValue, "k", "v").ok());
  EXPECT_EQ(mem.Add(kMaxSequenceNumber + 1, kTypeValue, "k", "v").code(),
            StatusCode::kInvalidArgument);
  EXPECT_EQ(mem.Add(kMaxSequenceNumber, kTypeValue, "k", "other").code(),
            StatusCode::kInvalidArgument);
  EXPECT_EQ(Lookup(mem, "k"), "=v");
}

TEST(MemTableTest, IteratesInInternalKeyOrder) {
  MemTable mem;
  Put(&mem, 1, "b", "b1");
  Put(&mem, 2, "a", "a2");
  Delete(&mem, 3, "b");
  Put(&mem, 4, "a", "a4");
  Put(&mem, 5, "c", "");

  std::vector<std::string> seen;
  MemTable::Iterator it = mem.NewIterator();
  for (it.SeekToFirst(); it.Valid(); it.Next()) {
    ParsedInternalKey k;
    ASSERT_TRUE(ParseInternalKey(it.key(), &k));
    seen.push_back(std::string(k.user_key) + "@" + std::to_string(k.sequence) +
                   (k.type == kTypeValue ? "=" : "!") +
                   std::string(it.value()));
  }
  EXPECT_EQ(seen, (std::vector<std::string>{"a@4=a4", "a@2=a2", "b@3!",
                                            "b@1=b1", "c@5="}));

  it.Seek(LookupKey("b", 2).internal_key());
  ASSERT_TRUE(it.Valid());
  EXPECT_EQ(it.value(), "b1");
  it.Seek(LookupKey("d", kMaxSequenceNumber).internal_key());
  EXPECT_FALSE(it.Valid());
}

TEST(MemTableTest, MemoryUsageTracksData) {
  MemTable mem;
  std::size_t last = mem.ApproximateMemoryUsage();
  std::size_t data = 0;
  for (SequenceNumber seq = 1; seq <= 1000; ++seq) {
    const std::string key = "key" + std::to_string(seq);
    const std::string value(100, 'v');
    Put(&mem, seq, key, value);
    data += key.size() + value.size();
    const std::size_t now = mem.ApproximateMemoryUsage();
    EXPECT_GE(now, last);
    EXPECT_GE(now, data);
    last = now;
  }
  EXPECT_LE(last, data * 2);

  Put(&mem, 1001, "big", std::string(1 << 20, 'v'));
  EXPECT_GE(mem.ApproximateMemoryUsage(), last + (1 << 20));
}

TEST(MemTableTest, RandomOperationsMatchModel) {
  MemTable mem;
  // key -> history of (seq, expected Lookup result).
  std::map<std::string, std::vector<std::pair<SequenceNumber, std::string>>>
      model;
  std::mt19937_64 rng(2024);
  constexpr SequenceNumber kOps = 5000;
  for (SequenceNumber seq = 1; seq <= kOps; ++seq) {
    const std::string key = "k" + std::to_string(rng() % 200);
    if (rng() % 4 == 0) {
      Delete(&mem, seq, key);
      model[key].emplace_back(seq, "TOMBSTONE");
    } else {
      const std::string value = "v" + std::to_string(seq);
      Put(&mem, seq, key, value);
      model[key].emplace_back(seq, "=" + value);
    }
  }
  for (int i = 0; i < 20000; ++i) {
    const std::string key = "k" + std::to_string(rng() % 210);
    const SequenceNumber snapshot = rng() % (kOps + 2);
    std::string expected = "ABSENT";
    for (const auto& [seq, result] : model[key]) {
      if (seq <= snapshot) {
        expected = result;
      }
    }
    ASSERT_EQ(Lookup(mem, key, snapshot), expected)
        << key << "@" << snapshot;
  }
}

}  // namespace
}  // namespace lsm
