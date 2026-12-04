#include "lsm/db.h"

#include <gtest/gtest.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "lsm/file_util.h"
#include "lsm/filename.h"
#include "lsm/limits.h"
#include "lsm/log_record.h"
#include "lsm/wal.h"
#include "test_util.h"

namespace lsm {
namespace {

namespace fs = std::filesystem;
using std::string_literals::operator""s;
using Pairs = std::vector<std::pair<std::string, std::string>>;

constexpr WriteOptions kNoSync{.sync = false};

std::string NumberedKey(std::size_t i) {
  const std::string digits = std::to_string(i);
  return "key" + std::string(6 - digits.size(), '0') + digits;
}

class DBTest : public ::testing::Test {
 protected:
  DBTest() : path_(dir_.File("db")) {}

  // Small sizes, so that modest data flushes and reaches deep levels.
  static Options SmallOptions() {
    Options o;
    o.write_buffer_size = 32 << 10;
    o.target_file_size = 8 << 10;
    o.l1_max_bytes = 32 << 10;
    return o;
  }

  Status TryOpen(const Options& options = {}) {
    db_.reset();
    return DB::Open(path_, options, &db_);
  }
  void Open(const Options& options = {}) {
    const Status s = TryOpen(options);
    ASSERT_TRUE(s.ok()) << s.ToString();
  }

  void Put(std::string_view key, std::string_view value) {
    const Status s = db_->Put(key, value, kNoSync);
    ASSERT_TRUE(s.ok()) << s.ToString();
  }
  void Delete(std::string_view key) {
    const Status s = db_->Delete(key, kNoSync);
    ASSERT_TRUE(s.ok()) << s.ToString();
  }

  // The value, "NOT_FOUND" or the error.
  std::string Get(std::string_view key, const ReadOptions& opts = {}) {
    std::string value = "untouched";
    const Status s = db_->Get(key, &value, opts);
    if (s.ok()) {
      return value;
    }
    EXPECT_EQ(value, "untouched");
    return s.IsNotFound() ? "NOT_FOUND" : s.ToString();
  }

  static Pairs Drain(Iterator* it) {
    Pairs result;
    for (; it->Valid(); it->Next()) {
      result.emplace_back(it->key(), it->value());
    }
    EXPECT_TRUE(it->status().ok()) << it->status().ToString();
    return result;
  }
  Pairs Scan(const ReadOptions& opts = {}) {
    const auto it = db_->NewScanIterator(opts);
    it->SeekToFirst();
    return Drain(it.get());
  }

  std::size_t FilesAt(std::size_t level) const {
    return db_->GetStats().num_files_per_level[level];
  }
  std::size_t TotalFiles() const {
    std::size_t total = 0;
    for (const std::size_t n : db_->GetStats().num_files_per_level) {
      total += n;
    }
    return total;
  }

  std::vector<std::string> FilesOfType(FileType wanted) const {
    std::vector<std::string> result;
    for (const auto& e : fs::directory_iterator(path_)) {
      FileType type{};
      std::uint64_t number = 0;
      if (ParseFileName(e.path().filename().string(), &type, &number) &&
          type == wanted) {
        result.push_back(e.path().string());
      }
    }
    std::sort(result.begin(), result.end());
    return result;
  }

  // Writers, lookups, scans, snapshots and manual compaction at once. Sets
  // `stats` to those from before the final reopen, if given.
  void RunConcurrentWorkload(const Options& o, DBStats* stats = nullptr);

  std::string NewestWAL() const { return FilesOfType(FileType::kWAL).back(); }

  static std::string ReadAll(const std::string& path) {
    std::string contents;
    EXPECT_TRUE(ReadFile(path, &contents).ok());
    return contents;
  }
  static void WriteAll(const std::string& path, std::string_view contents) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << contents;
    out.close();
    ASSERT_TRUE(out);
  }
  static void FlipByte(const std::string& path, std::size_t pos) {
    std::string contents = ReadAll(path);
    contents.at(pos) = static_cast<char>(contents.at(pos) ^ 1);
    WriteAll(path, contents);
  }

