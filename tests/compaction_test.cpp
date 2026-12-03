#include "lsm/compaction.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "lsm/file_util.h"
#include "lsm/filename.h"
#include "lsm/internal_key.h"
#include "lsm/manifest.h"
#include "lsm/sstable.h"
#include "test_util.h"

namespace lsm {
namespace {

using Entry = std::pair<std::string, std::string>;  // Internal key, value.
using Entries = std::vector<Entry>;
using Numbers = std::vector<std::uint64_t>;

Entry Put(std::string_view user_key, SequenceNumber seq,
          std::string value = "v") {
  return {std::string(InternalKey(user_key, seq, kTypeValue).Encode()),
          std::move(value)};
}

Entry Del(std::string_view user_key, SequenceNumber seq) {
  return {std::string(InternalKey(user_key, seq, kTypeDeletion).Encode()), ""};
}

std::string NumberedKey(std::size_t i) {
  const std::string digits = std::to_string(i);
  return "key" + std::string(6 - digits.size(), '0') + digits;
}

Numbers NumbersOf(const Version::Files& files) {
  Numbers result;
  for (const FileMetaData& f : files) {
    result.push_back(f.file_number);
  }
  std::sort(result.begin(), result.end());
  return result;
}

// ---- Picker ----

class PickerTest : public ::testing::Test {
 protected:
  FileMetaData Meta(int level, std::uint64_t number, std::string_view lo,
                    std::string_view hi, std::uint64_t size = 100) {
    return {level, number, size, Put(lo, 9).first, Put(hi, 1).first};
  }

  static std::shared_ptr<const Version> MakeVersion(
      const std::vector<FileMetaData>& files) {
    VersionEdit edit;
    edit.added_files = files;
    auto version = std::make_shared<Version>();
    const Status s = Version().Apply(edit, version.get());
    EXPECT_TRUE(s.ok()) << s.ToString();
    return version;
  }

  CompactionOptions options_;
};

TEST_F(PickerTest, LevelBudgets) {
  EXPECT_EQ(MaxBytesForLevel(options_, 1), 16U << 20);
  EXPECT_EQ(MaxBytesForLevel(options_, 2), 160U << 20);
  EXPECT_EQ(MaxBytesForLevel(options_, 5), std::uint64_t{160000} << 20);
}

TEST_F(PickerTest, NothingToDo) {
  CompactionPicker picker(options_);
  EXPECT_FALSE(picker.Pick(MakeVersion({})));
  EXPECT_FALSE(picker.Pick(MakeVersion(
      {Meta(0, 1, "a", "z"), Meta(0, 2, "a", "z"), Meta(0, 3, "a", "z"),
       Meta(1, 4, "a", "z", 16U << 20),  // Exactly at its budget.
       Meta(6, 5, "a", "z", std::uint64_t{1} << 50)})));  // Never compacted.
}

TEST_F(PickerTest, L0TakesTransitiveOverlapsAndNextLevel) {
  CompactionPicker picker(options_);
  // 1-3 overlap only through 2; 4 is disjoint.
  const auto c = picker.Pick(MakeVersion(
      {Meta(0, 1, "a", "c"), Meta(0, 2, "c", "f"), Meta(0, 3, "e", "h"),
       Meta(0, 4, "x", "z"), Meta(1, 5, "a", "b"), Meta(1, 6, "g", "j"),
       Meta(1, 7, "k", "w"), Meta(1, 8, "x", "y")}));
  ASSERT_TRUE(c);
  EXPECT_EQ(c->level, 0);
  EXPECT_EQ(c->output_level(), 1);
  EXPECT_EQ(NumbersOf(c->inputs), (Numbers{1, 2, 3}));
  EXPECT_EQ(NumbersOf(c->next_inputs), (Numbers{5, 6}));
}

// The newer file must not be moved below the older one.
TEST_F(PickerTest, L0StartsFromOldest) {
  CompactionPicker picker(options_);
  const auto c = picker.Pick(
      MakeVersion({Meta(0, 1, "m", "n"), Meta(0, 2, "a", "b"),
                   Meta(0, 3, "x", "y"), Meta(0, 4, "n", "o")}));
  ASSERT_TRUE(c);
  EXPECT_EQ(NumbersOf(c->inputs), (Numbers{1, 4}));
}

TEST_F(PickerTest, OverBudgetLevelRotatesThroughFiles) {
  options_.l1_max_bytes = 250;
  CompactionPicker picker(options_);
  const auto version = MakeVersion(
      {Meta(1, 1, "a", "c"), Meta(1, 2, "d", "f"), Meta(1, 3, "g", "i"),
       Meta(2, 4, "a", "b"), Meta(2, 5, "c", "d"), Meta(2, 6, "e", "z")});
  Numbers picked;
  for (int i = 0; i < 4; ++i) {
    const auto c = picker.Pick(version);
    ASSERT_TRUE(c);
    EXPECT_EQ(c->level, 1);
    ASSERT_EQ(c->inputs.size(), 1U);
    picked.push_back(c->inputs[0].file_number);
    if (i == 0) {
      EXPECT_EQ(NumbersOf(c->next_inputs), (Numbers{4, 5}));
    }
  }
  EXPECT_EQ(picked, (Numbers{1, 2, 3, 1}));
}

TEST_F(PickerTest, PicksLevelFurthestOverLimit) {
  options_.l1_max_bytes = 100;
  CompactionPicker picker(options_);
  std::vector<FileMetaData> files = {
      Meta(0, 1, "a", "z"), Meta(0, 2, "a", "z"), Meta(0, 3, "a", "z"),
      Meta(0, 4, "a", "z"), Meta(1, 5, "a", "z", 150),
      Meta(2, 6, "a", "z", 3000)};
  EXPECT_EQ(picker.Pick(MakeVersion(files))->level, 2);
  files[5].file_size = 1000;
  EXPECT_EQ(picker.Pick(MakeVersion(files))->level, 1);
  files[4].file_size = 100;
  EXPECT_EQ(picker.Pick(MakeVersion(files))->level, 0);
}

// ---- Executor ----

class CompactionTest : public ::testing::Test {
 protected:
  CompactionTest() {
    const Status s = VersionSet::Create(dir_.path(), &versions_);
    EXPECT_TRUE(s.ok()) << s.ToString();
  }

