#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "lsm/db.h"
#include "test_util.h"

// Random operations, checked against std::map.
//
// The seed fixes the operations and options; only the timing of background work
// varies. To repeat or extend a run, set LSM_FUZZ_SEED (run only that seed) and
// LSM_FUZZ_OPS (operations per seed).

namespace lsm {
namespace {

namespace fs = std::filesystem;
using Oracle = std::map<std::string, std::string>;

constexpr std::uint64_t kDefaultOps = 10000;
constexpr std::uint64_t kNumSeeds = 8;

std::uint64_t FromEnvironment(const char* name, std::uint64_t fallback) {
  const char* const text = std::getenv(name);
  return text == nullptr ? fallback : std::strtoull(text, nullptr, 10);
}

enum Op : std::size_t {
  kPut,
  kDelete,
  kGet,
  kSeek,
  kFullScan,
  kTakeSnapshot,
  kReadSnapshot,
  kReleaseSnapshot,
  kFlush,
  kCompact,
  kReopen,
  kCrash,
  kNumOps,
};

constexpr std::array<const char*, kNumOps> kOpNames = {
    "put",           "delete",           "get",   "seek",
    "full-scan",     "take-snapshot",    "read-snapshot",
    "release-snapshot", "flush",         "compact", "reopen",
    "crash"};

// Out of 10000. Must match the order of Op.
constexpr std::array<unsigned, kNumOps> kWeights = {
    4400, 1400, 2600, 700, 15, 60, 650, 60, 60, 15, 20, 20};

class OracleFuzzTest : public ::testing::TestWithParam<std::uint64_t> {
 protected:
  struct SavedSnapshot {
    std::shared_ptr<const Snapshot> snapshot;
    Oracle oracle;
  };

  void SetUp() override {
    seed_ = GetParam();
    rng_.seed(seed_);
    path_ = dir_.File("db0");
  }

  std::uint64_t Random(std::uint64_t bound) { return rng_() % bound; }

  Options RandomOptions() {
    Options o;
    o.write_buffer_size = std::size_t{8 + Random(40)} << 10;
    o.target_file_size = std::uint64_t{4 + Random(12)} << 10;
    o.l1_max_bytes = std::uint64_t{16 + Random(48)} << 10;
    o.max_l0_files = 1 + Random(4);
    o.l0_stop_writes_trigger = o.max_l0_files + Random(6);
    o.bloom_bits_per_key = std::array<std::size_t, 4>{0, 2, 10, 10}[Random(4)];
    o.enable_compaction = Random(5) != 0;
    return o;
  }

  std::string RandomKey() {
    switch (Random(10)) {
      case 0:
      case 1:
      case 2:
      case 3:  // Hot.
        return "hot" + std::to_string(Random(20));
      case 4: {  // Short binary, with many prefixes of one another.
        std::string key(1 + Random(3), '\0');
        for (char& c : key) {
          c = std::array<char, 4>{'\0', '\x01', 'a', '\xFF'}[Random(4)];
        }
        return key;
      }
      case 5:  // Long.
        return "long" + std::string(200 + Random(5), 'k');
      default:  // Cold.
        return "cold" + std::to_string(Random(1500));
    }
  }

  // Unique, so that a stale version cannot pass for the right one.
  std::string RandomValue() {
    if (Random(20) == 0) {
      return "";
    }
    const std::uint64_t size = Random(100) == 0  ? Random(20000)
                               : Random(10) == 0 ? Random(1500)
                                                 : Random(80);
    return std::to_string(++values_) + ":" + std::string(size, '\xEE');
  }

  bool IsApplicable(Op op) const {
    switch (op) {
      case kTakeSnapshot:
        return snapshots_.size() < 4;
      case kReadSnapshot:
      case kReleaseSnapshot:
        return !snapshots_.empty();
      default:
        return true;
    }
  }

  // Redraws until applicable, so that every counted operation does something.
  Op RandomOp() {
    Op op = DrawOp();
    while (!IsApplicable(op)) {
      op = DrawOp();
    }
    return op;
  }

  Op DrawOp() {
    std::uint64_t n = Random(10000);
    for (std::size_t i = 0; i < kNumOps; ++i) {
      if (n < kWeights[i]) {
        return static_cast<Op>(i);
      }
      n -= kWeights[i];
    }
    return kPut;
  }

  void Open() {
    const Status s = DB::Open(path_, RandomOptions(), &db_);
    ASSERT_TRUE(s.ok()) << s.ToString();
  }