  test::TempDir dir_;
  std::string path_;
  std::unique_ptr<DB> db_;
};

// ---- Basic operations ----

TEST_F(DBTest, PutGetDelete) {
  Open();
  EXPECT_EQ(Get("k"), "NOT_FOUND");
  ASSERT_TRUE(db_->Put("k", "v1").ok());  // Synced, by default.
  EXPECT_EQ(Get("k"), "v1");
  Put("k", "v2");
  EXPECT_EQ(Get("k"), "v2");
  ASSERT_TRUE(db_->Delete("k").ok());
  EXPECT_EQ(Get("k"), "NOT_FOUND");
  Delete("never existed");
  Put("k", "v3");
  EXPECT_EQ(Get("k"), "v3");
  EXPECT_EQ(Get(""), "NOT_FOUND");
}

TEST_F(DBTest, SameResultsFromEveryLayer) {
  Open();
  const auto check = [&] {
    EXPECT_EQ(Get("a"), "");
    EXPECT_EQ(Get("b\0c"s), "\0\xFF"s);
    EXPECT_EQ(Get("b"), "NOT_FOUND");
    EXPECT_EQ(Get("gone"), "NOT_FOUND");
    EXPECT_EQ(Get("new"), "2");
    EXPECT_EQ(Scan(), (Pairs{{"a", ""}, {"b\0c"s, "\0\xFF"s}, {"new", "2"}}));
  };
  Put("a", "");
  Put("b\0c"s, "\0\xFF"s);
  Put("gone", "x");
  Put("new", "1");
  ASSERT_TRUE(db_->Flush().ok());
  Put("new", "2");
  Delete("gone");
  check();  // MemTable over L0.
  ASSERT_TRUE(db_->Flush().ok());
  EXPECT_EQ(FilesAt(0), 2U);
  check();  // L0 over L0.
  ASSERT_TRUE(db_->CompactRange().ok());
  EXPECT_EQ(FilesAt(0), 0U);
  EXPECT_EQ(FilesAt(1), 1U);
  check();  // L1.
}

TEST_F(DBTest, RejectsInvalidArguments) {
  Open();
  constexpr StatusCode kBad = StatusCode::kInvalidArgument;
  const std::string long_key(kMaxKeySize + 1, 'k');
  EXPECT_EQ(db_->Put("", "v").code(), kBad);
  EXPECT_EQ(db_->Put(long_key, "v").code(), kBad);
  EXPECT_EQ(db_->Put("k", std::string(kMaxValueSize + 1, 'v')).code(), kBad);
  EXPECT_EQ(db_->Delete("").code(), kBad);
  EXPECT_EQ(db_->Delete(long_key).code(), kBad);
  Put(std::string(kMaxKeySize, 'k'), "longest");  // Nothing is latched.
  EXPECT_EQ(Get(std::string(kMaxKeySize, 'k')), "longest");
}

TEST_F(DBTest, LargeValues) {
  Open(SmallOptions());
  const std::string big(1 << 20, 'x');  // Far above the write buffer.
  for (const char* key : {"a", "b", "c", "d", "e", "f"}) {
    Put(key, key + big);
  }
  ASSERT_TRUE(db_->WaitForBackgroundWork().ok());
  for (const char* key : {"a", "b", "c", "d", "e", "f"}) {
    EXPECT_TRUE(Get(key) == key + big);
  }
}

TEST_F(DBTest, TinyWriteBuffer) {
  Options o = SmallOptions();
  o.write_buffer_size = 0;  // Every write rotates.
  o.max_l0_files = 0;
  o.l0_stop_writes_trigger = 0;
  Open(o);
  for (std::size_t i = 0; i < 50; ++i) {
    Put(NumberedKey(i % 20), std::to_string(i));
  }
  ASSERT_TRUE(db_->WaitForBackgroundWork().ok());
  EXPECT_EQ(Scan().size(), 20U);
}

// ---- Scans and snapshots ----

TEST_F(DBTest, ScanSeeksAndHidesDeleted) {
  Open();
  EXPECT_TRUE(Scan().empty());
  for (const char* key : {"a", "b", "c", "d"}) {
    Put(key, "old");
  }
  ASSERT_TRUE(db_->Flush().ok());
  Put("b", "new");
  Delete("c");
  EXPECT_EQ(Scan(), (Pairs{{"a", "old"}, {"b", "new"}, {"d", "old"}}));
  const auto it = db_->NewScanIterator();
  EXPECT_FALSE(it->Valid());
  it->Seek("c");
  EXPECT_EQ(Drain(it.get()), (Pairs{{"d", "old"}}));
  it->Seek("aa");
  EXPECT_EQ(it->key(), "b");
  it->Seek("e");
  EXPECT_FALSE(it->Valid());
  it->Seek("");
  EXPECT_EQ(it->key(), "a");
}

TEST_F(DBTest, ScanIgnoresLaterWritesFlushesAndCompactions) {
  Open(SmallOptions());
  Pairs expected;
  for (std::size_t i = 0; i < 2000; ++i) {
    Put(NumberedKey(i), "old");
    expected.emplace_back(NumberedKey(i), "old");
  }
  ASSERT_TRUE(db_->WaitForBackgroundWork().ok());
  const auto it = db_->NewScanIterator();
  const std::size_t tables = FilesOfType(FileType::kSSTable).size();
  for (std::size_t i = 0; i < 2000; ++i) {
    if (i % 2 == 0) {
      Delete(NumberedKey(i));
    } else {
      Put(NumberedKey(i), "new");
    }
    Put(NumberedKey(i + 2000), "added");
  }
  ASSERT_TRUE(db_->CompactRange().ok());
  ASSERT_TRUE(db_->WaitForBackgroundWork().ok());
  EXPECT_GT(tables, 0U);
  // Its input files are still there, though compacted away.
  EXPECT_GT(FilesOfType(FileType::kSSTable).size(), TotalFiles());
  it->SeekToFirst();
  EXPECT_EQ(Drain(it.get()), expected);
  EXPECT_EQ(Scan().size(), 3000U);
}

TEST_F(DBTest, CompactedFilesAreRemovedWithLastReader) {
  Open(SmallOptions());
  for (std::size_t i = 0; i < 3000; ++i) {
    Put(NumberedKey(i), "v");
  }
  ASSERT_TRUE(db_->WaitForBackgroundWork().ok());
  auto it = db_->NewScanIterator();
  ASSERT_TRUE(db_->CompactRange().ok());
  ASSERT_TRUE(db_->WaitForBackgroundWork().ok());
  EXPECT_GT(FilesOfType(FileType::kSSTable).size(), TotalFiles());
  it.reset();
  EXPECT_EQ(FilesOfType(FileType::kSSTable).size(), TotalFiles());
}

TEST_F(DBTest, SnapshotsSurviveFlushAndCompaction) {
  Open();
  Put("k", "v1");
  Put("gone", "here");
  ReadOptions first;
  first.snapshot = db_->GetSnapshot();
  Put("k", "v2");
  Delete("gone");
  ReadOptions second;
  second.snapshot = db_->GetSnapshot();
  Put("k", "v3");
  const auto check = [&] {
    EXPECT_EQ(Get("k", first), "v1");
    EXPECT_EQ(Get("gone", first), "here");
    EXPECT_EQ(Get("k", second), "v2");
    EXPECT_EQ(Get("gone", second), "NOT_FOUND");
    EXPECT_EQ(Get("k"), "v3");
    EXPECT_EQ(Scan(first), (Pairs{{"gone", "here"}, {"k", "v1"}}));
    EXPECT_EQ(Scan(second), (Pairs{{"k", "v2"}}));
  };
  check();
  ASSERT_TRUE(db_->Flush().ok());
  check();
  ASSERT_TRUE(db_->CompactRange().ok());
  check();
  // Released, the old versions go.
  const std::uint64_t before = db_->GetStats().total_sstable_bytes;
  first.snapshot.reset();
  second.snapshot.reset();
  Put("k", "v4");
  ASSERT_TRUE(db_->CompactRange().ok());
  EXPECT_LT(db_->GetStats().total_sstable_bytes, before);
  EXPECT_EQ(Scan(), (Pairs{{"k", "v4"}}));
}

TEST_F(DBTest, SnapshotMayOutliveDB) {
  Open();
  const auto snapshot = db_->GetSnapshot();
  db_.reset();
}

// ---- Options and stats ----

TEST_F(DBTest, StatsCountBytesExactly) {
  Options o;
  o.enable_compaction = false;
  Open(o);
  EXPECT_EQ(db_->GetStats().wal_bytes_written, 0U);
  Put("key", "value");
  Delete("key");
  // Header, sequence, two lengths, and data.
  EXPECT_EQ(db_->GetStats().wal_bytes_written,
            (9U + 16U + 3U + 5U) + (9U + 16U + 3U));
  EXPECT_EQ(db_->GetStats().wal_bytes_written, ReadAll(NewestWAL()).size());
  EXPECT_GT(db_->GetStats().memtable_bytes, 0U);

  ASSERT_TRUE(db_->Flush().ok());
  DBStats stats = db_->GetStats();
  EXPECT_EQ(stats.num_files_per_level[0], 1U);
  EXPECT_EQ(stats.sstable_bytes_written, stats.total_sstable_bytes);
  std::uint64_t on_disk = 0;
  for (const std::string& path : FilesOfType(FileType::kSSTable)) {
    on_disk += fs::file_size(path);
  }
  EXPECT_EQ(stats.total_sstable_bytes, on_disk);

  Put("other", "value");
  ASSERT_TRUE(db_->CompactRange().ok());
  stats = db_->GetStats();
  EXPECT_GT(stats.sstable_bytes_written, stats.total_sstable_bytes);
}

TEST_F(DBTest, BloomFilterOption) {
  for (const std::size_t bits : {std::size_t{10}, std::size_t{0}}) {
    SCOPED_TRACE(bits);
    Options o;
    o.bloom_bits_per_key = bits;
    o.block_cache_capacity_bytes = 0;  // So that every block read counts.
    path_ = dir_.File("bloom" + std::to_string(bits));
    Open(o);
    for (std::size_t i = 0; i < 1000; ++i) {
      Put(NumberedKey(i * 2), "v");
    }
    ASSERT_TRUE(db_->Flush().ok());
    for (std::size_t i = 0; i < 999; ++i) {
      EXPECT_EQ(Get(NumberedKey(i * 2 + 1)), "NOT_FOUND");
    }
    const DBStats stats = db_->GetStats();
    if (bits == 0) {
      EXPECT_EQ(stats.bloom_filter_skips, 0U);
      EXPECT_EQ(stats.data_block_reads, 999U);
    } else {
      EXPECT_GT(stats.bloom_filter_skips, 950U);
      EXPECT_EQ(stats.data_block_reads, 999U - stats.bloom_filter_skips);
    }
  }
}

TEST_F(DBTest, CompactionCanBeDisabled) {
  Options o = SmallOptions();
  o.enable_compaction = false;
  Open(o);
  // More L0 files than the stop trigger, which must not block.
  for (std::size_t i = 0; i < 20; ++i) {
    Put(NumberedKey(i), "v");
    ASSERT_TRUE(db_->Flush().ok());
  }
  ASSERT_TRUE(db_->WaitForBackgroundWork().ok());
  EXPECT_EQ(FilesAt(0), 20U);
  for (std::size_t i = 0; i < 4000; ++i) {
    Put(NumberedKey(i), std::string(50, 'v'));  // Also by filling up.
  }
  ASSERT_TRUE(db_->CompactRange().ok());  // Still works by hand.
  EXPECT_EQ(FilesAt(0), 0U);
  EXPECT_EQ(Scan().size(), 4000U);
}

TEST_F(DBTest, CompactRangeDropsDeletedData) {
  Open(SmallOptions());
  for (std::size_t i = 0; i < 5000; ++i) {
    Put(NumberedKey(i), std::string(50, 'v'));
  }
  for (std::size_t i = 0; i < 5000; ++i) {
    Delete(NumberedKey(i));
  }
  ASSERT_TRUE(db_->CompactRange().ok());
  ASSERT_TRUE(db_->WaitForBackgroundWork().ok());
  EXPECT_EQ(TotalFiles(), 0U);
  EXPECT_TRUE(FilesOfType(FileType::kSSTable).empty());
  EXPECT_TRUE(Scan().empty());
  ASSERT_TRUE(db_->CompactRange().ok());  // On nothing.
}

TEST_F(DBTest, OpenOptions) {
  Options o;
  o.create_if_missing = false;
  EXPECT_EQ(TryOpen(o).code(), StatusCode::kInvalidArgument);
  EXPECT_FALSE(fs::exists(path_));
  fs::create_directory(path_);
  EXPECT_EQ(TryOpen(o).code(), StatusCode::kInvalidArgument);
  Open();
  Open(o);
  path_ = dir_.File("nested/deeper/db");
  Open();
  path_ = dir_.File("file");
  WriteAll(path_, "x");
  EXPECT_FALSE(TryOpen().ok());
}

TEST_F(DBTest, LockExcludesSecondOpen) {
  Open();
  Put("k", "v");
  std::unique_ptr<DB> second;
  EXPECT_TRUE(DB::Open(path_, {}, &second).IsIOError());
  EXPECT_EQ(second, nullptr);
  Put("k", "v2");  // The first is unharmed.
  db_.reset();
  ASSERT_TRUE(DB::Open(path_, {}, &second).ok());
}

// ---- Persistence ----

TEST_F(DBTest, ReopenEmpty) {
  Open();
  for (int i = 0; i < 5; ++i) {
    Open();
    EXPECT_TRUE(Scan().empty());
  }
  // Files do not pile up.
  EXPECT_EQ(FilesOfType(FileType::kManifest).size(), 1U);
  EXPECT_LE(FilesOfType(FileType::kWAL).size(), 2U);
}

TEST_F(DBTest, LargeWorkloadSurvivesReopen) {
  std::map<std::string, std::string> model;
  std::mt19937_64 rng(8);
  Open(SmallOptions());
  for (int round = 0; round < 4; ++round) {
    for (int i = 0; i < 5000; ++i) {
      const std::string key = NumberedKey(rng() % 3000);
      if (rng() % 4 == 0) {
        Delete(key);
        model.erase(key);
      } else {
        const std::string value =
            std::to_string(i) + std::string(rng() % 100, 'v');
        Put(key, value);
        model[key] = value;
      }
    }
    if (round % 2 == 0) {
      ASSERT_TRUE(db_->WaitForBackgroundWork().ok());
      EXPECT_GT(FilesAt(2), 0U);
    }
    Open(SmallOptions());  // Sometimes with work still in progress.
    EXPECT_EQ(Scan(), Pairs(model.begin(), model.end()));
    for (std::size_t i = 0; i < 3000; ++i) {
      const auto it = model.find(NumberedKey(i));
      ASSERT_EQ(Get(NumberedKey(i)),
                it == model.end() ? "NOT_FOUND" : it->second);
    }
  }
  ASSERT_TRUE(db_->CompactRange().ok());
  Open(SmallOptions());
  EXPECT_EQ(Scan(), Pairs(model.begin(), model.end()));
  EXPECT_EQ(FilesOfType(FileType::kSSTable).size(), TotalFiles());
}

// ---- Concurrency ----

// Writers keep a pair of keys in step. Readers check that values never go back
// and that every scan sees a consistent state.
TEST_F(DBTest, ConcurrentReadersWritersAndCompaction) {
  Options o = SmallOptions();
  o.write_buffer_size = 16 << 10;
  RunConcurrentWorkload(o);
}

// A cache far smaller than the data, so that blocks are evicted while read.
TEST_F(DBTest, ConcurrentWorkloadWithTinyBlockCache) {
  Options o = SmallOptions();
  o.write_buffer_size = 16 << 10;
  o.block_cache_capacity_bytes = 16 * (4096 + 256);
  DBStats stats;
  RunConcurrentWorkload(o, &stats);
  EXPECT_GT(stats.block_cache_hits, 0U);
  EXPECT_GT(stats.block_cache_misses, 0U);
}

void DBTest::RunConcurrentWorkload(const Options& o, DBStats* stats) {
  Open(o);
  constexpr std::size_t kWriters = 2;
  constexpr std::size_t kRounds = 3000;
  std::atomic<bool> stop{false};
  std::atomic<int> failures{0};
  const auto expect = [&](bool ok) {
    if (!ok) {
      ++failures;
    }
  };

  std::vector<std::thread> writers;
  for (std::size_t w = 0; w < kWriters; ++w) {
    writers.emplace_back([&, w] {
      const std::string id = std::to_string(w);
      for (std::size_t i = 1; i <= kRounds; ++i) {
        const std::string n = std::to_string(i);
        expect(db_->Put("a" + id, n, kNoSync).ok());
        expect(db_->Put("b" + id, n, kNoSync).ok());
        const std::string filler = "f" + id + NumberedKey(i % 500);
        expect((i % 5 == 0 ? db_->Delete(filler, kNoSync)
                           : db_->Put(filler, std::string(60, 'x'), kNoSync))
                   .ok());
      }
    });
  }
  std::vector<std::thread> readers;
  for (int r = 0; r < 2; ++r) {
    readers.emplace_back([&] {  // Lookups.
      std::vector<std::size_t> last(kWriters, 0);
      while (!stop) {
        for (std::size_t w = 0; w < kWriters; ++w) {
          std::string value;
          const Status s = db_->Get("a" + std::to_string(w), &value);
          expect(s.ok() || s.IsNotFound());
          const std::size_t n = s.ok() ? std::stoul(value) : 0;
          expect(n >= last[w]);
          last[w] = n;
        }
      }
    });
    readers.emplace_back([&] {  // Scans.
      while (!stop) {
        std::map<std::string, std::size_t> counters;
        std::string last;
        const auto it = db_->NewScanIterator();
        for (it->SeekToFirst(); it->Valid(); it->Next()) {
          const std::string key(it->key());
          expect(key > last);
          last = key;
          if (key[0] != 'f') {
            counters[key] = std::stoul(std::string(it->value()));
          }
        }
        expect(it->status().ok());
        for (std::size_t w = 0; w < kWriters; ++w) {
          const std::size_t a = counters["a" + std::to_string(w)];
          const std::size_t b = counters["b" + std::to_string(w)];
          expect(a == b || a == b + 1);
        }
      }
    });
  }
  readers.emplace_back([&] {  // Snapshots, stats and manual work.
    while (!stop) {
      ReadOptions opts;
      opts.snapshot = db_->GetSnapshot();
      const auto read = [&] {
        std::string value;
        return db_->Get("a0", &value, opts).ok() ? value : "";
      };
      const std::string before = read();
      expect(db_->CompactRange().ok());
      expect(read() == before);
      expect(db_->GetStats().wal_bytes_written < (1U << 30));
    }
  });

  for (std::thread& t : writers) {
    t.join();
  }
  stop = true;
  for (std::thread& t : readers) {
    t.join();
  }
  EXPECT_EQ(failures, 0);
  ASSERT_TRUE(db_->WaitForBackgroundWork().ok());
  EXPECT_EQ(FilesOfType(FileType::kSSTable).size(), TotalFiles());
  if (stats != nullptr) {
    *stats = db_->GetStats();
  }
  Open(o);
  EXPECT_EQ(Get("a0"), std::to_string(kRounds));
  EXPECT_EQ(Get("b1"), std::to_string(kRounds));
}

// Each write fills a MemTable, so a flush is always due. Flushes come before
// compactions: without the L0 limit, L0 would grow for as long as writes go on.
TEST_F(DBTest, BackpressureBoundsMemoryAndL0) {
  Options o = SmallOptions();
  o.write_buffer_size = 8 << 10;
  o.max_l0_files = 2;
  o.l0_stop_writes_trigger = 3;
  Open(o);
  const std::string value(10 << 10, 'v');
  for (std::size_t i = 0; i < 300; ++i) {
    Put(NumberedKey(i % 50), value);
    const DBStats stats = db_->GetStats();
    ASSERT_LE(stats.memtable_bytes, 2U * (value.size() + 16384U));
    ASSERT_LE(stats.num_files_per_level[0], 3U);
  }
  ASSERT_TRUE(db_->WaitForBackgroundWork().ok());
  EXPECT_EQ(Scan().size(), 50U);
}

// ---- Group commit ----

TEST_F(DBTest, SyncCountMatchesWritesWhenSingleThreaded) {
  Open();
  for (int i = 0; i < 20; ++i) {
    ASSERT_TRUE(db_->Put("k" + std::to_string(i), "v").ok());
  }
  ASSERT_TRUE(db_->Delete("k0").ok());
  Put("unsynced", "v");
  EXPECT_EQ(db_->GetStats().wal_sync_count, 21U);
}

// Each thread writes its own keys in order, with sync, while others do the
// same, delete, and flush. Writes must be shared syncs, keep each thread's
// order, and all survive a reopen.
TEST_F(DBTest, ConcurrentSyncWritesShareSyncs) {
  Options o = SmallOptions();
  o.write_buffer_size = 64 << 10;
  Open(o);
  constexpr int kThreads = 12;
  constexpr int kWrites = 150;
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      const std::string id = "t" + std::to_string(t) + ":";
      for (int i = 0; i < kWrites; ++i) {
        // A deletion after every 3rd write, of the key written just before.
        Status s = db_->Put(id + NumberedKey(i), std::to_string(i));
        if (s.ok()) {
          s = db_->Put(id + "last", std::to_string(i));
        }
        if (s.ok() && i % 3 == 0) {
          s = db_->Delete(id + NumberedKey(i));
        }
        if (s.ok() && t == 0 && i % 25 == 0) {
          s = db_->Flush();
        }
        if (!s.ok()) {
          ++failures;
        }
      }
    });
  }
  for (std::thread& t : threads) {
    t.join();
  }
  ASSERT_EQ(failures, 0);
  const std::uint64_t synced_writes =
      kThreads * (2 * kWrites + (kWrites + 2) / 3);
  const std::uint64_t syncs = db_->GetStats().wal_sync_count;
  EXPECT_GT(syncs, 0U);
  EXPECT_LT(syncs, synced_writes);
  std::cout << synced_writes << " synced writes in " << syncs << " syncs\n";

  for (int round = 0; round < 2; ++round) {
    for (int t = 0; t < kThreads; ++t) {
      const std::string id = "t" + std::to_string(t) + ":";
      ASSERT_EQ(Get(id + "last"), std::to_string(kWrites - 1));
      for (int i = 0; i < kWrites; ++i) {
        ASSERT_EQ(Get(id + NumberedKey(i)),
                  i % 3 == 0 ? "NOT_FOUND" : std::to_string(i));
      }
    }
    Open(o);
  }
}