  // Builds a table from entries in any order and makes it live.
  FileMetaData AddTable(int level, Entries entries) {
    std::sort(entries.begin(), entries.end(),
              [](const Entry& a, const Entry& b) {
                return InternalKeyComparator().Compare(a.first, b.first) < 0;
              });
    FileMetaData f;
    f.level = level;
    f.file_number = versions_->NewFileNumber();
    std::unique_ptr<SSTableBuilder> b;
    EXPECT_TRUE(SSTableBuilder::Create(Path(f), {}, &b).ok());
    for (const auto& [key, value] : entries) {
      EXPECT_TRUE(b->Add(key, value).ok());
    }
    EXPECT_TRUE(b->Finish().ok());
    f.file_size = b->file_size();
    f.smallest_key = b->smallest_key();
    f.largest_key = b->largest_key();
    VersionEdit edit;
    edit.added_files = {f};
    const Status s = versions_->LogAndApply(edit);
    EXPECT_TRUE(s.ok()) << s.ToString();
    return f;
  }

  std::string Path(const FileMetaData& f) const {
    return SSTableFileName(dir_.path(), f.file_number);
  }

  // Every file of `level`, and what it overlaps below.
  Compaction All(int level) const {
    Compaction c;
    c.level = level;
    c.version = versions_->current();
    c.inputs = c.version->files(level);
    c.next_inputs = c.version->Overlapping(level + 1, "", "\xFF\xFF\xFF");
    return c;
  }

  Status Compact(int level,
                 SequenceNumber min_snapshot = kMaxSequenceNumber) {
    stats_ = {};
    return RunCompaction(All(level), min_snapshot, options_, versions_.get(),
                         &stats_);
  }

  void CompactOk(int level,
                 SequenceNumber min_snapshot = kMaxSequenceNumber) {
    const Status s = Compact(level, min_snapshot);
    ASSERT_TRUE(s.ok()) << s.ToString();
    EXPECT_TRUE(versions_->current()->files(level).empty());
    ExpectDirectoryMatchesVersion();
  }

