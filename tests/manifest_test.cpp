#include "lsm/manifest.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "lsm/file_util.h"
#include "lsm/filename.h"
#include "lsm/internal_key.h"
#include "lsm/log_record.h"
#include "test_util.h"

namespace lsm {
namespace {

using test::TempDir;

std::string Key(std::string_view user_key, SequenceNumber seq) {
  return std::string(InternalKey(user_key, seq, kTypeValue).Encode());
}

FileMetaData Meta(int level, std::uint64_t number, std::string_view smallest,
                  std::string_view largest) {
  return {level, number, 100 + number, Key(smallest, 9), Key(largest, 1)};
}

void WriteAll(const std::string& path, std::string_view contents) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << contents;
  out.close();
  ASSERT_TRUE(out);
}

std::string ReadAll(const std::string& path) {
  std::string contents;
  const Status s = ReadFile(path, &contents);
  EXPECT_TRUE(s.ok()) << s.ToString();
  return contents;
}

std::string FlipBit(std::string s, std::size_t bit) {
  s[bit / 8] = static_cast<char>(s[bit / 8] ^ (1 << (bit % 8)));
  return s;
}

// ---- File names ----

TEST(FileNameTest, RoundTrip) {
  struct Case {
    std::string path;
    FileType type;
    std::uint64_t number;
  };
  for (const Case& c :
       {Case{SSTableFileName("d", 7), FileType::kSSTable, 7},
        Case{WALFileName("d", 1234567), FileType::kWAL, 1234567},
        Case{ManifestFileName("d", 0), FileType::kManifest, 0},
        Case{CurrentFileName("d"), FileType::kCurrent, 0},
        Case{LockFileName("d"), FileType::kLock, 0},
        Case{TempFileName(SSTableFileName("d", 7)), FileType::kTemp, 0}}) {
    FileType type{};
    std::uint64_t number = 99;
    ASSERT_TRUE(ParseFileName(c.path.substr(2), &type, &number)) << c.path;
    EXPECT_EQ(type, c.type);
    EXPECT_EQ(number, c.number);
  }
  EXPECT_EQ(SSTableFileName("d", 7), "d/000007.sst");
  EXPECT_EQ(ManifestFileName("d", 12), "d/MANIFEST-000012");
}

TEST(FileNameTest, RejectsOtherNames) {
  FileType type{};
  std::uint64_t number = 0;
  for (const char* name :
       {"", ".sst", "x.sst", "-1.sst", "1x.sst", "1.sstx", "MANIFEST-",
        "MANIFEST-x", "MANIFEST", "CURRENT2", "1", " 1.wal",
        "99999999999999999999999.sst"}) {
    EXPECT_FALSE(ParseFileName(name, &type, &number)) << name;
  }
}

// ---- VersionEdit ----

VersionEdit FullEdit() {
  VersionEdit edit;
  edit.log_number = 3;
  edit.next_file_number = std::uint64_t{1} << 40;
  edit.last_sequence = kMaxSequenceNumber;
  edit.deleted_files = {{0, 1}, {6, 300}};
  edit.added_files = {Meta(0, 5, "a", "m"),
                      Meta(6, 7, std::string("b\0", 2), "\xFF")};
  return edit;
}

TEST(VersionEditTest, RoundTrip) {
  for (const VersionEdit& edit : {VersionEdit(), FullEdit()}) {
    VersionEdit decoded;
    ASSERT_TRUE(VersionEdit::Decode(edit.Encode(), &decoded));
    EXPECT_EQ(decoded, edit);
  }
}

TEST(VersionEditTest, RejectsMalformed) {
  VersionEdit decoded;
  const auto rejected = [&](std::string_view bytes) {
    return !VersionEdit::Decode(bytes, &decoded);
  };
  EXPECT_TRUE(rejected("\x06"));          // Unknown tag.
  EXPECT_TRUE(rejected("\x01"));          // No body.
  EXPECT_TRUE(rejected("\x01\x05\x01\x05"));  // Repeated.
  EXPECT_TRUE(rejected("\x04\x07\x01"));  // Level 7.
  VersionEdit edit;
  edit.added_files = {Meta(0, 5, "a", "m")};
  edit.added_files[0].smallest_key = "short";
  EXPECT_TRUE(rejected(edit.Encode()));
  // A cut is either rejected or falls between fields.
  const std::string full = FullEdit().Encode();
  for (std::size_t n = 0; n < full.size(); ++n) {
    if (VersionEdit::Decode(full.substr(0, n), &decoded)) {
      EXPECT_EQ(decoded.Encode(), full.substr(0, n));
    }
  }
}

// ---- Version ----

TEST(VersionTest, SortsLevelsAndFindsOverlaps) {
  VersionEdit edit;
  edit.added_files = {Meta(0, 1, "a", "m"), Meta(0, 3, "c", "d"),
                      Meta(0, 2, "x", "z"), Meta(1, 5, "m", "p"),
                      Meta(1, 4, "a", "f"), Meta(1, 6, "q", "q")};
  Version v;
  ASSERT_TRUE(Version().Apply(edit, &v).ok());
  const auto numbers = [](const Version::Files& files) {
    std::vector<std::uint64_t> result;
    for (const FileMetaData& f : files) {
      result.push_back(f.file_number);
    }
    return result;
  };
  using Numbers = std::vector<std::uint64_t>;
  EXPECT_EQ(numbers(v.files(0)), (Numbers{3, 2, 1}));  // Newest first.
  EXPECT_EQ(numbers(v.files(1)), (Numbers{4, 5, 6}));  // By key.
  EXPECT_EQ(v.LevelBytes(1), 104U + 105U + 106U);
  EXPECT_EQ(numbers(v.Overlapping(1, "f", "m")), (Numbers{4, 5}));
  EXPECT_EQ(numbers(v.Overlapping(1, "g", "l")), Numbers{});
  EXPECT_EQ(numbers(v.Overlapping(0, "n", "z")), Numbers{2});
  EXPECT_TRUE(v.AnyFileCovers(1, "q"));
  EXPECT_FALSE(v.AnyFileCovers(1, "r"));
  EXPECT_FALSE(v.AnyFileCovers(2, "a"));
}

TEST(VersionTest, RejectsBadEdits) {
  Version base;
  VersionEdit setup;
  setup.added_files = {Meta(0, 1, "a", "m"), Meta(1, 2, "a", "m")};
  ASSERT_TRUE(Version().Apply(setup, &base).ok());
  const auto rejected = [&](const VersionEdit& edit) {
    Version result;
    const Status s = base.Apply(edit, &result);
    return s.code() == StatusCode::kInvalidArgument &&
           result.files(0).empty();
  };
  const auto add = [](const FileMetaData& f) {
    VersionEdit edit;
    edit.added_files = {f};
    return edit;
  };
  EXPECT_TRUE(rejected(add(Meta(1, 3, "m", "z"))));  // Shares a user key.
  EXPECT_FALSE(rejected(add(Meta(1, 3, "n", "z"))));
  EXPECT_FALSE(rejected(add(Meta(0, 3, "a", "z"))));  // L0 may overlap.
  EXPECT_TRUE(rejected(add(Meta(2, 1, "a", "b"))));   // Number in use.
  EXPECT_TRUE(rejected(add(Meta(0, 3, "z", "a"))));
  EXPECT_TRUE(rejected(add(Meta(7, 3, "a", "b"))));
  EXPECT_TRUE(rejected(add(Meta(-1, 3, "a", "b"))));
  VersionEdit remove;
  remove.deleted_files = {{0, 2}};  // Live, but in another level.
  EXPECT_TRUE(rejected(remove));
  VersionEdit move;  // Deletions apply first.
  move.deleted_files = {{1, 2}};
  move.added_files = {Meta(2, 2, "a", "m")};
  EXPECT_FALSE(rejected(move));
}

// ---- VersionSet ----

class VersionSetTest : public ::testing::Test {
 protected:
  std::unique_ptr<VersionSet> Create() {
    std::unique_ptr<VersionSet> set;
    const Status s = VersionSet::Create(dir_.path(), &set);
    EXPECT_TRUE(s.ok()) << s.ToString();
    return set;
  }

