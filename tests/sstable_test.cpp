#include "lsm/sstable.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "lsm/bloom_filter.h"
#include "lsm/coding.h"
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

// ---- Reader ----

std::unique_ptr<SSTableReader> OpenTable(const std::string& path) {
  std::unique_ptr<SSTableReader> reader;
  const Status s = SSTableReader::Open(path, &reader);
  EXPECT_TRUE(s.ok()) << s.ToString();
  return reader;
}

std::unique_ptr<SSTableReader> BuildAndOpen(
    const std::string& path, const std::vector<Entry>& entries,
    const SSTableBuilderOptions& options = {}) {
  BuildTable(path, entries, options);
  return OpenTable(path);
}

// "=<value>" if found, otherwise "TOMBSTONE", "ABSENT" or the error.
std::string Lookup(const SSTableReader& table, std::string_view key,
                   SequenceNumber snapshot = kMaxSequenceNumber) {
  std::string value = "untouched";
  bool tombstone = true;
  const Status s = table.Get(key, snapshot, &value, &tombstone);
  if (s.ok()) {
    EXPECT_FALSE(tombstone);
    return "=" + value;
  }
  EXPECT_EQ(value, "untouched");
  if (!s.IsNotFound()) {
    return s.ToString();
  }
  return tombstone ? "TOMBSTONE" : "ABSENT";
}

std::vector<Entry> Scan(const SSTableReader& table) {
  std::vector<Entry> entries;
  const auto it = table.NewIterator();
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    entries.emplace_back(it->key(), it->value());
  }
  EXPECT_TRUE(it->status().ok()) << it->status().ToString();
  return entries;
}

TEST(SSTableReaderTest, SingleKey) {
  const TempDir dir;
  const std::vector<Entry> entries = {{Key("k", 5), "v"}};
  const auto table = BuildAndOpen(dir.File("1.sst"), entries);
  EXPECT_EQ(Lookup(*table, "k"), "=v");
  EXPECT_EQ(Lookup(*table, "k", 5), "=v");
  EXPECT_EQ(Lookup(*table, "k", 4), "ABSENT");
  EXPECT_EQ(Lookup(*table, "j"), "ABSENT");
  EXPECT_EQ(Lookup(*table, "l"), "ABSENT");
  EXPECT_EQ(Scan(*table), entries);
}

TEST(SSTableReaderTest, EmptyTable) {
  const TempDir dir;
  const auto table = BuildAndOpen(dir.File("1.sst"), {});
  EXPECT_EQ(table->num_data_blocks(), 0U);
  EXPECT_EQ(Lookup(*table, "k"), "ABSENT");
  EXPECT_TRUE(Scan(*table).empty());
  const auto it = table->NewIterator();
  it->Seek(Key("k", 1));
  EXPECT_FALSE(it->Valid());
  EXPECT_TRUE(it->status().ok());
}

TEST(SSTableReaderTest, ManyKeysAcrossManyBlocks) {
  const TempDir dir;
  const std::vector<Entry> entries = NumberedEntries(20000);
  const auto table = BuildAndOpen(dir.File("1.sst"), entries);
  EXPECT_GT(table->num_data_blocks(), 100U);
  EXPECT_EQ(Scan(*table), entries);
  for (std::size_t i = 0; i < entries.size(); ++i) {
    ASSERT_EQ(Lookup(*table, NumberedKey(i * 2)), "=" + entries[i].second);
    ASSERT_EQ(Lookup(*table, NumberedKey(i * 2 + 1)), "ABSENT");
  }
}

TEST(SSTableReaderTest, BinaryAndEmptyAndLargeData) {
  const TempDir dir;
  const std::vector<Entry> entries = {
      {Key("\0"s, 1), "nul"},
      {Key("a", 2), ""},
      {Key("a\0"s, 3), "v\0w"s},
      {Key("a\0b"s, 4), std::string(1 << 20, 'x')},
      {Key(std::string(kMaxKeySize, 'b'), 5), "long key"},
      {Key("\xFF\xFF", 6), "high"}};
  const auto table = BuildAndOpen(dir.File("1.sst"), entries);
  EXPECT_TRUE(Scan(*table) == entries);
  for (const auto& [key, value] : entries) {
    EXPECT_TRUE(Lookup(*table, ExtractUserKey(key)) == "=" + value);
  }
}