  Entries ReadTable(const FileMetaData& f) const {
    Entries result;
    std::unique_ptr<SSTableReader> table;
    EXPECT_TRUE(SSTableReader::Open(Path(f), &table).ok());
    const auto it = table->NewIterator();
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      result.emplace_back(it->key(), it->value());
    }
    EXPECT_TRUE(it->status().ok());
    EXPECT_EQ(result.front().first, f.smallest_key);
    EXPECT_EQ(result.back().first, f.largest_key);
    EXPECT_EQ(table->file_size(), f.file_size);
    return result;
  }

  Entries ReadLevel(int level) const {
    Entries result;
    for (const FileMetaData& f : versions_->current()->files(level)) {
      const Entries entries = ReadTable(f);
      result.insert(result.end(), entries.begin(), entries.end());
    }
    return result;
  }

  std::set<std::string> DirectoryListing() const {
    std::set<std::string> names;
    for (const auto& e : std::filesystem::directory_iterator(dir_.path())) {
      names.insert(e.path().filename().string());
    }
    return names;
  }

  // Tables on disk are exactly the live ones, with no temporary files.
  void ExpectDirectoryMatchesVersion() const {
    std::set<std::uint64_t> live;
    for (int level = 0; level < kNumLevels; ++level) {
      for (const FileMetaData& f : versions_->current()->files(level)) {
        live.insert(f.file_number);
      }
    }
    std::set<std::uint64_t> on_disk;
    for (const std::string& name : DirectoryListing()) {
      FileType type{};
      std::uint64_t number = 0;
      ASSERT_TRUE(ParseFileName(name, &type, &number)) << name;
      EXPECT_NE(type, FileType::kTemp) << name;
      if (type == FileType::kSSTable) {
        on_disk.insert(number);
      }
    }
    EXPECT_EQ(on_disk, live);
  }

  std::string ReadAll(const std::string& path) const {
    std::string contents;
    EXPECT_TRUE(ReadFile(path, &contents).ok());
    return contents;
  }

  void WriteAll(const std::string& path, std::string_view contents) const {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << contents;
    out.close();
    ASSERT_TRUE(out);
  }

  std::string ManifestPath() const {
    return ManifestFileName(dir_.path(), versions_->manifest_number());
  }