  Status TryRecover(std::unique_ptr<VersionSet>* set) {
    return VersionSet::Recover(dir_.path(), set);
  }

  std::unique_ptr<VersionSet> Recover() {
    std::unique_ptr<VersionSet> set;
    const Status s = TryRecover(&set);
    EXPECT_TRUE(s.ok()) << s.ToString();
    return set;
  }

  void ExpectCorrupt() {
    std::unique_ptr<VersionSet> set;
    const Status s = TryRecover(&set);
    EXPECT_TRUE(s.IsCorruption()) << s.ToString();
    EXPECT_EQ(set, nullptr);
  }

  // A live file needs a table of the right size on disk.
  FileMetaData AddFile(VersionSet* set, int level, std::string_view smallest,
                       std::string_view largest) {
    const FileMetaData meta =
        Meta(level, set->NewFileNumber(), smallest, largest);
    WriteAll(SSTableFileName(dir_.path(), meta.file_number),
             std::string(meta.file_size, 'x'));
    return meta;
  }

  static void ExpectSameState(const VersionSet& a, const VersionSet& b) {
    for (int level = 0; level < kNumLevels; ++level) {
      EXPECT_EQ(a.current()->files(level), b.current()->files(level)) << level;
    }
    EXPECT_EQ(a.last_sequence(), b.last_sequence());
    EXPECT_EQ(a.log_number(), b.log_number());
  }