TEST(SSTableReaderTest, SnapshotsAndTombstones) {
  const TempDir dir;
  const auto table = BuildAndOpen(
      dir.File("1.sst"),
      {{Key("a", 10), "a10"},
       {Key("b", 40), "b40"},
       {Key("b", 30, kTypeDeletion), ""},
       {Key("b", 20), "b20"},
       {Key("c", 15, kTypeDeletion), ""},
       {Key("d", 1), ""}});
  EXPECT_EQ(Lookup(*table, "b"), "=b40");
  EXPECT_EQ(Lookup(*table, "b", ~SequenceNumber{0}), "=b40");
  EXPECT_EQ(Lookup(*table, "b", 39), "TOMBSTONE");
  EXPECT_EQ(Lookup(*table, "b", 30), "TOMBSTONE");
  EXPECT_EQ(Lookup(*table, "b", 29), "=b20");
  EXPECT_EQ(Lookup(*table, "b", 19), "ABSENT");
  EXPECT_EQ(Lookup(*table, "c"), "TOMBSTONE");
  EXPECT_EQ(Lookup(*table, "c", 14), "ABSENT");
  EXPECT_EQ(Lookup(*table, "d"), "=");  // Empty value, not a tombstone.
  std::string value;
  EXPECT_TRUE(
      table->Get("c", kMaxSequenceNumber, &value).IsNotFound());
}

TEST(SSTableReaderTest, VersionsSpanBlocks) {
  const TempDir dir;
  // Each version of "k" fills a block, so the versions span 50 of them.
  std::vector<Entry> entries = {{Key("a", 1), "va"}};
  for (SequenceNumber seq = 100; seq > 50; --seq) {
    const bool deleted = seq % 10 == 0;
    entries.emplace_back(
        Key("k", seq, deleted ? kTypeDeletion : kTypeValue),
        deleted ? "" : std::to_string(seq) + std::string(5000, 'x'));
  }
  entries.emplace_back(Key("z", 2), "vz");
  const auto table = BuildAndOpen(dir.File("1.sst"), entries);
  ASSERT_GT(table->num_data_blocks(), 40U);
  EXPECT_TRUE(Scan(*table) == entries);
  for (SequenceNumber snapshot = 51; snapshot <= 101; ++snapshot) {
    const SequenceNumber seq = std::min<SequenceNumber>(snapshot, 100);
    const std::uint64_t before = table->data_block_reads();
    EXPECT_TRUE(Lookup(*table, "k", snapshot) ==
                (seq % 10 == 0 ? "TOMBSTONE"
                               : "=" + std::to_string(seq) +
                                     std::string(5000, 'x')))
        << snapshot;
    EXPECT_EQ(table->data_block_reads(), before + 1);
  }
  EXPECT_EQ(Lookup(*table, "k", 50), "ABSENT");
  EXPECT_EQ(Lookup(*table, "a"), "=va");
  EXPECT_EQ(Lookup(*table, "z"), "=vz");
}

TEST(SSTableReaderTest, OneEntryPerBlockMatchesModel) {
  const TempDir dir;
  std::mt19937_64 rng(5);
  std::map<std::string, std::map<SequenceNumber, std::string>> model;
  for (SequenceNumber seq = 1; seq <= 600; ++seq) {
    model["k" + std::to_string(rng() % 100)][seq] =
        rng() % 4 == 0 ? "TOMBSTONE" : "=v" + std::to_string(seq);
  }
  std::vector<Entry> entries;
  for (const auto& [key, versions] : model) {
    for (auto v = versions.rbegin(); v != versions.rend(); ++v) {
      const bool deleted = v->second == "TOMBSTONE";
      entries.emplace_back(
          Key(key, v->first, deleted ? kTypeDeletion : kTypeValue),
          deleted ? "" : v->second.substr(1));
    }
  }
  SSTableBuilderOptions options;
  for (const std::size_t block_size : {1U, 64U, 4096U}) {
    options.block_size = block_size;
    const std::string path =
        dir.File(std::to_string(block_size) + ".sst");
    const auto table = BuildAndOpen(path, entries, options);
    EXPECT_EQ(Scan(*table), entries);
    for (int i = 0; i < 5000; ++i) {
      const std::string key = "k" + std::to_string(rng() % 110);
      const SequenceNumber snapshot = rng() % 602;
      std::string expected = "ABSENT";
      for (const auto& [seq, result] : model[key]) {
        if (seq <= snapshot) {
          expected = result;
        }
      }
      ASSERT_EQ(Lookup(*table, key, snapshot), expected)
          << key << "@" << snapshot;
    }
  }
}