  void CheckGet(const std::string& key, const Oracle& oracle,
                const ReadOptions& opts) {
    std::string value = "untouched";
    const Status s = db_->Get(key, &value, opts);
    const auto expected = oracle.find(key);
    if (expected == oracle.end()) {
      ASSERT_TRUE(s.IsNotFound()) << s.ToString() << " for deleted " << key;
      ASSERT_EQ(value, "untouched");
    } else {
      ASSERT_TRUE(s.ok()) << s.ToString() << " for live " << key;
      ASSERT_TRUE(value == expected->second)
          << "wrong value for " << key << ": " << value.substr(0, 20)
          << " instead of " << expected->second.substr(0, 20);
    }
  }

  // Compares up to `limit` entries from `expected` on, and the end if reached.
  void CompareFrom(Iterator* it, const Oracle& oracle,
                   Oracle::const_iterator expected, std::uint64_t limit) {
    for (; limit > 0 && expected != oracle.end(); --limit, ++expected) {
      ASSERT_TRUE(it->Valid())
          << "scan ended before " << expected->first << ": "
          << it->status().ToString();
      ASSERT_EQ(it->key(), expected->first);
      ASSERT_TRUE(it->value() == expected->second)
          << "wrong value in scan for " << expected->first;
      it->Next();
    }
    if (expected == oracle.end()) {
      ASSERT_FALSE(it->Valid()) << "extra key in scan: " << it->key();
    }
    ASSERT_TRUE(it->status().ok()) << it->status().ToString();
  }

  void CheckFullScan(const Oracle& oracle, const ReadOptions& opts) {
    const auto it = db_->NewScanIterator(opts);
    it->SeekToFirst();
    CompareFrom(it.get(), oracle, oracle.begin(), oracle.size() + 1);
  }

  // Several seeks on one iterator.
  void CheckSeeks(const Oracle& oracle, const ReadOptions& opts) {
    const auto it = db_->NewScanIterator(opts);
    for (std::uint64_t i = 1 + Random(3); i > 0; --i) {
      const std::string key = RandomKey();
      it->Seek(key);
      ASSERT_NO_FATAL_FAILURE(CompareFrom(
          it.get(), oracle, oracle.lower_bound(key), 1 + Random(30)));
    }
  }

  // An iterator must not see what happens after it is created.
  void CheckIteratorIsolation() {
    const Oracle before = oracle_;
    const auto it = db_->NewScanIterator();
    for (int i = 0; i < 20; ++i) {
      ASSERT_NO_FATAL_FAILURE(Write(Random(2) == 0));
    }
    if (Random(2) == 0) {
      ASSERT_TRUE(db_->Flush().ok());
    }
    it->SeekToFirst();
    CompareFrom(it.get(), before, before.begin(), before.size() + 1);
  }

  void Write(bool is_delete) {
    const std::string key = RandomKey();
    WriteOptions opts;
    opts.sync = Random(200) == 0;
    if (is_delete) {
      const Status s = db_->Delete(key, opts);
      ASSERT_TRUE(s.ok()) << s.ToString();
      oracle_.erase(key);
    } else {
      std::string value = RandomValue();
      const Status s = db_->Put(key, value, opts);
      ASSERT_TRUE(s.ok()) << s.ToString();
      oracle_[key] = std::move(value);
    }
  }

  void CloseAll() {
    snapshots_.clear();
    db_.reset();
  }

  // Continues from a copy of the directory of the open DB, as a crash would
  // leave it. The DB must be idle for the copy to be of one point in time.
  void Crash() {
    const Status s = db_->WaitForBackgroundWork();
    ASSERT_TRUE(s.ok()) << s.ToString();
    const std::string copy = dir_.File("db" + std::to_string(++copies_));
    fs::copy(path_, copy);
    CloseAll();
    fs::remove_all(path_);
    path_ = copy;
  }

  void CheckAll() {
    ASSERT_NO_FATAL_FAILURE(CheckFullScan(oracle_, {}));
    for (int i = 0; i < 20; ++i) {
      ASSERT_NO_FATAL_FAILURE(CheckGet(RandomKey(), oracle_, {}));
    }
  }