  std::string ManifestPath(const VersionSet& set) const {
    return ManifestFileName(dir_.path(), set.manifest_number());
  }

  // Three edits after the snapshot. Returns the offset at which each ends.
  std::vector<std::size_t> WriteThreeEdits(VersionSet* set) {
    std::vector<std::size_t> ends;
    const std::string path = ManifestPath(*set);
    ends.push_back(std::filesystem::file_size(path));
    for (const char* key : {"a", "b", "c"}) {
      VersionEdit edit;
      edit.added_files = {AddFile(set, 1, key, key)};
      edit.last_sequence = set->last_sequence() + 10;
      EXPECT_TRUE(set->LogAndApply(edit).ok());
      ends.push_back(std::filesystem::file_size(path));
    }
    return ends;
  }

  TempDir dir_;
};

TEST_F(VersionSetTest, CreateThenRecoverEmpty) {
  auto set = Create();
  EXPECT_EQ(ReadAll(CurrentFileName(dir_.path())),
            "MANIFEST-000001\n");
  EXPECT_EQ(set->next_file_number(), 2U);
  const auto recovered = Recover();
  ExpectSameState(*set, *recovered);
  EXPECT_EQ(recovered->last_sequence(), 0U);
  EXPECT_FALSE(
      std::filesystem::exists(TempFileName(CurrentFileName(dir_.path()))));
}

TEST_F(VersionSetTest, CreateRefusesExistingDatabase) {
  Create();
  std::unique_ptr<VersionSet> set;
  EXPECT_EQ(VersionSet::Create(dir_.path(), &set).code(),
            StatusCode::kInvalidArgument);
}

TEST_F(VersionSetTest, CreateRefusesOrphanedData) {
  std::unique_ptr<VersionSet> set;
  WriteAll(dir_.File("000005.sst"), "x");
  EXPECT_TRUE(VersionSet::Create(dir_.path(), &set).IsCorruption());
  std::filesystem::remove(dir_.File("000005.sst"));
  WriteAll(dir_.File("000005.wal"), "x");
  EXPECT_TRUE(VersionSet::Create(dir_.path(), &set).IsCorruption());
  // What a crash during creation can leave is accepted.
  WriteAll(dir_.File("000005.wal"), "");
  WriteAll(dir_.File("MANIFEST-000004"), "torn");
  WriteAll(dir_.File("CURRENT.tmp"), "torn");
  ASSERT_TRUE(VersionSet::Create(dir_.path(), &set).ok());
  EXPECT_EQ(set->manifest_number(), 6U);
}

TEST_F(VersionSetTest, MissingDirectoryIsAnError) {
  std::unique_ptr<VersionSet> set;
  EXPECT_TRUE(VersionSet::Create(dir_.File("none"), &set).IsIOError());
}

TEST_F(VersionSetTest, RecoversExactStateAfterManyEdits) {
  auto set = Create();
  VersionEdit first;
  first.added_files = {AddFile(set.get(), 0, "a", "m"),
                       AddFile(set.get(), 0, "b", "z"),
                       AddFile(set.get(), 2, "a", "c"),
                       AddFile(set.get(), 2, "d", "f")};
  first.last_sequence = 100;
  ASSERT_TRUE(set->LogAndApply(first).ok());

  VersionEdit second;  // Like a compaction.
  second.deleted_files = {{0, first.added_files[0].file_number},
                          {2, first.added_files[2].file_number}};
  second.added_files = {AddFile(set.get(), 1, "a", "k"),
                        AddFile(set.get(), 1, "l", "z")};
  ASSERT_TRUE(set->LogAndApply(second).ok());

  VersionEdit third;
  third.last_sequence = 250;
  third.log_number = set->NewFileNumber();
  ASSERT_TRUE(set->LogAndApply(third).ok());
  const std::uint64_t next = set->next_file_number();

  auto recovered = Recover();
  ExpectSameState(*set, *recovered);
  EXPECT_EQ(recovered->current()->files(0),
            Version::Files{first.added_files[1]});
  EXPECT_EQ(recovered->current()->files(1), second.added_files);
  EXPECT_EQ(recovered->current()->files(2),
            Version::Files{first.added_files[3]});
  EXPECT_EQ(recovered->last_sequence(), 250U);
  EXPECT_EQ(recovered->log_number(), *third.log_number);
  // The new MANIFEST takes the next number.
  EXPECT_EQ(recovered->manifest_number(), next);
  EXPECT_EQ(recovered->next_file_number(), next + 1);

  // The new MANIFEST accepts edits and can be recovered in turn.
  VersionEdit fourth;
  fourth.added_files = {AddFile(recovered.get(), 6, "a", "b")};
  ASSERT_TRUE(recovered->LogAndApply(fourth).ok());
  ExpectSameState(*recovered, *Recover());
}

TEST_F(VersionSetTest, OldVersionsStayUsable) {
  const auto set = Create();
  const auto before = set->current();
  VersionEdit edit;
  edit.added_files = {AddFile(set.get(), 0, "a", "b")};
  ASSERT_TRUE(set->LogAndApply(edit).ok());
  EXPECT_TRUE(before->files(0).empty());
  EXPECT_EQ(set->current()->files(0).size(), 1U);
}

TEST_F(VersionSetTest, FileNumbersOnDiskAreNotReused) {
  auto set = Create();
  WriteAll(dir_.File("000050.sst"), "orphan");
  WriteAll(dir_.File("000060.sst.tmp"), "orphan");
  WriteAll(dir_.File("notes.txt"), "ignored");
  EXPECT_EQ(Recover()->manifest_number(), 61U);
  WriteAll(dir_.File("18446744073709551615.sst"), "");
  ExpectCorrupt();
}

TEST_F(VersionSetTest, RejectsBadEditsWithoutLatching) {
  const auto set = Create();
  const std::string before = ReadAll(ManifestPath(*set));
  const auto rejected = [&](const VersionEdit& edit) {
    return set->LogAndApply(edit).code() == StatusCode::kInvalidArgument;
  };
  VersionEdit edit;
  edit.added_files = {Meta(0, 1000, "a", "b")};  // Never allocated.
  EXPECT_TRUE(rejected(edit));
  edit.added_files = {Meta(0, 0, "a", "b")};
  EXPECT_TRUE(rejected(edit));
  edit = {};
  edit.deleted_files = {{0, 1}};
  EXPECT_TRUE(rejected(edit));
  edit = {};
  edit.next_file_number = 1;
  EXPECT_TRUE(rejected(edit));
  edit = {};
  edit.log_number = 1000;
  EXPECT_TRUE(rejected(edit));
  edit = {};
  edit.last_sequence = kMaxSequenceNumber + 1;
  EXPECT_TRUE(rejected(edit));
  EXPECT_EQ(ReadAll(ManifestPath(*set)), before);

  edit = {};
  edit.last_sequence = 10;
  EXPECT_TRUE(set->LogAndApply(edit).ok());
  edit.last_sequence = 9;
  EXPECT_TRUE(rejected(edit));
  EXPECT_EQ(set->last_sequence(), 10U);
}

TEST_F(VersionSetTest, MissingOrMalformedCurrent) {
  ExpectCorrupt();  // Nothing there at all.
  Create();
  const std::string path = CurrentFileName(dir_.path());
  const std::string good = ReadAll(path);
  for (const char* bad : {"", "\n", "MANIFEST-000001", "MANIFEST-x\n",
                          "000001.sst\n", "../MANIFEST-000001\n",
                          "MANIFEST-000001\n\n", "MANIFEST-000099\n"}) {
    SCOPED_TRACE(bad);
    WriteAll(path, bad);
    ExpectCorrupt();
  }
  WriteAll(path, good);
  Recover();
  std::filesystem::remove(path);
  ExpectCorrupt();
}

TEST_F(VersionSetTest, MissingOrResizedTable) {
  const auto set = Create();
  VersionEdit edit;
  edit.added_files = {AddFile(set.get(), 1, "a", "b")};
  ASSERT_TRUE(set->LogAndApply(edit).ok());
  const std::string path =
      SSTableFileName(dir_.path(), edit.added_files[0].file_number);
  const std::string good = ReadAll(path);
  WriteAll(path, good + "x");
  ExpectCorrupt();
  std::filesystem::remove(path);
  ExpectCorrupt();
  WriteAll(path, good);
  Recover();
}

// Recovery starts a new MANIFEST, so each case restores CURRENT.
TEST_F(VersionSetTest, TruncationAtEveryByte) {
  const auto set = Create();
  const std::vector<std::size_t> ends = WriteThreeEdits(set.get());
  const std::string path = ManifestPath(*set);
  const std::string good = ReadAll(path);
  const std::string current = ReadAll(CurrentFileName(dir_.path()));
  for (std::size_t n = 0; n < good.size(); ++n) {
    SCOPED_TRACE(n);
    WriteAll(CurrentFileName(dir_.path()), current);
    WriteAll(path, good.substr(0, n));
    if (n < ends[0]) {
      ExpectCorrupt();  // The snapshot itself is damaged.
      continue;
    }
    std::size_t edits = 0;
    while (edits + 1 < ends.size() && ends[edits + 1] <= n) {
      ++edits;
    }
    const auto recovered = Recover();
    EXPECT_EQ(recovered->current()->files(1).size(), edits);
    EXPECT_EQ(recovered->last_sequence(), edits * 10);
  }
}

TEST_F(VersionSetTest, EveryBitFlip) {
  const auto set = Create();
  const std::vector<std::size_t> ends = WriteThreeEdits(set.get());
  const std::string path = ManifestPath(*set);
  const std::string good = ReadAll(path);
  const std::string current = ReadAll(CurrentFileName(dir_.path()));
  for (std::size_t bit = 0; bit < good.size() * 8; ++bit) {
    SCOPED_TRACE(bit);
    WriteAll(CurrentFileName(dir_.path()), current);
    WriteAll(path, FlipBit(good, bit));
    if (bit < ends[2] * 8) {
      ExpectCorrupt();
    } else {
      // The last edit cannot be told apart from a torn one.
      EXPECT_EQ(Recover()->current()->files(1).size(), 2U);
    }
  }
}

TEST_F(VersionSetTest, ValidRecordWithImpossibleEditIsCorruption) {
  const auto set = Create();
  const std::string path = ManifestPath(*set);
  const std::string good = ReadAll(path);
  VersionEdit edit;
  edit.next_file_number = 100;
  edit.added_files = {Meta(1, 10, "a", "m"), Meta(1, 11, "m", "z")};
  std::string bad = good;  // Overlapping L1 files.
  AppendLogRecord(&bad, 1, edit.Encode());
  WriteAll(path, bad);
  ExpectCorrupt();

  edit = {};
  edit.deleted_files = {{3, 1}};
  bad = good;
  AppendLogRecord(&bad, 1, edit.Encode());
  WriteAll(path, bad);
  ExpectCorrupt();

  bad.clear();  // The first edit is not a snapshot.
  AppendLogRecord(&bad, 1, VersionEdit().Encode());
  WriteAll(path, bad);
  ExpectCorrupt();
}

TEST_F(VersionSetTest, WriteFailureLatchesAndKeepsOldState) {
  auto set = Create();
  WriteThreeEdits(set.get());
  VersionEdit edit;
  edit.added_files = {AddFile(set.get(), 2, "a", "b")};
  {
    const test::ScopedFileSizeLimit limit(
        std::filesystem::file_size(ManifestPath(*set)) + 10);
    EXPECT_TRUE(set->LogAndApply(edit).IsIOError());
  }
  EXPECT_TRUE(set->LogAndApply(edit).IsIOError());  // Latched.
  EXPECT_TRUE(set->current()->files(2).empty());
  const auto recovered = Recover();  // Drops the torn edit.
  EXPECT_EQ(recovered->current()->files(1).size(), 3U);
  EXPECT_TRUE(recovered->current()->files(2).empty());
}

TEST_F(VersionSetTest, ConcurrentUse) {
  const auto set = Create();
  std::vector<std::thread> threads;
  for (int t = 0; t < 3; ++t) {
    threads.emplace_back([&] {
      for (int i = 0; i < 20; ++i) {
        VersionEdit edit;
        edit.added_files = {AddFile(set.get(), 0, "a", "b")};
        EXPECT_TRUE(set->LogAndApply(edit).ok());
        EXPECT_FALSE(set->current()->files(0).empty());
      }
    });
  }
  for (std::thread& t : threads) {
    t.join();
  }
  EXPECT_EQ(set->current()->files(0).size(), 60U);
  ExpectSameState(*set, *Recover());
}

}  // namespace
}  // namespace lsm