TEST(SSTableReaderTest, BloomFilterSkipsDataBlocks) {
  const TempDir dir;
  const auto table = BuildAndOpen(dir.File("1.sst"), NumberedEntries(10000));
  EXPECT_EQ(table->data_block_reads(), 0U);  // Open reads no data blocks.
  std::size_t absent_with_no_read = 0;
  constexpr std::size_t kQueries = 5000;
  for (std::size_t i = 0; i < kQueries; ++i) {
    const std::uint64_t before = table->data_block_reads();
    EXPECT_EQ(Lookup(*table, NumberedKey(i * 2 + 1)), "ABSENT");
    absent_with_no_read += table->data_block_reads() == before ? 1U : 0U;
  }
  EXPECT_GT(absent_with_no_read, kQueries * 98 / 100);

  const std::uint64_t before = table->data_block_reads();
  for (std::size_t i = 0; i < 100; ++i) {
    Lookup(*table, NumberedKey(i * 2));
  }
  EXPECT_EQ(table->data_block_reads(), before + 100);
}

TEST(SSTableReaderTest, BloomFilterCanBeDisabled) {
  const TempDir dir;
  SSTableBuilderOptions options;
  options.bloom_bits_per_key = 0;
  const auto table =
      BuildAndOpen(dir.File("1.sst"), NumberedEntries(1000), options);
  for (std::size_t i = 0; i < 500; ++i) {
    EXPECT_EQ(Lookup(*table, NumberedKey(i * 2 + 1)), "ABSENT");
  }
  EXPECT_EQ(table->data_block_reads(), 500U);
  EXPECT_EQ(table->bloom_filter_skips(), 0U);
}

TEST(SSTableReaderTest, IteratorSeek) {
  const TempDir dir;
  const std::vector<Entry> entries = NumberedEntries(3000);
  const auto table = BuildAndOpen(dir.File("1.sst"), entries);
  const auto it = table->NewIterator();
  EXPECT_FALSE(it->Valid());
  for (std::size_t i = 0; i < entries.size(); ++i) {
    it->Seek(entries[i].first);  // Exact.
    ASSERT_TRUE(it->Valid());
    ASSERT_EQ(it->key(), entries[i].first);
    ASSERT_EQ(it->value(), entries[i].second);
    // Between keys, and for the last, past the end.
    it->Seek(Key(NumberedKey(i * 2 + 1), kMaxSequenceNumber));
    ASSERT_EQ(it->Valid(), i + 1 < entries.size());
    if (it->Valid()) {
      ASSERT_EQ(it->key(), entries[i + 1].first);
    }
  }
  EXPECT_TRUE(it->status().ok());

  it->Seek(Key("a", 1));  // Before the first.
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), entries[0].first);

  // A seek near a block end continues into the following blocks.
  it->Seek(entries[1500].first);
  std::vector<Entry> rest;
  for (; it->Valid(); it->Next()) {
    rest.emplace_back(it->key(), it->value());
  }
  EXPECT_EQ(rest, std::vector<Entry>(entries.begin() + 1500, entries.end()));

  it->Seek("short");
  EXPECT_FALSE(it->Valid());
  EXPECT_EQ(it->status().code(), StatusCode::kInvalidArgument);
  it->SeekToFirst();  // Clears the error.
  EXPECT_TRUE(it->Valid());
  EXPECT_TRUE(it->status().ok());
}

TEST(SSTableReaderTest, ConcurrentReaders) {
  const TempDir dir;
  const std::vector<Entry> entries = NumberedEntries(2000);
  const auto table = BuildAndOpen(dir.File("1.sst"), entries);
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  for (std::size_t t = 0; t < 4; ++t) {
    threads.emplace_back([&, t] {
      for (std::size_t i = t; i < entries.size(); i += 3) {
        std::string value;
        if (!table->Get(NumberedKey(i * 2), kMaxSequenceNumber, &value).ok() ||
            value != entries[i].second) {
          ++failures;
        }
      }
      std::size_t n = 0;
      const auto it = table->NewIterator();
      for (it->SeekToFirst(); it->Valid(); it->Next()) {
        ++n;
      }
      if (n != entries.size()) {
        ++failures;
      }
    });
  }
  for (std::thread& t : threads) {
    t.join();
  }
  EXPECT_EQ(failures, 0);
}

// ---- Corruption ----

void WriteAll(const std::string& path, std::string_view contents) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << contents;
  out.close();
  ASSERT_TRUE(out);
}

std::string FlipBit(std::string s, std::size_t bit) {
  s[bit / 8] = static_cast<char>(s[bit / 8] ^ (1 << (bit % 8)));
  return s;
}

