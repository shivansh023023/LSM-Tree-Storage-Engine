#include <stdlib.h>
#include <sys/utsname.h>
#include <sys/vfs.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "lsm/db.h"

// Reproducible benchmarks, printed as Markdown tables. Keys, values and the
// order of operations come from fixed seeds. Every read result is checked.

namespace {

using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

constexpr std::size_t kValueSize = 100;
constexpr lsm::WriteOptions kNoSync{.sync = false};

void Check(const lsm::Status& s) {
  if (!s.ok()) {
    throw std::runtime_error(s.ToString());
  }
}

void Require(bool condition, const char* what) {
  if (!condition) {
    throw std::runtime_error(what);
  }
}

// ---- Data ----

std::string Key(std::uint64_t i) {
  std::string digits = std::to_string(i);
  digits.insert(0, 12 - std::min<std::size_t>(digits.size(), 12), '0');
  return "key-" + digits;  // 16 bytes.
}

// Incompressible-looking, though the engine does not compress.
class ValueSource {
 public:
  explicit ValueSource(std::uint64_t seed) {
    std::mt19937_64 rng(seed);
    pool_.resize(std::size_t{1} << 16);
    for (char& c : pool_) {
      c = static_cast<char>(rng() & 0xFF);
    }
  }
  std::string_view Next() {
    offset_ = (offset_ + 61) % (pool_.size() - kValueSize);
    return std::string_view(pool_).substr(offset_, kValueSize);
  }

 private:
  std::string pool_;
  std::size_t offset_ = 0;
};

std::vector<std::uint64_t> Shuffled(std::uint64_t n, std::uint64_t seed) {
  std::vector<std::uint64_t> order(n);
  for (std::uint64_t i = 0; i < n; ++i) {
    order[i] = i;
  }
  std::mt19937_64 rng(seed);
  for (std::uint64_t i = n; i > 1; --i) {
    std::swap(order[i - 1], order[rng() % i]);
  }
  return order;
}

// ---- Measurement ----

// Latencies of one kind of operation.
class Latencies {
 public:
  explicit Latencies(std::uint64_t expected) { nanos_.reserve(expected); }

  template <typename F>
  void Time(F&& f) {
    const Clock::time_point start = Clock::now();
    f();
    const Clock::time_point end = Clock::now();
    nanos_.push_back(
        std::chrono::duration_cast<std::chrono::nanoseconds>(end - start)
            .count());
  }

  void Merge(const Latencies& other) {
    nanos_.insert(nanos_.end(), other.nanos_.begin(), other.nanos_.end());
  }

  // In microseconds, by nearest rank.
  [[nodiscard]] double Percentile(double p) {
    if (nanos_.empty()) {
      return 0;
    }
    std::sort(nanos_.begin(), nanos_.end());
    const auto rank = static_cast<std::size_t>(
        std::ceil(p / 100 * static_cast<double>(nanos_.size())));
    return static_cast<double>(nanos_[std::max<std::size_t>(rank, 1) - 1]) /
           1000;
  }

 private:
  std::vector<std::int64_t> nanos_;
};

class Stopwatch {
 public:
  [[nodiscard]] double Seconds() const {
    return std::chrono::duration<double>(Clock::now() - start_).count();
  }

 private:
  Clock::time_point start_ = Clock::now();
};

// A database in a fresh directory, removed on destruction.
class BenchDB {
 public:
  BenchDB(const fs::path& parent, const lsm::Options& options) {
    std::string pattern = (parent / "lsm_bench_XXXXXX").string();
    if (::mkdtemp(pattern.data()) == nullptr) {
      throw std::runtime_error("cannot create a directory in " +
                               parent.string());
    }
    path_ = pattern;
    const lsm::Status s = lsm::DB::Open(path_, options, &db_);
    if (!s.ok()) {
      Remove();
      throw std::runtime_error(s.ToString());
    }
  }
  ~BenchDB() {
    db_.reset();
    Remove();
  }
  BenchDB(const BenchDB&) = delete;
  BenchDB& operator=(const BenchDB&) = delete;

  lsm::DB* operator->() const { return db_.get(); }