// Writes with sync must return only after a sync made after they were queued,
// which the sync count shows, even when grouped with writes without it.
TEST_F(DBTest, MixedSyncAndUnsyncedWriters) {
  Open();
  std::atomic<int> failures{0};
  std::atomic<int> unsynced{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 8; ++t) {
    threads.emplace_back([&, t] {
      WriteOptions opts;
      opts.sync = t % 2 == 0;
      for (int i = 0; i < 200; ++i) {
        const std::uint64_t before = db_->GetStats().wal_sync_count;
        if (!db_->Put("t" + std::to_string(t) + NumberedKey(i), "v", opts)
                 .ok()) {
          ++failures;
        }
        if (opts.sync && db_->GetStats().wal_sync_count == before) {
          ++unsynced;
        }
      }
    });
  }
  for (std::thread& t : threads) {
    t.join();
  }
  EXPECT_EQ(failures, 0);
  EXPECT_EQ(unsynced, 0);
  const std::uint64_t syncs = db_->GetStats().wal_sync_count;
  EXPECT_GT(syncs, 0U);
  EXPECT_LE(syncs, 4U * 200U);
  Open();
  EXPECT_EQ(Scan().size(), 8U * 200U);
}

// After a WAL failure, every queued writer gets the error; none hangs.
// Writes that succeeded must survive.
TEST_F(DBTest, WalFailureReachesEveryQueuedWriter) {
  Open();
  Put("before", "v");
  constexpr int kThreads = 8;
  std::vector<std::vector<std::string>> acknowledged(kThreads);
  std::atomic<int> unexpected{0};
  {
    const test::ScopedFileSizeLimit limit(fs::file_size(NewestWAL()) + 20000);
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
      threads.emplace_back([&, t] {
        for (int i = 0;; ++i) {
          const std::string key =
              "t" + std::to_string(t) + ":" + NumberedKey(i);
          const Status s = db_->Put(key, std::string(100, 'v'));
          if (s.ok()) {
            acknowledged[t].push_back(key);
            continue;
          }
          if (!s.IsIOError()) {
            ++unexpected;
          }
          // Latched: every later write fails too.
          if (!db_->Put(key, "again").IsIOError()) {
            ++unexpected;
          }
          return;
        }
      });
    }
    for (std::thread& t : threads) {
      t.join();
    }
  }
  EXPECT_EQ(unexpected, 0);
  EXPECT_TRUE(db_->Flush().IsIOError());
  std::size_t total = 0;
  for (const auto& keys : acknowledged) {
    total += keys.size();
  }
  EXPECT_GT(total, 0U);
  Open();
  EXPECT_EQ(Get("before"), "v");
  for (const auto& keys : acknowledged) {
    for (const std::string& key : keys) {
      ASSERT_EQ(Get(key), std::string(100, 'v')) << key;
    }
  }
}