class SSTableCorruptionTest : public ::testing::Test {
 protected:
  SSTableCorruptionTest() {
    entries_ = NumberedEntries(12);
    SSTableBuilderOptions options;
    options.block_size = 100;  // Several small blocks.
    BuildTable(dir_.File("good.sst"), entries_, options);
    file_ = ReadAll(dir_.File("good.sst"));
    footer_offset_ = file_.size() - kFooterSize;
    EXPECT_TRUE(Footer::Decode(file_.substr(footer_offset_), &footer_).ok());
    EXPECT_GE(OpenTable(dir_.File("good.sst"))->num_data_blocks(), 3U);
  }

  Status OpenBytes(std::string_view contents,
                   std::unique_ptr<SSTableReader>* reader) {
    WriteAll(dir_.File("bad.sst"), contents);
    return SSTableReader::Open(dir_.File("bad.sst"), reader);
  }

  void ExpectOpenCorruption(std::string_view contents) {
    std::unique_ptr<SSTableReader> reader;
    const Status s = OpenBytes(contents, &reader);
    EXPECT_TRUE(s.IsCorruption()) << s.ToString();
    EXPECT_EQ(reader, nullptr);
  }

  // Rebuilds the file with other data, filter and index contents, all with
  // valid checksums.
  static std::string Assemble(std::string data, std::string filter,
                              std::string index) {
    Footer footer;
    footer.filter = {data.size(), filter.size()};
    AppendBlockTrailer(&filter, filter);
    data += filter;
    footer.index = {data.size(), index.size()};
    AppendBlockTrailer(&index, index);
    data += index;
    return data + footer.Encode();
  }

  TempDir dir_;
  std::vector<Entry> entries_;
  std::string file_;
  std::size_t footer_offset_ = 0;
  Footer footer_;
};

TEST_F(SSTableCorruptionTest, MissingFileAndDirectoryAreIOErrors) {
  std::unique_ptr<SSTableReader> reader;
  EXPECT_TRUE(
      SSTableReader::Open(dir_.File("none.sst"), &reader).IsIOError());
  EXPECT_TRUE(SSTableReader::Open(dir_.File(""), &reader).IsIOError());
}

TEST_F(SSTableCorruptionTest, TruncationAtEveryByte) {
  for (std::size_t n = 0; n < file_.size(); ++n) {
    SCOPED_TRACE(n);
    ExpectOpenCorruption(file_.substr(0, n));
  }
}

TEST_F(SSTableCorruptionTest, MissingOrExtraLeadingAndTrailingBytes) {
  ExpectOpenCorruption(file_.substr(1));
  ExpectOpenCorruption("x" + file_);
  ExpectOpenCorruption(file_ + "x");
}

TEST_F(SSTableCorruptionTest, EveryBitFlipOutsideDataFailsOpen) {
  for (std::size_t bit = footer_.filter.offset * 8; bit < file_.size() * 8;
       ++bit) {
    SCOPED_TRACE(bit);
    ExpectOpenCorruption(FlipBit(file_, bit));
  }
}

TEST_F(SSTableCorruptionTest, EveryBitFlipInDataIsReportedByGetAndIterator) {
  for (std::size_t bit = 0; bit < footer_.filter.offset * 8; ++bit) {
    SCOPED_TRACE(bit);
    std::unique_ptr<SSTableReader> reader;
    ASSERT_TRUE(OpenBytes(FlipBit(file_, bit), &reader).ok());

    const auto it = reader->NewIterator();
    std::size_t n = 0;
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      ASSERT_EQ(it->key(), entries_[n].first);
      ++n;
    }
    EXPECT_TRUE(it->status().IsCorruption());
    EXPECT_LT(n, entries_.size());

    std::size_t corrupt = 0;
    for (const auto& [key, value] : entries_) {
      std::string found;
      bool tombstone = false;
      const Status s = reader->Get(ExtractUserKey(key), kMaxSequenceNumber,
                                   &found, &tombstone);
      if (s.ok()) {
        EXPECT_EQ(found, value);
      } else {
        EXPECT_TRUE(s.IsCorruption()) << s.ToString();
        ++corrupt;
      }
    }
    EXPECT_GT(corrupt, 0U);
    EXPECT_LT(corrupt, entries_.size());  // Other blocks still work.
  }
}

TEST_F(SSTableCorruptionTest, BadMagicAndVersion) {
  std::string bad = file_;
  bad.replace(bad.size() - 8, 8, "NOTMAGIC");
  ExpectOpenCorruption(bad);

  std::string head = file_.substr(footer_offset_, 32);
  PutFixed32(&head, 2);
  AppendBlockTrailer(&head, head);  // A valid masked CRC.
  PutFixed64(&head, kSSTableMagic);
  ExpectOpenCorruption(file_.substr(0, footer_offset_) + head);
}

