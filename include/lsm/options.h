#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "lsm/bloom_filter.h"
#include "lsm/manifest.h"

namespace lsm {

class Snapshot;

struct Options {
  bool create_if_missing = true;

  // The active MemTable is frozen and flushed once it uses this much memory.
  std::size_t write_buffer_size = std::size_t{4} << 20;

  // L0 files that trigger a compaction, and at which writes that need a new
  // MemTable wait for one. The second is raised to the first if lower, and has
  // no effect when compaction is disabled.
  std::size_t max_l0_files = 4;
  std::size_t l0_stop_writes_trigger = 12;

  std::uint64_t target_file_size = std::uint64_t{4} << 20;
  std::uint64_t l1_max_bytes = std::uint64_t{16} << 20;

  // 0 disables Bloom filters in new tables.
  std::size_t bloom_bits_per_key = kDefaultBloomBitsPerKey;

  // Automatic compaction. CompactRange() works either way.
  bool enable_compaction = true;

  // Memory for recently read data blocks, shared by all tables. 0 disables it.
  std::size_t block_cache_capacity_bytes = std::size_t{32} << 20;
};

struct WriteOptions {
  // Sync the WAL before acknowledging. Without it, a write survives a process
  // crash but may be lost on power failure.
  bool sync = true;
};

struct ReadOptions {
  // Read the state as of this snapshot, or the latest state if null.
  std::shared_ptr<const Snapshot> snapshot;
};

// Counters cover the time since Open().
struct DBStats {
  std::array<std::size_t, kNumLevels> num_files_per_level{};
  std::uint64_t total_sstable_bytes = 0;
  std::uint64_t memtable_bytes = 0;
  std::uint64_t wal_bytes_written = 0;
  // WAL syncs for writes with sync set. Concurrent writes share them.
  std::uint64_t wal_sync_count = 0;
  // By flushes and compactions.
  std::uint64_t sstable_bytes_written = 0;
  // Of lookups and scans, not compactions.
  std::uint64_t bloom_filter_skips = 0;
  // From disk; cache hits are not counted.
  std::uint64_t data_block_reads = 0;
  std::uint64_t block_cache_hits = 0;
  std::uint64_t block_cache_misses = 0;
};

}  // namespace lsm