  void Put(std::string_view key, std::string_view value,
           const lsm::WriteOptions& opts) {
    Check(db_->Put(key, value, opts));
    user_bytes_ += key.size() + value.size();
  }
  // Flushes, and waits for all compaction that is due.
  void Settle() {
    Check(db_->Flush());
    Check(db_->WaitForBackgroundWork());
  }
  // Of everything written since opening. Call Settle() first.
  [[nodiscard]] double WriteAmplification() const {
    const lsm::DBStats stats = db_->GetStats();
    return static_cast<double>(stats.wal_bytes_written +
                               stats.sstable_bytes_written) /
           static_cast<double>(user_bytes_);
  }

 private:
  void Remove() {
    std::error_code ignored;
    fs::remove_all(path_, ignored);
  }

  fs::path path_;
  std::unique_ptr<lsm::DB> db_;
  std::uint64_t user_bytes_ = 0;
};

void ExpectFound(BenchDB& db, const std::string& key, std::string* value) {
  Check(db->Get(key, value));
  Require(value->size() == kValueSize, "wrong value");
}

void ExpectMissing(BenchDB& db, const std::string& key, std::string* value) {
  Require(db->Get(key, value).IsNotFound(), "found a missing key");
}

// ---- Output ----

std::string Fixed(double value, int digits) {
  std::ostringstream out;
  out << std::fixed << std::setprecision(digits) << value;
  return out.str();
}

// With thousands separators.
std::string Count(std::uint64_t n) {
  std::string s = std::to_string(n);
  for (std::size_t i = s.size(); i > 3; i -= 3) {
    s.insert(i - 3, ",");
  }
  return s;
}

std::string Rate(std::uint64_t ops, double seconds) {
  return Count(
      static_cast<std::uint64_t>(static_cast<double>(ops) / seconds));
}

std::string MiB(std::uint64_t bytes) {
  return Fixed(static_cast<double>(bytes) / (1 << 20), 1);
}

std::string LevelShape(const lsm::DBStats& stats) {
  std::string shape;
  for (std::size_t level = 0; level < stats.num_files_per_level.size();
       ++level) {
    if (stats.num_files_per_level[level] > 0) {
      shape += (shape.empty() ? "L" : " L") + std::to_string(level) + ":" +
               std::to_string(stats.num_files_per_level[level]);
    }
  }
  return shape.empty() ? "-" : shape;
}

// The first column is text, the others numbers.
void PrintRow(const std::vector<std::string>& cells) {
  std::cout << '|';
  for (const std::string& cell : cells) {
    std::cout << ' ' << cell << " |";
  }
  std::cout << std::endl;
}

void PrintHeader(const std::vector<std::string>& cells) {
  PrintRow(cells);
  std::cout << "| --- |";
  for (std::size_t i = 1; i < cells.size(); ++i) {
    std::cout << " ---: |";
  }
  std::cout << std::endl;
}

void PrintTitle(std::string_view title, std::string_view note) {
  std::cout << "\n### " << title << "\n\n" << note << "\n\n";
}

// ---- Scenarios ----

struct Config {
  fs::path dir;
  double scale = 1;