TEST_F(SSTableCorruptionTest, FooterHandlesOutOfRange) {
  constexpr std::uint64_t kMax = ~std::uint64_t{0};
  const std::string body = file_.substr(0, footer_offset_);
  for (const std::uint64_t v :
       {std::uint64_t{0}, std::uint64_t{1}, std::uint64_t{file_.size()},
        std::uint64_t{1} << 40, kMax - 4, kMax - 3, kMax}) {
    SCOPED_TRACE(v);
    Footer f = footer_;
    f.filter.offset = v;
    ExpectOpenCorruption(body + f.Encode());
    f = footer_;
    f.filter.size = v;
    ExpectOpenCorruption(body + f.Encode());
    f = footer_;
    f.index.offset = v;
    ExpectOpenCorruption(body + f.Encode());
    f = footer_;
    f.index.size = v;
    ExpectOpenCorruption(body + f.Encode());
    f.filter = {v, v};
    f.index = {v, v};
    ExpectOpenCorruption(body + f.Encode());
  }
}

// Structural damage under valid checksums.
TEST_F(SSTableCorruptionTest, InconsistentBlocksWithValidChecksums) {
  std::string data;
  std::string entry_a;
  PutDataEntry(&entry_a, Key("a", 1), "va");
  data = entry_a;
  AppendBlockTrailer(&data, data);
  BloomFilterBuilder builder;
  builder.AddKey("a");
  const std::string filter = builder.Finish();
  const auto index = [](const std::string& key, std::uint64_t offset,
                        std::uint64_t size) {
    std::string result;
    PutIndexEntry(&result, key, {offset, size});
    return result;
  };
  const std::uint64_t size = entry_a.size();
  std::unique_ptr<SSTableReader> reader;
  ASSERT_TRUE(
      OpenBytes(Assemble(data, filter, index(Key("a", 1), 0, size)), &reader)
          .ok());
  EXPECT_EQ(Lookup(*reader, "a"), "=va");

  constexpr std::uint64_t kMax = ~std::uint64_t{0};
  const std::string good = index(Key("a", 1), 0, size);
  for (const std::string& bad_index :
       {""s, good + "x", good + good, good.substr(1),
        index(Key("a", 1), 1, size), index(Key("a", 1), 0, 0),
        index(Key("a", 1), 0, size - 1), index(Key("a", 1), 0, size + 1),
        index(Key("a", 1), 0, kMax), index(Key("a", 1), 0, kMax - 3),
        index(Key("a", 1), kMax, size), index("short", 0, size)}) {
    ExpectOpenCorruption(Assemble(data, filter, bad_index));
  }
  ExpectOpenCorruption(Assemble(data, "", good));
  ExpectOpenCorruption(Assemble(data, std::string(9, '\xFF'), good));

  // Two blocks whose index keys are out of order.
  const std::uint64_t second = size + kBlockTrailerSize;
  ExpectOpenCorruption(Assemble(
      data + data, filter,
      index(Key("b", 1), 0, size) + index(Key("a", 1), second, size)));

  // The index names a last key that the block lacks.
  ASSERT_TRUE(
      OpenBytes(Assemble(data, filter, index(Key("b", 1), 0, size)), &reader)
          .ok());
  std::string value;
  EXPECT_TRUE(
      reader->Get("a", kMaxSequenceNumber, &value).IsCorruption());

  // Garbage instead of entries.
  std::string garbage = "\xFF\xFF\xFF\xFF\xFF garbage";
  const std::uint64_t garbage_size = garbage.size();
  AppendBlockTrailer(&garbage, garbage);
  ASSERT_TRUE(OpenBytes(Assemble(garbage, filter,
                                 index(Key("a", 1), 0, garbage_size)),
                        &reader)
                  .ok());
  EXPECT_TRUE(
      reader->Get("a", kMaxSequenceNumber, &value).IsCorruption());
  const auto it = reader->NewIterator();
  it->SeekToFirst();
  EXPECT_FALSE(it->Valid());
  EXPECT_TRUE(it->status().IsCorruption());
}

TEST_F(SSTableCorruptionTest, FileTruncatedAfterOpen) {
  const std::string path = dir_.File("good.sst");
  const auto table = OpenTable(path);
  std::filesystem::resize_file(path, 10);
  std::string value;
  EXPECT_TRUE(table->Get(NumberedKey(0), kMaxSequenceNumber, &value)
                  .IsCorruption());
}

}  // namespace
}  // namespace lsm