  void Step(Op op) {
    switch (op) {
      case kPut:
        Write(false);
        break;
      case kDelete:
        Write(true);
        break;
      case kGet:
        CheckGet(RandomKey(), oracle_, {});
        break;
      case kSeek:
        CheckSeeks(oracle_, {});
        break;
      case kFullScan:
        if (Random(2) == 0) {
          CheckFullScan(oracle_, {});
        } else {
          CheckIteratorIsolation();
        }
        break;
      case kTakeSnapshot:
        snapshots_.push_back({db_->GetSnapshot(), oracle_});
        break;
      case kReadSnapshot: {
        const SavedSnapshot& saved = snapshots_[Random(snapshots_.size())];
        ReadOptions opts;
        opts.snapshot = saved.snapshot;
        const std::uint64_t kind = Random(50);
        if (kind == 0) {
          CheckFullScan(saved.oracle, opts);
        } else if (kind < 10) {
          CheckSeeks(saved.oracle, opts);
        } else {
          CheckGet(RandomKey(), saved.oracle, opts);
        }
        break;
      }
      case kReleaseSnapshot:
        snapshots_.erase(std::next(
            snapshots_.begin(),
            static_cast<std::ptrdiff_t>(Random(snapshots_.size()))));
        break;
      case kFlush: {
        const Status s = db_->Flush();
        ASSERT_TRUE(s.ok()) << s.ToString();
        break;
      }
      case kCompact: {
        const Status s = db_->CompactRange();
        ASSERT_TRUE(s.ok()) << s.ToString();
        ASSERT_EQ(db_->GetStats().num_files_per_level[0], 0U);
        break;
      }
      case kReopen:
        CloseAll();
        ASSERT_NO_FATAL_FAILURE(Open());
        CheckAll();
        break;
      case kCrash:
        ASSERT_NO_FATAL_FAILURE(Crash());
        ASSERT_NO_FATAL_FAILURE(Open());
        CheckAll();
        break;
      case kNumOps:
        break;
    }
  }

  std::size_t DeepestLevel() const {
    const auto files = db_->GetStats().num_files_per_level;
    std::size_t deepest = 0;
    for (std::size_t level = 0; level < files.size(); ++level) {
      if (files[level] > 0) {
        deepest = level;
      }
    }
    return deepest;
  }

  test::TempDir dir_;
  std::string path_;
  std::uint64_t seed_ = 0;
  std::uint64_t op_ = 0;
  std::uint64_t values_ = 0;
  int copies_ = 0;
  std::mt19937_64 rng_;
  std::unique_ptr<DB> db_;
  Oracle oracle_;
  std::vector<SavedSnapshot> snapshots_;  // Destroyed before db_.
};

TEST_P(OracleFuzzTest, MatchesMap) {
  const std::uint64_t ops = FromEnvironment("LSM_FUZZ_OPS", kDefaultOps);
  std::array<std::uint64_t, kNumOps> counts{};
  std::size_t deepest = 0;
  ASSERT_NO_FATAL_FAILURE(Open());
  for (op_ = 1; op_ <= ops; ++op_) {
    const Op op = RandomOp();
    ++counts[op];
    Step(op);
    if (HasFatalFailure()) {
      FAIL() << "at operation " << op_ << " (" << kOpNames[op]
             << "). Reproduce with LSM_FUZZ_SEED=" << seed_
             << " LSM_FUZZ_OPS=" << ops;
    }
    if (op_ % 100 == 0) {
      deepest = std::max(deepest, DeepestLevel());
    }
  }
  CloseAll();
  ASSERT_NO_FATAL_FAILURE(Open());
  ASSERT_NO_FATAL_FAILURE(CheckAll()) << "seed " << seed_;

  std::cout << "seed " << seed_ << ": " << ops << " ops, deepest level L"
            << deepest;
  for (std::size_t i = 0; i < kNumOps; ++i) {
    std::cout << ", " << counts[i] << ' ' << kOpNames[i];
  }
  std::cout << '\n';
  if (ops >= kDefaultOps) {
    // Otherwise the run tests less than it is meant to.
    EXPECT_GE(deepest, 2U);
    for (std::size_t i = 0; i < kNumOps; ++i) {
      EXPECT_GT(counts[i], 0U) << kOpNames[i];
    }
  }
}

std::vector<std::uint64_t> Seeds() {
  if (std::getenv("LSM_FUZZ_SEED") != nullptr) {
    return {FromEnvironment("LSM_FUZZ_SEED", 0)};
  }
  std::vector<std::uint64_t> seeds;
  for (std::uint64_t seed = 1; seed <= kNumSeeds; ++seed) {
    seeds.push_back(seed);
  }
  return seeds;
}

INSTANTIATE_TEST_SUITE_P(Seeds, OracleFuzzTest, ::testing::ValuesIn(Seeds()),
                         [](const auto& param_info) {
                           return "Seed" + std::to_string(param_info.param);
                         });

}  // namespace
}  // namespace lsm