  [[nodiscard]] std::uint64_t Scaled(std::uint64_t n) const {
    return std::max<std::uint64_t>(
        static_cast<std::uint64_t>(static_cast<double>(n) * scale), 10);
  }
};

void WriteRow(const Config& config, const std::string& name, std::uint64_t n,
              bool random, bool sync) {
  BenchDB db(config.dir, {});
  ValueSource values(1);
  std::vector<std::uint64_t> order(n);
  if (random) {
    order = Shuffled(n, 2);
  } else {
    for (std::uint64_t i = 0; i < n; ++i) {
      order[i] = i;
    }
  }
  Latencies latencies(n);
  lsm::WriteOptions opts;
  opts.sync = sync;
  const Stopwatch watch;
  for (const std::uint64_t i : order) {
    const std::string key = Key(i);
    latencies.Time([&] { db.Put(key, values.Next(), opts); });
  }
  const double seconds = watch.Seconds();
  db.Settle();
  PrintRow({name, Count(n), Rate(n, seconds), Fixed(latencies.Percentile(50), 2),
            Fixed(latencies.Percentile(99), 2),
            Fixed(db.WriteAmplification(), 2)});
}

void BenchWrites(const Config& config) {
  PrintTitle("1. Writes: sync=false vs sync=true",
             "Default options. Write amplification is measured after a final "
             "flush and any compaction due.");
  PrintHeader({"Workload", "Puts", "Ops/sec", "p50 (µs)", "p99 (µs)",
               "Write amp"});
  const std::uint64_t many = config.Scaled(200000);
  const std::uint64_t few = config.Scaled(3000);
  WriteRow(config, "Sequential, sync=false", many, false, false);
  WriteRow(config, "Random, sync=false", many, true, false);
  WriteRow(config, "Sequential, sync=true", few, false, true);
  WriteRow(config, "Random, sync=true", few, true, true);
}

void BenchGroupCommit(const Config& config) {
  const std::uint64_t per_thread = config.Scaled(1500);
  PrintTitle("6. Concurrent sync=true writes: group commit",
             "Each thread does " + Count(per_thread) +
                 " Puts with sync=true, to keys of its own. Concurrent writes "
                 "share one WAL write and one fsync.");
  PrintHeader({"Threads", "Puts", "Ops/sec", "p50 (µs)", "p99 (µs)",
               "fsyncs", "Puts per fsync"});
  for (const std::size_t threads : {1, 2, 4, 8, 16, 32}) {
    BenchDB db(config.dir, {});
    std::vector<Latencies> latencies;
    latencies.reserve(threads);
    for (std::size_t t = 0; t < threads; ++t) {
      latencies.emplace_back(per_thread);
    }
    lsm::WriteOptions opts;
    opts.sync = true;
    const Stopwatch watch;
    std::vector<std::thread> workers;
    for (std::size_t t = 0; t < threads; ++t) {
      workers.emplace_back([&, t] {
        ValueSource values(20 + t);
        for (std::uint64_t i = 0; i < per_thread; ++i) {
          const std::string key = Key(t * per_thread + i);
          latencies[t].Time([&] { Check(db->Put(key, values.Next(), opts)); });
        }
      });
    }
    for (std::thread& w : workers) {
      w.join();
    }
    const double seconds = watch.Seconds();
    Latencies all(threads * per_thread);
    for (Latencies& l : latencies) {
      all.Merge(l);
    }
    const std::uint64_t puts = threads * per_thread;
    const std::uint64_t syncs = db->GetStats().wal_sync_count;
    PrintRow({std::to_string(threads), Count(puts), Rate(puts, seconds),
              Fixed(all.Percentile(50), 1), Fixed(all.Percentile(99), 1),
              Count(syncs),
              Fixed(static_cast<double>(puts) / static_cast<double>(syncs),
                    1)});
  }
}

// Small enough that moderate data spans several levels.
lsm::Options MultiLevelOptions() {
  lsm::Options o;
  o.write_buffer_size = std::size_t{1} << 20;
  o.target_file_size = std::uint64_t{1} << 20;
  o.l1_max_bytes = std::uint64_t{4} << 20;
  return o;
}

// Puts the even keys below 2n, in random order.
void LoadEvenKeys(BenchDB& db, std::uint64_t n) {
  ValueSource values(3);
  for (const std::uint64_t i : Shuffled(n, 4)) {
    db.Put(Key(i * 2), values.Next(), kNoSync);
  }
  db.Settle();
}

void BenchMissingKeys(const Config& config) {
  const std::uint64_t keys = config.Scaled(300000);
  const std::uint64_t reads = config.Scaled(100000);
  PrintTitle("2. Missing-key reads: Bloom filters on vs off",
             "Lookups of absent keys that fall between the " + Count(keys) +
                 " stored ones, so key ranges cannot rule tables out. The skip "
                 "rate is the share of table lookups that the filter "
                 "answered.");
  PrintHeader({"Bloom filter", "Gets", "Ops/sec", "p50 (µs)", "p99 (µs)",
               "Skips", "Skip rate", "Block reads", "Levels"});
  for (const std::size_t bits : {std::size_t{10}, std::size_t{0}}) {
    lsm::Options options = MultiLevelOptions();
    options.bloom_bits_per_key = bits;
    BenchDB db(config.dir, options);
    LoadEvenKeys(db, keys);
    const lsm::DBStats before = db->GetStats();
    std::mt19937_64 rng(5);
    Latencies latencies(reads);
    std::string value;
    const Stopwatch watch;
    for (std::uint64_t i = 0; i < reads; ++i) {
      const std::string key = Key(rng() % keys * 2 + 1);
      latencies.Time([&] { ExpectMissing(db, key, &value); });
    }
    const double seconds = watch.Seconds();
    const lsm::DBStats after = db->GetStats();
    const std::uint64_t skips =
        after.bloom_filter_skips - before.bloom_filter_skips;
    const std::uint64_t block_reads =
        after.data_block_reads - before.data_block_reads;
    const double lookups = static_cast<double>(skips + block_reads);
    const double skip_rate =
        lookups == 0 ? 0 : 100 * static_cast<double>(skips) / lookups;
    PrintRow({bits == 0 ? "off" : "on (" + std::to_string(bits) + " bits/key)",
              Count(reads), Rate(reads, seconds),
              Fixed(latencies.Percentile(50), 2),
              Fixed(latencies.Percentile(99), 2), Count(skips),
              Fixed(skip_rate, 2) + "%", Count(block_reads),
              LevelShape(after)});
  }
}

void BenchPointReads(const Config& config) {
  const std::uint64_t keys = config.Scaled(300000);
  const std::uint64_t ops = config.Scaled(100000);
  PrintTitle("3. Point hits and mixed workload",
             "On " + Count(keys) +
                 " stored keys, chosen uniformly. Mixed is 80% Get and 20% Put "
                 "(overwrites, sync=false). Write amplification covers the "
                 "Puts of the mixed phase, including the flush and compaction "
                 "they cause.");
  PrintHeader({"Workload", "Ops", "Ops/sec", "p50 (µs)", "p99 (µs)",
               "Block reads", "Write amp"});
  BenchDB db(config.dir, MultiLevelOptions());
  LoadEvenKeys(db, keys);
  std::mt19937_64 rng(6);
  std::string value;
  {
    const std::uint64_t before = db->GetStats().data_block_reads;
    Latencies latencies(ops);
    const Stopwatch watch;
    for (std::uint64_t i = 0; i < ops; ++i) {
      const std::string key = Key(rng() % keys * 2);
      latencies.Time([&] { ExpectFound(db, key, &value); });
    }
    const double seconds = watch.Seconds();
    PrintRow({"Get hits", Count(ops), Rate(ops, seconds),
              Fixed(latencies.Percentile(50), 2),
              Fixed(latencies.Percentile(99), 2),
              Count(db->GetStats().data_block_reads - before), "-"});
  }
  // Longer, so that flushes and compactions reach a steady state.
  const std::uint64_t mixed = ops * 5;
  const lsm::DBStats before = db->GetStats();
  Latencies gets(mixed);
  Latencies puts(mixed);
  ValueSource values(7);
  std::uint64_t num_puts = 0;
  std::uint64_t put_bytes = 0;
  const Stopwatch watch;
  for (std::uint64_t i = 0; i < mixed; ++i) {
    const std::string key = Key(rng() % keys * 2);
    if (rng() % 5 == 0) {
      puts.Time([&] { db.Put(key, values.Next(), kNoSync); });
      ++num_puts;
      put_bytes += key.size() + kValueSize;
    } else {
      gets.Time([&] { ExpectFound(db, key, &value); });
    }
  }
  const double seconds = watch.Seconds();
  const std::uint64_t block_reads =
      db->GetStats().data_block_reads - before.data_block_reads;
  db.Settle();
  const lsm::DBStats after = db->GetStats();
  const double amplification =
      static_cast<double>(after.wal_bytes_written - before.wal_bytes_written +
                          after.sstable_bytes_written -
                          before.sstable_bytes_written) /
      static_cast<double>(std::max<std::uint64_t>(put_bytes, 1));
  PrintRow({"Mixed, all", Count(mixed), Rate(mixed, seconds), "-", "-",
            Count(block_reads), Fixed(amplification, 2)});
  PrintRow({"Mixed, Get", Count(mixed - num_puts), "-",
            Fixed(gets.Percentile(50), 2), Fixed(gets.Percentile(99), 2), "-",
            "-"});
  PrintRow({"Mixed, Put", Count(num_puts), "-", Fixed(puts.Percentile(50), 2),
            Fixed(puts.Percentile(99), 2), "-", "-"});
}

void BenchCompaction(const Config& config) {
  const std::uint64_t keys = config.Scaled(10000);
  const std::uint64_t writes = config.Scaled(100000);
  const std::uint64_t reads = config.Scaled(50000);
  PrintTitle("4. Compaction on vs off",
             Count(writes) + " random overwrites of " + Count(keys) +
                 " keys with a 256 KiB write buffer, then " + Count(reads) +
                 " point hits and one full scan.");
  PrintHeader({"Compaction", "Bloom", "Put ops/sec", "Write amp", "Table MiB", "Files",
               "Get ops/sec", "Get p50 (µs)", "Get p99 (µs)", "Scan (ms)"});
  for (const auto& [enabled, bloom] :
       {std::pair{true, true}, std::pair{false, true}, std::pair{true, false},
        std::pair{false, false}}) {
    lsm::Options options;
    options.bloom_bits_per_key = bloom ? lsm::kDefaultBloomBitsPerKey : 0;
    options.write_buffer_size = std::size_t{256} << 10;
    options.target_file_size = std::uint64_t{256} << 10;
    options.enable_compaction = enabled;
    BenchDB db(config.dir, options);
    ValueSource values(8);
    std::mt19937_64 rng(9);
    for (const std::uint64_t i : Shuffled(keys, 10)) {
      db.Put(Key(i), values.Next(), kNoSync);
    }
    const Stopwatch write_watch;
    for (std::uint64_t i = 0; i < writes; ++i) {
      db.Put(Key(rng() % keys), values.Next(), kNoSync);
    }
    const double write_seconds = write_watch.Seconds();
    db.Settle();
    const lsm::DBStats stats = db->GetStats();

    Latencies latencies(reads);
    std::string value;
    const Stopwatch read_watch;
    for (std::uint64_t i = 0; i < reads; ++i) {
      const std::string key = Key(rng() % keys);
      latencies.Time([&] { ExpectFound(db, key, &value); });
    }
    const double read_seconds = read_watch.Seconds();

    const Stopwatch scan_watch;
    std::uint64_t scanned = 0;
    const auto it = db->NewScanIterator();
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      ++scanned;
    }
    Check(it->status());
    const double scan_seconds = scan_watch.Seconds();
    Require(scanned == keys, "scan returned the wrong number of keys");

    PrintRow({enabled ? "on" : "off", bloom ? "on" : "off",
              Rate(writes, write_seconds),
              Fixed(db.WriteAmplification(), 2),
              MiB(stats.total_sstable_bytes), LevelShape(stats),
              Rate(reads, read_seconds), Fixed(latencies.Percentile(50), 2),
              Fixed(latencies.Percentile(99), 2),
              Fixed(scan_seconds * 1000, 1)});
  }
}