// Every write acknowledged by any thread before SIGKILL must be there.
TEST_F(DBTest, KilledProcessWithConcurrentWriters) {
  constexpr int kThreads = 8;
  int fds[2];
  ASSERT_EQ(::pipe(fds), 0);
  const pid_t child = ::fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    ::close(fds[0]);
    std::unique_ptr<DB> db;
    if (!DB::Open(path_, SmallOptions(), &db).ok()) {
      ::_exit(1);
    }
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
      threads.emplace_back([&, t] {
        WriteOptions opts;
        opts.sync = t < kThreads / 2;
        const char id = static_cast<char>(t);
        for (std::size_t i = 0;; ++i) {
          if (!db->Put(std::string(1, static_cast<char>('a' + t)) +
                           NumberedKey(i),
                       std::string(100, 'v'), opts)
                   .ok() ||
              ::write(fds[1], &id, 1) != 1) {
            ::_exit(1);
          }
        }
      });
    }
    for (std::thread& t : threads) {
      t.join();
    }
    ::_exit(1);
  }
  ::close(fds[1]);
  std::vector<std::size_t> acknowledged(kThreads, 0);
  std::size_t total = 0;
  char id = 0;
  while (total < 4000 && ::read(fds[0], &id, 1) == 1) {
    ++acknowledged[static_cast<std::size_t>(id)];
    ++total;
  }
  ASSERT_EQ(::kill(child, SIGKILL), 0);
  int wait_status = 0;
  ASSERT_EQ(::waitpid(child, &wait_status, 0), child);
  ASSERT_TRUE(WIFSIGNALED(wait_status));
  while (::read(fds[0], &id, 1) == 1) {
    ++acknowledged[static_cast<std::size_t>(id)];
  }
  ::close(fds[0]);

  Open(SmallOptions());
  for (int t = 0; t < kThreads; ++t) {
    const std::string prefix(1, static_cast<char>('a' + t));
    for (std::size_t i = 0; i < acknowledged[static_cast<std::size_t>(t)];
         ++i) {
      ASSERT_EQ(Get(prefix + NumberedKey(i)), std::string(100, 'v'))
          << "thread " << t << ", write " << i;
    }
  }
}