  test::TempDir dir_;
  std::unique_ptr<VersionSet> versions_;
  CompactionOptions options_;
  CompactionStats stats_;
};

TEST_F(CompactionTest, MergesOverlappingL0IntoL1) {
  AddTable(1, {Put("b", 1, "old b"), Put("y", 2, "y")});
  AddTable(0, {Put("a", 3, "a"), Put("c", 4, "c")});
  AddTable(0, {Put("b", 5, "new b"), Put("d", 6, "d")});
  CompactOk(0);
  EXPECT_EQ(ReadLevel(1), (Entries{Put("a", 3, "a"), Put("b", 5, "new b"),
                                   Put("c", 4, "c"), Put("d", 6, "d"),
                                   Put("y", 2, "y")}));
  EXPECT_EQ(stats_.entries_read, 6U);
  EXPECT_EQ(stats_.entries_written, 5U);
  EXPECT_EQ(stats_.output_files, 1U);
  EXPECT_EQ(stats_.bytes_written, versions_->current()->LevelBytes(1));
}

TEST_F(CompactionTest, ResultSurvivesRecovery) {
  AddTable(0, {Put("a", 1), Put("b", 2)});
  AddTable(0, {Put("b", 3), Put("c", 4)});
  CompactOk(0);
  const Entries before = ReadLevel(1);
  std::unique_ptr<VersionSet> recovered;
  ASSERT_TRUE(VersionSet::Recover(dir_.path(), &recovered).ok());
  versions_ = std::move(recovered);
  EXPECT_EQ(ReadLevel(1), before);
  EXPECT_TRUE(versions_->current()->files(0).empty());
}

TEST_F(CompactionTest, OverwritesCollapseToNewest) {
  AddTable(0, {Put("k", 1, "v1"), Put("k", 2, "v2")});
  AddTable(0, {Put("k", 3, "v3"), Put("k", 4, "v4")});
  CompactOk(0);
  EXPECT_EQ(ReadLevel(1), Entries{Put("k", 4, "v4")});
}

TEST_F(CompactionTest, KeepsVersionsNeededBySnapshots) {
  AddTable(0, {Put("k", 10, "v10"), Put("k", 20, "v20"), Put("k", 30, "v30"),
               Put("k", 40, "v40")});
  // A snapshot at 25 reads 20; newer snapshots read 30 and 40.
  CompactOk(0, 25);
  EXPECT_EQ(ReadLevel(1), (Entries{Put("k", 40, "v40"), Put("k", 30, "v30"),
                                   Put("k", 20, "v20")}));
  CompactOk(1, 30);
  EXPECT_EQ(ReadLevel(2), (Entries{Put("k", 40, "v40"), Put("k", 30, "v30")}));
  CompactOk(2, 5);  // Older than everything: nothing may be dropped.
  EXPECT_EQ(ReadLevel(3), (Entries{Put("k", 40, "v40"), Put("k", 30, "v30")}));
}

TEST_F(CompactionTest, TombstoneKeptWhileLowerLevelOverlaps) {
  AddTable(2, {Put("k", 1, "old")});
  AddTable(1, {Put("k", 5, "newer")});
  AddTable(0, {Del("k", 10)});
  CompactOk(0);
  EXPECT_EQ(ReadLevel(1), Entries{Del("k", 10)});
  EXPECT_EQ(ReadLevel(2), Entries{Put("k", 1, "old")});
  // Reaching the old version, both go. No output file remains.
  CompactOk(1);
  EXPECT_TRUE(ReadLevel(2).empty());
  EXPECT_EQ(stats_.output_files, 0U);
}

TEST_F(CompactionTest, TombstoneKeptForOverlapFarBelow) {
  AddTable(6, {Put("a", 1), Put("z", 2)});  // Range covers "k".
  AddTable(0, {Del("k", 10), Del("zz", 11)});
  CompactOk(0);
  EXPECT_EQ(ReadLevel(1), Entries{Del("k", 10)});  // "zz" is outside.
}

TEST_F(CompactionTest, TombstoneDroppedWithoutLowerOverlap) {
  AddTable(2, {Put("x", 1)});
  AddTable(1, {Put("k", 5, "old")});
  AddTable(0, {Del("k", 10), Put("m", 11)});
  CompactOk(0);
  EXPECT_EQ(ReadLevel(1), Entries{Put("m", 11)});
}

TEST_F(CompactionTest, TombstoneDroppedIntoBottomLevel) {
  AddTable(6, {Put("k", 1, "old"), Put("m", 2)});
  AddTable(5, {Del("k", 10)});
  CompactOk(5);
  EXPECT_EQ(ReadLevel(6), Entries{Put("m", 2)});
}

TEST_F(CompactionTest, TombstoneNewerThanSnapshotIsKept) {
  AddTable(0, {Put("k", 5, "old"), Del("k", 10)});
  CompactOk(0, 7);  // A snapshot at 7 reads "old".
  EXPECT_EQ(ReadLevel(1), (Entries{Del("k", 10), Put("k", 5, "old")}));
  CompactOk(1, 10);
  EXPECT_TRUE(ReadLevel(2).empty());
}

TEST_F(CompactionTest, PutOverTombstoneIsKept) {
  AddTable(0, {Put("k", 1, "v1"), Del("k", 2), Put("k", 3, "v3")});
  CompactOk(0);
  EXPECT_EQ(ReadLevel(1), Entries{Put("k", 3, "v3")});
}

TEST_F(CompactionTest, SplitsOutputsAtTargetSize) {
  options_.target_file_size = 8 << 10;
  Entries expected;
  Entries odd;
  for (std::size_t i = 0; i < 1000; ++i) {
    expected.push_back(Put(NumberedKey(i), i + 1, std::string(90, 'v')));
    if (i % 2 == 1) {
      odd.push_back(expected.back());
    }
  }
  AddTable(0, expected);
  for (Entry& e : odd) {
    e = Put(ExtractUserKey(e.first), 5000, std::string(90, 'w'));
  }
  AddTable(0, odd);
  for (std::size_t i = 1; i < expected.size(); i += 2) {
    expected[i] = odd[i / 2];
  }
  CompactOk(0);
  EXPECT_EQ(ReadLevel(1), expected);
  const auto version = versions_->current();
  const Version::Files& files = version->files(1);
  EXPECT_GT(files.size(), 10U);
  for (std::size_t i = 0; i + 1 < files.size(); ++i) {
    EXPECT_GE(files[i].file_size, 8U << 10);
    EXPECT_LT(files[i].file_size, 16U << 10);
    EXPECT_LT(files[i].largest_user_key(), files[i + 1].smallest_user_key());
  }
}

TEST_F(CompactionTest, NeverSplitsVersionsOfOneKey) {
  options_.target_file_size = 4 << 10;
  Entries entries;
  for (SequenceNumber seq = 1; seq <= 300; ++seq) {
    entries.push_back(Put("hot", seq, std::string(200, 'v')));
  }
  entries.push_back(Put("aaa", 1));
  entries.push_back(Put("zzz", 1));
  AddTable(0, entries);
  CompactOk(0, 0);  // Every version is kept.
  EXPECT_EQ(ReadLevel(1).size(), entries.size());
  EXPECT_EQ(versions_->current()->files(1).size(), 2U);
}

TEST_F(CompactionTest, RemoveInputHookReplacesUnlink) {
  const FileMetaData a = AddTable(0, {Put("a", 1)});
  const FileMetaData b = AddTable(1, {Put("a", 0)});
  Numbers removed;
  ASSERT_TRUE(RunCompaction(All(0), kMaxSequenceNumber, options_,
                            versions_.get(), nullptr,
                            [&](const FileMetaData& f) {
                              // Called only after the commit.
                              EXPECT_EQ(
                                  versions_->current()->files(1).size(), 1U);
                              EXPECT_TRUE(
                                  versions_->current()->files(0).empty());
                              removed.push_back(f.file_number);
                            })
                  .ok());
  EXPECT_EQ(removed, (Numbers{a.file_number, b.file_number}));
  EXPECT_TRUE(std::filesystem::exists(Path(a)));
}

// ---- Faults ----

TEST_F(CompactionTest, EveryCorruptInputAbortsCleanly) {
  options_.target_file_size = 4 << 10;  // Some outputs finish before the error.
  std::vector<FileMetaData> tables;
  for (std::size_t t = 0; t < 2; ++t) {
    Entries entries;
    for (std::size_t i = 0; i < 400; ++i) {
      entries.push_back(Put(NumberedKey(i), t * 1000 + i + 1,
                            std::string(50, 'v')));
    }
    tables.push_back(AddTable(static_cast<int>(1 - t), entries));
  }
  const auto version = versions_->current();
  const std::string manifest = ReadAll(ManifestPath());
  const std::set<std::string> listing = DirectoryListing();
  for (const FileMetaData& f : tables) {
    const std::string good = ReadAll(Path(f));
    // Early data, late data, filter or index, and footer.
    for (const std::size_t pos :
         {std::size_t{50}, good.size() - 2000, good.size() - 100,
          good.size() - 20}) {
      SCOPED_TRACE(pos);
      std::string bad = good;
      bad[pos] = static_cast<char>(bad[pos] ^ 1);
      WriteAll(Path(f), bad);
      const Status s = Compact(0);
      EXPECT_TRUE(s.IsCorruption()) << s.ToString();
      EXPECT_EQ(versions_->current(), version);
      EXPECT_EQ(ReadAll(ManifestPath()), manifest);
      EXPECT_EQ(DirectoryListing(), listing);
      EXPECT_EQ(ReadAll(Path(f)), bad);
    }
    WriteAll(Path(f), good);
  }
  CompactOk(0);  // Repaired, it succeeds.
}

TEST_F(CompactionTest, MissingInputAbortsCleanly) {
  AddTable(0, {Put("a", 1)});
  const FileMetaData gone = AddTable(0, {Put("a", 2)});
  std::filesystem::remove(Path(gone));
  const std::set<std::string> listing = DirectoryListing();
  EXPECT_TRUE(Compact(0).IsIOError());
  EXPECT_EQ(DirectoryListing(), listing);
  EXPECT_EQ(versions_->current()->files(0).size(), 2U);
}

TEST_F(CompactionTest, OutputWriteFailureAbortsCleanly) {
  Entries entries;
  for (std::size_t i = 0; i < 1000; ++i) {
    entries.push_back(Put(NumberedKey(i), i + 1, std::string(100, 'v')));
  }
  AddTable(0, entries);
  const std::set<std::string> listing = DirectoryListing();
  {
    const test::ScopedFileSizeLimit limit(20000);
    EXPECT_TRUE(Compact(0).IsIOError());
  }
  EXPECT_EQ(DirectoryListing(), listing);
  CompactOk(0);
  EXPECT_EQ(ReadLevel(1), entries);
}

// The edit may or may not be durable, so nothing may be deleted.
TEST_F(CompactionTest, FailedCommitKeepsInputsAndOutputs) {
  AddTable(0, {Put("a", 1), Put("b", 2)});
  AddTable(0, {Put("b", 3), Put("c", 4)});
  // Grow the MANIFEST past the tables, so that the limit hits only it.
  while (std::filesystem::file_size(ManifestPath()) < 8192) {
    VersionEdit edit;
    edit.last_sequence = 100;
    ASSERT_TRUE(versions_->LogAndApply(edit).ok());
  }
  const std::set<std::string> before = DirectoryListing();
  {
    const test::ScopedFileSizeLimit limit(
        std::filesystem::file_size(ManifestPath()) + 10);
    EXPECT_TRUE(Compact(0).IsIOError());
  }
  EXPECT_EQ(versions_->current()->files(0).size(), 2U);
  EXPECT_EQ(DirectoryListing().size(), before.size() + 1);
  // Recovery drops the torn edit and still finds both inputs.
  ASSERT_TRUE(VersionSet::Recover(dir_.path(), &versions_).ok());
  EXPECT_EQ(ReadLevel(0).size(), 4U);
  EXPECT_TRUE(versions_->current()->files(1).empty());
}

// ---- Model ----

// Random writes, flushes and compactions, checked against every snapshot that
// must stay readable.
TEST_F(CompactionTest, RandomWorkloadMatchesModel) {
  std::mt19937_64 rng(42);
  options_.target_file_size = 1 << 10;
  options_.l1_max_bytes = 2 << 10;
  options_.level_multiplier = 2;
  options_.table.block_size = 256;
  CompactionPicker picker(options_);
  std::map<std::string, std::map<SequenceNumber, std::string>> model;
  SequenceNumber seq = 0;
  SequenceNumber min_snapshot = 0;
  std::size_t compactions = 0;
  int deepest = 0;

  for (int round = 0; round < 120; ++round) {
    Entries entries;
    for (int i = 0; i < 40; ++i) {
      const std::string key = NumberedKey(rng() % 300);
      ++seq;
      if (rng() % 3 == 0) {
        entries.push_back(Del(key, seq));
        model[key][seq] = "";
      } else {
        const std::string value =
            "v" + std::to_string(seq) + std::string(rng() % 40, 'x');
        entries.push_back(Put(key, seq, value));
        model[key][seq] = value;
      }
    }
    AddTable(0, entries);
    // Snapshots are released in order, up to 100 writes behind.
    min_snapshot = std::max(min_snapshot, seq - std::min(seq, rng() % 100));
    while (auto c = picker.Pick(versions_->current())) {
      const Status s =
          RunCompaction(*c, min_snapshot, options_, versions_.get());
      ASSERT_TRUE(s.ok()) << s.ToString();
      deepest = std::max(deepest, c->output_level());
      ++compactions;
    }
    ExpectDirectoryMatchesVersion();

    if (round % 10 != 9) {
      continue;
    }
    // Search like the DB will: L0 newest first, then each level.
    const auto version = versions_->current();
    std::vector<std::unique_ptr<SSTableReader>> tables;
    for (int level = 0; level < kNumLevels; ++level) {
      for (const FileMetaData& f : version->files(level)) {
        ASSERT_TRUE(
            SSTableReader::Open(Path(f), &tables.emplace_back()).ok());
      }
    }
    for (int i = 0; i < 500; ++i) {
      const std::string key = NumberedKey(rng() % 300);
      const SequenceNumber snapshot =
          min_snapshot + rng() % (seq - min_snapshot + 1);
      std::string expected;
      for (const auto& [s, value] : model[key]) {
        if (s <= snapshot) {
          expected = value;
        }
      }
      std::string actual;
      for (const auto& table : tables) {
        bool tombstone = false;
        const Status s = table->Get(key, snapshot, &actual, &tombstone);
        ASSERT_TRUE(s.ok() || s.IsNotFound()) << s.ToString();
        if (s.ok() || tombstone) {
          break;
        }
      }
      ASSERT_EQ(actual, expected) << key << "@" << snapshot;
    }
  }
  EXPECT_GT(compactions, 50U);
  EXPECT_GE(deepest, 3);
}

}  // namespace
}  // namespace lsm