std::string HitRate(const lsm::DBStats& before, const lsm::DBStats& after) {
  const std::uint64_t hits = after.block_cache_hits - before.block_cache_hits;
  const std::uint64_t misses =
      after.block_cache_misses - before.block_cache_misses;
  if (hits + misses == 0) {
    return "-";
  }
  return Fixed(100 * static_cast<double>(hits) /
                   static_cast<double>(hits + misses),
               1) +
         "%";
}

void BenchBlockCache(const Config& config) {
  const std::uint64_t keys = config.Scaled(300000);
  const std::uint64_t ops = config.Scaled(100000);
  PrintTitle(
      "5. Block cache on vs off",
      "The data of section 3. Each run starts with " + Count(keys) +
          " untimed uniform Gets, so that the cache is warm. Skewed sends 90% "
          "of Gets to 10% of the keys. Mixed is 80% Get and 20% Put "
          "(sync=false), uniform.");
  PrintHeader({"Cache", "Workload", "Ops", "Ops/sec", "p50 (µs)", "p99 (µs)",
               "Hit rate", "Block reads"});
  std::uint64_t table_bytes = 0;
  for (const std::size_t capacity :
       {lsm::Options{}.block_cache_capacity_bytes, std::size_t{0}}) {
    lsm::Options options = MultiLevelOptions();
    options.block_cache_capacity_bytes = capacity;
    BenchDB db(config.dir, options);
    LoadEvenKeys(db, keys);
    const std::string name =
        capacity == 0 ? "off" : MiB(capacity) + " MiB";
    std::mt19937_64 rng(11);
    std::string value;
    for (std::uint64_t i = 0; i < keys; ++i) {
      ExpectFound(db, Key(rng() % keys * 2), &value);
    }
    table_bytes = db->GetStats().total_sstable_bytes;

    // Gets drawn by `pick`.
    const auto run_gets = [&](const std::string& workload, auto pick) {
      const lsm::DBStats before = db->GetStats();
      Latencies latencies(ops);
      const Stopwatch watch;
      for (std::uint64_t i = 0; i < ops; ++i) {
        const std::string key = Key(pick() * 2);
        latencies.Time([&] { ExpectFound(db, key, &value); });
      }
      const double seconds = watch.Seconds();
      const lsm::DBStats after = db->GetStats();
      PrintRow({name, workload, Count(ops), Rate(ops, seconds),
                Fixed(latencies.Percentile(50), 2),
                Fixed(latencies.Percentile(99), 2), HitRate(before, after),
                Count(after.data_block_reads - before.data_block_reads)});
    };
    run_gets("Uniform Gets", [&] { return rng() % keys; });
    const std::uint64_t hot = std::max<std::uint64_t>(keys / 10, 1);
    run_gets("Skewed Gets", [&] {
      return rng() % 10 != 0 ? rng() % hot : rng() % keys;
    });

    const std::uint64_t mixed = ops * 2;
    ValueSource values(12);
    const lsm::DBStats before = db->GetStats();
    Latencies gets(mixed);
    const Stopwatch watch;
    for (std::uint64_t i = 0; i < mixed; ++i) {
      const std::string key = Key(rng() % keys * 2);
      if (rng() % 5 == 0) {
        db.Put(key, values.Next(), kNoSync);
      } else {
        gets.Time([&] { ExpectFound(db, key, &value); });
      }
    }
    const double seconds = watch.Seconds();
    const lsm::DBStats after = db->GetStats();
    PrintRow({name, "Mixed 80/20 (Get latency)", Count(mixed),
              Rate(mixed, seconds), Fixed(gets.Percentile(50), 2),
              Fixed(gets.Percentile(99), 2), HitRate(before, after),
              Count(after.data_block_reads - before.data_block_reads)});
  }
  std::cout << "\nThe tables hold " << MiB(table_bytes)
            << " MiB. The cache size is the default.\n";
}