// ---- Block cache ----

TEST_F(DBTest, BlockCacheServesRepeatedReads) {
  Open();
  for (std::size_t i = 0; i < 1000; ++i) {
    Put(NumberedKey(i), std::string(100, 'v'));
  }
  ASSERT_TRUE(db_->Flush().ok());
  DBStats stats = db_->GetStats();
  EXPECT_EQ(stats.block_cache_hits, 0U);
  EXPECT_EQ(stats.block_cache_misses, 0U);

  EXPECT_EQ(Get(NumberedKey(7)), std::string(100, 'v'));
  stats = db_->GetStats();
  EXPECT_EQ(stats.data_block_reads, 1U);
  EXPECT_EQ(stats.block_cache_misses, 1U);
  for (int i = 0; i < 100; ++i) {
    EXPECT_EQ(Get(NumberedKey(7)), std::string(100, 'v'));
    EXPECT_EQ(Get(NumberedKey(8)), std::string(100, 'v'));  // Same block.
  }
  stats = db_->GetStats();
  EXPECT_EQ(stats.data_block_reads, 1U);
  EXPECT_EQ(stats.block_cache_hits, 200U);

  // A scan reads every block once, and then never again.
  EXPECT_EQ(Scan().size(), 1000U);
  const std::uint64_t reads = db_->GetStats().data_block_reads;
  EXPECT_GT(reads, 10U);
  EXPECT_EQ(Scan().size(), 1000U);
  EXPECT_EQ(db_->GetStats().data_block_reads, reads);
}

