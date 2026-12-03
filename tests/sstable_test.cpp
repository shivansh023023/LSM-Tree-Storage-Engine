#include "lsm/sstable.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "lsm/bloom_filter.h"
#include "lsm/file_util.h"
#include "lsm/internal_key.h"
#include "lsm/limits.h"
#include "lsm/sstable_format.h"
#include "test_util.h"

namespace lsm {
namespace {

using std::string_literals::operator""s;
using test::TempDir;

using Entry = std::pair<std::string, std::string>;  // Internal key, value.

std::string Key(std::string_view user_key, SequenceNumber seq,
                ValueType type = kTypeValue) {
  return std::string(InternalKey(user_key, seq, type).Encode());
}

std::string ReadAll(const std::string& path) {
  std::string contents;
  const Status s = ReadFile(path, &contents);
  EXPECT_TRUE(s.ok()) << s.ToString();
  return contents;
}

std::unique_ptr<SSTableBuilder> CreateBuilder(
    const std::string& path, const SSTableBuilderOptions& options = {}) {
  std::unique_ptr<SSTableBuilder> builder;
  const Status s = SSTableBuilder::Create(path, options, &builder);
  EXPECT_TRUE(s.ok()) << s.ToString();
  return builder;
}

void BuildTable(const std::string& path, const std::vector<Entry>& entries,
                const SSTableBuilderOptions& options = {}) {
  const std::unique_ptr<SSTableBuilder> b = CreateBuilder(path, options);
  for (const auto& [key, value] : entries) {
    ASSERT_TRUE(b->Add(key, value).ok());
  }
  ASSERT_TRUE(b->Finish().ok());
}

std::string NumberedKey(std::size_t i) {
  const std::string digits = std::to_string(i);
  return "key" + std::string(8 - digits.size(), '0') + digits;
}

std::vector<Entry> NumberedEntries(std::size_t n) {
  std::vector<Entry> entries;
  for (std::size_t i = 0; i < n; ++i) {
    entries.emplace_back(Key(NumberedKey(i * 2), i + 1),
                         "value" + std::to_string(i));
  }
  return entries;
}

std::string_view BlockAt(std::string_view file, const BlockHandle& handle) {
  std::string_view contents;
  const Status s = VerifyBlock(
      file.substr(handle.offset, handle.size + kBlockTrailerSize), &contents);
  EXPECT_TRUE(s.ok()) << s.ToString();
  return contents;
}

// ---- Builder ----

// Decodes the file by hand and checks it against the specified layout.
TEST(SSTableBuilderTest, FileLayout) {
  const TempDir dir;
  const std::string path = dir.File("1.sst");
  const std::vector<Entry> entries = NumberedEntries(1000);
  const std::unique_ptr<SSTableBuilder> b = CreateBuilder(path);
  for (const auto& [key, value] : entries) {
    ASSERT_TRUE(b->Add(key, value).ok());
  }
  ASSERT_TRUE(b->Finish().ok());
  const std::string file = ReadAll(path);
  EXPECT_EQ(b->num_entries(), entries.size());
  EXPECT_EQ(b->file_size(), file.size());
  EXPECT_EQ(b->smallest_key(), entries.front().first);
  EXPECT_EQ(b->largest_key(), entries.back().first);

  Footer footer;
  ASSERT_TRUE(
      Footer::Decode(std::string_view(file).substr(file.size() - kFooterSize),
                     &footer)
          .ok());
  EXPECT_EQ(footer.filter.offset + footer.filter.size + kBlockTrailerSize,
            footer.index.offset);
  EXPECT_EQ(footer.index.offset + footer.index.size + kBlockTrailerSize,
            file.size() - kFooterSize);

  std::vector<Entry> seen;
  std::uint64_t next_offset = 0;
  std::string_view index = BlockAt(file, footer.index);
  while (!index.empty()) {
    IndexEntry index_entry;
    ASSERT_TRUE(GetIndexEntry(&index, &index_entry));
    EXPECT_EQ(index_entry.handle.offset, next_offset);
    next_offset += index_entry.handle.size + kBlockTrailerSize;
    if (!index.empty()) {
      EXPECT_GE(index_entry.handle.size, 4096U);
      EXPECT_LT(index_entry.handle.size, 4096U + 64U);
    }
    std::string_view block = BlockAt(file, index_entry.handle);
    while (!block.empty()) {
      DataEntry entry;
      ASSERT_TRUE(GetDataEntry(&block, &entry));
      seen.emplace_back(entry.internal_key, entry.value);
    }
    EXPECT_EQ(seen.back().first, index_entry.last_key);
  }
  EXPECT_EQ(next_offset, footer.filter.offset);
  EXPECT_EQ(seen, entries);

  BloomFilterBuilder filter;
  for (const Entry& e : entries) {
    filter.AddKey(ExtractUserKey(e.first));
  }
  EXPECT_EQ(BlockAt(file, footer.filter), filter.Finish());
}

TEST(SSTableBuilderTest, RejectsBadKeysWithoutLatching) {
  const TempDir dir;
  const std::string path = dir.File("1.sst");
  const std::unique_ptr<SSTableBuilder> b = CreateBuilder(path);
  const auto code = [&](const std::string& key, const std::string& value) {
    return b->Add(key, value).code();
  };
  constexpr StatusCode kBad = StatusCode::kInvalidArgument;
  ASSERT_TRUE(b->Add(Key("m", 10), "v").ok());
  EXPECT_EQ(code(Key("m", 10), "v"), kBad);  // Duplicate.
  EXPECT_EQ(code(Key("m", 11), "v"), kBad);  // Newer version after older.
  EXPECT_EQ(code(Key("a", 1), "v"), kBad);
  EXPECT_EQ(code(Key("", 1), "v"), kBad);
  EXPECT_EQ(code("short", "v"), kBad);
  EXPECT_EQ(code(Key(std::string(kMaxKeySize + 1, 'z'), 1), "v"), kBad);
  EXPECT_EQ(code(Key("z", 1), std::string(kMaxValueSize + 1, 'v')), kBad);
  std::string bad_type = Key("z", 1);
  bad_type[1] = 2;
  EXPECT_EQ(code(bad_type, "v"), kBad);

  EXPECT_EQ(b->num_entries(), 1U);
  EXPECT_TRUE(b->Add(Key("m", 9), "v").ok());
  EXPECT_TRUE(b->Add(Key("n", 99), "v").ok());
  EXPECT_TRUE(b->Finish().ok());
  EXPECT_EQ(b->num_entries(), 3U);
  EXPECT_EQ(b->largest_key(), Key("n", 99));
}

TEST(SSTableBuilderTest, ClosedBuilderRejectsCalls) {
  const TempDir dir;
  const std::unique_ptr<SSTableBuilder> finished =
      CreateBuilder(dir.File("1.sst"));
  ASSERT_TRUE(finished->Finish().ok());
  EXPECT_EQ(finished->Finish().code(), StatusCode::kInvalidArgument);
  EXPECT_EQ(finished->Add(Key("k", 1), "v").code(),
            StatusCode::kInvalidArgument);
  finished->Abandon();

  const std::unique_ptr<SSTableBuilder> abandoned =
      CreateBuilder(dir.File("2.sst"));
  ASSERT_TRUE(abandoned->Add(Key("k", 1), "v").ok());
  abandoned->Abandon();
  EXPECT_EQ(abandoned->Add(Key("l", 1), "v").code(),
            StatusCode::kInvalidArgument);
  EXPECT_EQ(abandoned->Finish().code(), StatusCode::kInvalidArgument);
  EXPECT_TRUE(ReadAll(dir.File("2.sst")).empty());
}

TEST(SSTableBuilderTest, CreateRefusesExistingFile) {
  const TempDir dir;
  CreateBuilder(dir.File("1.sst"));
  std::unique_ptr<SSTableBuilder> b;
  EXPECT_TRUE(SSTableBuilder::Create(dir.File("1.sst"), {}, &b).IsIOError());
  EXPECT_EQ(b, nullptr);
}

TEST(SSTableBuilderTest, EmptyTableHasNoKeys) {
  const TempDir dir;
  const std::unique_ptr<SSTableBuilder> b = CreateBuilder(dir.File("1.sst"));
  ASSERT_TRUE(b->Finish().ok());
  EXPECT_EQ(b->num_entries(), 0U);
  EXPECT_TRUE(b->smallest_key().empty());
  EXPECT_TRUE(b->largest_key().empty());
  EXPECT_EQ(b->file_size(), std::filesystem::file_size(dir.File("1.sst")));
}

TEST(SSTableBuilderTest, Deterministic) {
  const TempDir dir;
  BuildTable(dir.File("1.sst"), NumberedEntries(1000));
  BuildTable(dir.File("2.sst"), NumberedEntries(1000));
  EXPECT_EQ(ReadAll(dir.File("1.sst")), ReadAll(dir.File("2.sst")));
}

TEST(SSTableBuilderTest, WriteFailureLatches) {
  const TempDir dir;
  const std::unique_ptr<SSTableBuilder> b = CreateBuilder(dir.File("1.sst"));
  {
    const test::ScopedFileSizeLimit limit(5000);
    Status s;
    for (std::size_t i = 0; s.ok() && i < 1000; ++i) {
      s = b->Add(Key(NumberedKey(i), 1), std::string(100, 'v'));
    }
    EXPECT_TRUE(s.IsIOError()) << s.ToString();
  }
  EXPECT_TRUE(b->Add(Key("z", 1), "v").IsIOError());
  EXPECT_TRUE(b->Finish().IsIOError());
}

}  // namespace
}  // namespace lsm