// ---- Environment ----

std::string CpuModel() {
  std::ifstream in("/proc/cpuinfo");
  for (std::string line; std::getline(in, line);) {
    if (line.starts_with("model name")) {
      const std::size_t colon = line.find(": ");
      return colon == std::string::npos ? "unknown" : line.substr(colon + 2);
    }
  }
  return "unknown";
}

void PrintEnvironment(const Config& config) {
  std::cout << "- CPU: " << CpuModel() << '\n';
  utsname system{};
  if (::uname(&system) == 0) {
    std::cout << "- OS: " << system.sysname << ' ' << system.release << '\n';
  }
#ifdef __clang__
  std::cout << "- Compiler: Clang " << __clang_version__;
#else
  std::cout << "- Compiler: GCC " << __VERSION__;
#endif
#ifdef NDEBUG
  std::cout << ", assertions off\n";
#else
  std::cout << ", ASSERTIONS ON: use a Release build for real numbers\n";
#endif
  constexpr long kTmpfsMagic = 0x01021994;
  struct statfs info {};
  if (::statfs(config.dir.c_str(), &info) == 0 &&
      static_cast<long>(info.f_type) == kTmpfsMagic) {
    std::cout << "- WARNING: " << config.dir.string()
              << " is in memory (tmpfs), so sync costs nothing there. Pass "
                 "--dir.\n";
  }
  std::cout << "- Data: 16-byte keys, " << kValueSize
            << "-byte values, one client thread except in section 6, scale " << config.scale << '\n';
}

int Usage(const char* program) {
  std::cerr << "usage: " << program << " [--dir=<path>] [--scale=<factor>]\n"
            << "  --dir    where to put temporary databases (default: the "
               "system's temporary directory)\n"
            << "  --scale  multiplies operation counts (default: 1)\n";
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    Config config;
    config.dir = fs::temp_directory_path();
    for (int i = 1; i < argc; ++i) {
      const std::string_view arg = argv[i];
      if (arg.starts_with("--dir=")) {
        config.dir = arg.substr(6);
      } else if (arg.starts_with("--scale=")) {
        const std::string_view text = arg.substr(8);
        const char* const end = text.data() + text.size();
        const auto [ptr, error] =
            std::from_chars(text.data(), end, config.scale);
        if (error != std::errc() || ptr != end ||
            !(config.scale > 0 && config.scale <= 1000)) {
          return Usage(argv[0]);
        }
      } else {
        return Usage(argv[0]);
      }
    }
    PrintEnvironment(config);
    BenchWrites(config);
    BenchMissingKeys(config);
    BenchPointReads(config);
    BenchCompaction(config);
    BenchBlockCache(config);
    BenchGroupCommit(config);
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "benchmark failed: " << e.what() << '\n';
    return 1;
  }
}