TEST_F(DBTest, BlockCacheCanBeDisabled) {
  Options o;
  o.block_cache_capacity_bytes = 0;
  Open(o);
  Put("k", "v");
  ASSERT_TRUE(db_->Flush().ok());
  for (int i = 0; i < 10; ++i) {
    EXPECT_EQ(Get("k"), "v");
  }
  const DBStats stats = db_->GetStats();
  EXPECT_EQ(stats.data_block_reads, 10U);
  EXPECT_EQ(stats.block_cache_hits, 0U);
  EXPECT_EQ(stats.block_cache_misses, 0U);
}

TEST_F(DBTest, CorruptBlocksAreNeverCached) {
  Open();
  for (std::size_t i = 0; i < 1000; ++i) {
    Put(NumberedKey(i), std::string(100, 'v'));
  }
  ASSERT_TRUE(db_->Flush().ok());
  db_.reset();
  FlipByte(FilesOfType(FileType::kSSTable)[0], 50);  // In the first block.
  Open();
  for (int i = 1; i <= 5; ++i) {
    EXPECT_NE(Get(NumberedKey(0)).find("Corruption"), std::string::npos);
    const DBStats stats = db_->GetStats();
    EXPECT_EQ(stats.data_block_reads, static_cast<std::uint64_t>(i));
    EXPECT_EQ(stats.block_cache_hits, 0U);
  }
  // Intact blocks of the same table are still cached.
  EXPECT_EQ(Get(NumberedKey(999)), std::string(100, 'v'));
  EXPECT_EQ(Get(NumberedKey(999)), std::string(100, 'v'));
  EXPECT_EQ(db_->GetStats().block_cache_hits, 1U);
  const auto it = db_->NewScanIterator();
  it->SeekToFirst();
  EXPECT_TRUE(it->status().IsCorruption());
}

// Tables never reuse file numbers, so cached blocks cannot go stale.
TEST_F(DBTest, BlockCacheNeverServesReplacedTables) {
  Open(SmallOptions());
  for (int round = 0; round < 5; ++round) {
    const std::string value = "round" + std::to_string(round);
    for (std::size_t i = 0; i < 2000; ++i) {
      Put(NumberedKey(i), value);
    }
    ASSERT_TRUE(db_->CompactRange().ok());
    for (std::size_t i = 0; i < 2000; i += 7) {
      ASSERT_EQ(Get(NumberedKey(i)), value);
    }
  }
  EXPECT_GT(db_->GetStats().block_cache_hits, 0U);
}

// ---- Failures ----

TEST_F(DBTest, WalFailureStopsWritesButNotReads) {
  Open();
  Put("k", "v");
  {
    const test::ScopedFileSizeLimit limit(fs::file_size(NewestWAL()) + 10);
    EXPECT_TRUE(db_->Put("lost", std::string(100, 'x')).IsIOError());
  }
  EXPECT_TRUE(db_->Put("k", "v2").IsIOError());
  EXPECT_TRUE(db_->Delete("k").IsIOError());
  EXPECT_TRUE(db_->Flush().IsIOError());
  EXPECT_TRUE(db_->CompactRange().IsIOError());
  EXPECT_TRUE(db_->WaitForBackgroundWork().IsIOError());
  EXPECT_EQ(Get("k"), "v");
  EXPECT_EQ(Scan().size(), 1U);
  Open();
  EXPECT_EQ(Get("k"), "v");
  EXPECT_EQ(Get("lost"), "NOT_FOUND");
  Put("k", "v2");
}

TEST_F(DBTest, FlushFailureStopsWritesButNotReads) {
  Open();
  for (std::size_t i = 0; i < 1000; ++i) {
    Put(NumberedKey(i), std::string(100, 'v'));
  }
  {
    const test::ScopedFileSizeLimit limit(50000);
    EXPECT_TRUE(db_->Flush().IsIOError());
  }
  EXPECT_TRUE(db_->Put("k", "v").IsIOError());
  EXPECT_EQ(Scan().size(), 1000U);
  EXPECT_TRUE(FilesOfType(FileType::kTemp).empty());
  EXPECT_TRUE(FilesOfType(FileType::kSSTable).empty());
  Open();
  EXPECT_EQ(Scan().size(), 1000U);
}

TEST_F(DBTest, CorruptTableIsReportedNeverHidden) {
  Open();
  Put("k", std::string(100, 'v'));
  ASSERT_TRUE(db_->Flush().ok());
  db_.reset();
  FlipByte(FilesOfType(FileType::kSSTable)[0], 50);
  Open();  // Data blocks are not read when opening.
  EXPECT_NE(Get("k").find("Corruption"), std::string::npos);
  const auto it = db_->NewScanIterator();
  it->SeekToFirst();
  EXPECT_FALSE(it->Valid());
  EXPECT_TRUE(it->status().IsCorruption());
  EXPECT_TRUE(db_->CompactRange().IsCorruption());
  EXPECT_TRUE(db_->Put("k", "v").IsCorruption());
}

// ---- Crash recovery ----

TEST_F(DBTest, UnflushedWritesSurviveReopen) {
  Open();
  Put("a", "1");
  Put("b", "2");
  Delete("a");
  Open();
  EXPECT_EQ(Scan(), (Pairs{{"b", "2"}}));
  Put("c", "3");
  Open();
  EXPECT_EQ(Scan(), (Pairs{{"b", "2"}, {"c", "3"}}));
}

// A copy of the directory of a running DB is what a crash would leave.
TEST_F(DBTest, CrashImagesOfRunningDBRecover) {
  Open(SmallOptions());
  std::map<std::string, std::string> model;
  std::mt19937_64 rng(3);
  for (int image = 0; image < 8; ++image) {
    for (int i = 0; i < 1000; ++i) {
      const std::string key = NumberedKey(rng() % 500);
      if (rng() % 4 == 0) {
        Delete(key);
        model.erase(key);
      } else {
        const std::string value = std::to_string(rng()) +
                                  std::string(50, 'v');
        Put(key, value);
        model[key] = value;
      }
    }
    // Idle, so that the copy is taken at one point in time.
    ASSERT_TRUE(db_->WaitForBackgroundWork().ok());
    const std::string copy = dir_.File("copy" + std::to_string(image));
    fs::copy(path_, copy);
    std::unique_ptr<DB> recovered;
    const Status s = DB::Open(copy, SmallOptions(), &recovered);
    ASSERT_TRUE(s.ok()) << s.ToString();
    const auto it = recovered->NewScanIterator();
    it->SeekToFirst();
    EXPECT_EQ(Drain(it.get()), Pairs(model.begin(), model.end()));
  }
}

// Every write acknowledged before SIGKILL must be there, and no later write may
// be without the ones before it. Kills land during flushes and compactions.
TEST_F(DBTest, KilledProcessKeepsAcknowledgedWrites) {
  std::size_t acknowledged = 0;
  for (std::size_t round = 0; round < 8; ++round) {
    SCOPED_TRACE(round);
    int fds[2];
    ASSERT_EQ(::pipe(fds), 0);
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
      ::close(fds[0]);
      Options o = SmallOptions();
      o.write_buffer_size = 16 << 10;
      std::unique_ptr<DB> db;
      if (!DB::Open(path_, o, &db).ok()) {
        ::_exit(1);
      }
      for (std::size_t i = acknowledged;; ++i) {
        if (!db->Put(NumberedKey(i), std::string(100, 'v'), kNoSync).ok() ||
            ::write(fds[1], "x", 1) != 1) {
          ::_exit(1);
        }
      }
    }
    ::close(fds[1]);
    const std::size_t target = acknowledged + 500 + round * 137;
    char byte = 0;
    while (acknowledged < target && ::read(fds[0], &byte, 1) == 1) {
      ++acknowledged;
    }
    ASSERT_EQ(::kill(child, SIGKILL), 0);
    int wait_status = 0;
    ASSERT_EQ(::waitpid(child, &wait_status, 0), child);
    ASSERT_TRUE(WIFSIGNALED(wait_status));
    while (::read(fds[0], &byte, 1) == 1) {
      ++acknowledged;
    }
    ::close(fds[0]);
    ASSERT_GE(acknowledged, target);

    Open(SmallOptions());
    const Pairs found = Scan();
    ASSERT_GE(found.size(), acknowledged);
    ASSERT_LE(found.size(), acknowledged + 1);
    for (std::size_t i = 0; i < found.size(); ++i) {
      ASSERT_EQ(found[i].first, NumberedKey(i));
    }
    acknowledged = found.size();
    db_.reset();
  }
}

TEST_F(DBTest, TornWalTailIsDropped) {
  Open();
  Put("a", "1");
  Put("b", "2");
  db_.reset();
  const std::string wal = NewestWAL();
  fs::resize_file(wal, fs::file_size(wal) - 1);
  Open();
  EXPECT_EQ(Scan(), (Pairs{{"a", "1"}}));
  Put("c", "3");
  Open();
  EXPECT_EQ(Scan(), (Pairs{{"a", "1"}, {"c", "3"}}));
}

TEST_F(DBTest, MidLogWalCorruptionFailsOpen) {
  Open();
  for (const char* key : {"a", "b", "c", "d", "e"}) {
    Put(key, "value");
  }
  db_.reset();
  const std::string wal = NewestWAL();
  const std::string good = ReadAll(wal);
  FlipByte(wal, good.size() / 5 + 12);  // In the second record.
  for (int i = 0; i < 2; ++i) {  // Failing to open changes nothing.
    EXPECT_TRUE(TryOpen().IsCorruption());
  }
  WriteAll(wal, good);
  Open();
  EXPECT_EQ(Scan().size(), 5U);
}

TEST_F(DBTest, MissingLiveWalFailsOpen) {
  Open();
  Put("a", "1");
  db_.reset();
  fs::remove(NewestWAL());
  EXPECT_TRUE(TryOpen().IsCorruption());
}

// With an intact MANIFEST, a gap in sequence numbers means lost writes.
TEST_F(DBTest, SequenceGapFailsOpen) {
  Open();
  Put("a", "1");
  Put("b", "2");
  Put("c", "3");
  db_.reset();
  const std::string wal = NewestWAL();
  const std::string contents = ReadAll(wal);
  WriteAll(wal, contents.substr(contents.size() / 3));  // Without the first.
  EXPECT_TRUE(TryOpen().IsCorruption());
}

TEST_F(DBTest, LeftoverFilesAreRemoved) {
  Open(SmallOptions());
  for (std::size_t i = 0; i < 1000; ++i) {
    Put(NumberedKey(i), std::string(50, 'v'));
  }
  db_.reset();
  for (const char* name : {"000900.sst.tmp", "CURRENT.tmp", "000901.sst",
                           "000000.wal", "MANIFEST-000902"}) {
    WriteAll(path_ + "/" + name, "leftover");
  }
  WriteAll(path_ + "/notes.txt", "not ours");
  Open(SmallOptions());
  for (const char* name : {"000900.sst.tmp", "CURRENT.tmp", "000901.sst",
                           "000000.wal", "MANIFEST-000902"}) {
    EXPECT_FALSE(fs::exists(path_ + "/" + name)) << name;
  }
  EXPECT_TRUE(fs::exists(path_ + "/notes.txt"));
  EXPECT_EQ(FilesOfType(FileType::kSSTable).size(), TotalFiles());
  EXPECT_EQ(Scan().size(), 1000U);
}

TEST_F(DBTest, MissingCurrentFailsOpen) {
  Open();
  Put("a", "1");
  db_.reset();
  fs::remove(path_ + "/CURRENT");
  EXPECT_TRUE(TryOpen().IsCorruption());
}

// The WAL of the last flush is kept, so damage to the edit loses nothing.
TEST_F(DBTest, DamagedLastManifestEditIsRestoredFromWal) {
  Options o;
  o.enable_compaction = false;
  Open(o);
  Put("a", "1");
  ASSERT_TRUE(db_->Flush().ok());
  Put("b", "2");
  ASSERT_TRUE(db_->Flush().ok());
  Put("c", "3");
  db_.reset();
  const std::string manifest = FilesOfType(FileType::kManifest).back();
  FlipByte(manifest, fs::file_size(manifest) - 1);
  Open(o);
  EXPECT_EQ(Scan(), (Pairs{{"a", "1"}, {"b", "2"}, {"c", "3"}}));
  Open(o);
  EXPECT_EQ(Scan(), (Pairs{{"a", "1"}, {"b", "2"}, {"c", "3"}}));

  // Likewise for the edit that Open() itself commits.
  Put("d", "4");
  Open(o);
  db_.reset();
  const std::string newest = FilesOfType(FileType::kManifest).back();
  FlipByte(newest, fs::file_size(newest) - 1);
  Open(o);
  EXPECT_EQ(Scan(),
            (Pairs{{"a", "1"}, {"b", "2"}, {"c", "3"}, {"d", "4"}}));
}

TEST_F(DBTest, FlushedWalIsRemovedAfterNextEdit) {
  Options o;
  o.enable_compaction = false;
  Open(o);
  for (int i = 0; i < 10; ++i) {
    Put("k", std::to_string(i));
    ASSERT_TRUE(db_->Flush().ok());
    // The live one, and that of the last flush.
    EXPECT_EQ(FilesOfType(FileType::kWAL).size(), 2U);
  }
}

// A crash between writing a WAL record and the table commit must not replay
// records that a table already holds.
TEST_F(DBTest, ReplaySkipsPersistedRecords) {
  Open();
  Put("a", "1");
  Put("b", "2");
  db_.reset();
  const std::string records = ReadAll(NewestWAL());
  Open();  // Moves both to a table.
  Put("c", "3");
  db_.reset();
  // Put them back in front of the new record.
  const std::string wal = NewestWAL();
  WriteAll(wal, records + ReadAll(wal));
  Open();
  EXPECT_EQ(Scan(), (Pairs{{"a", "1"}, {"b", "2"}, {"c", "3"}}));
  EXPECT_EQ(FilesAt(0), 2U);
}

}  // namespace
}  // namespace lsm
