#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/block_cache.h"
#include "lsm/bloom_filter.h"
#include "lsm/file_util.h"
#include "lsm/internal_key.h"
#include "lsm/iterator.h"
#include "lsm/sstable_format.h"
#include "lsm/status.h"

namespace lsm {

struct SSTableBuilderOptions {
  // A data block is closed once its contents reach this size.
  std::size_t block_size = 4096;
  // 0 writes a filter that rules nothing out.
  std::size_t bloom_bits_per_key = kDefaultBloomBitsPerKey;
};

// Writes one SSTable. Not thread-safe.
//
// I/O failures are latched: every later call returns the first one. The caller
// is responsible for renaming the finished file, syncing its directory, and
// removing the file of a builder that failed or was abandoned.
class SSTableBuilder {
 public:
  // Creates the file; fails if it exists.
  static Status Create(const std::filesystem::path& path,
                       const SSTableBuilderOptions& options,
                       std::unique_ptr<SSTableBuilder>* result);

  // Abandons the table unless it is finished.
  ~SSTableBuilder() = default;
  SSTableBuilder(const SSTableBuilder&) = delete;
  SSTableBuilder& operator=(const SSTableBuilder&) = delete;

  // Returns InvalidArgument, adding nothing, unless the key is well formed,
  // within the size limits and after every key added before it.
  Status Add(std::string_view internal_key, std::string_view value);

  // Writes the rest of the table, syncs and closes the file. A table with no
  // entries is valid.
  Status Finish();

  // Closes the file without completing it. Harmless after Finish().
  void Abandon();

  [[nodiscard]] std::uint64_t num_entries() const noexcept {
    return num_entries_;
  }
  // Bytes written so far; the size of the file after Finish().
  [[nodiscard]] std::uint64_t file_size() const noexcept { return offset_; }
  // Encoded internal keys, empty if there are no entries.
  [[nodiscard]] const std::string& smallest_key() const noexcept {
    return smallest_key_;
  }
  [[nodiscard]] const std::string& largest_key() const noexcept {
    return largest_key_;
  }

 private:
  explicit SSTableBuilder(const SSTableBuilderOptions& options)
      : options_(options), filter_(options.bloom_bits_per_key) {}

  Status CheckOpen() const;
  Status FlushDataBlock();
  // Appends the trailer to `block`, writes it and clears it.
  Status WriteBlock(std::string* block, BlockHandle* handle);
  Status Write(std::string_view data);

  SSTableBuilderOptions options_;
  AppendFile file_;
  Status status_;
  bool closed_ = false;
  std::uint64_t offset_ = 0;
  std::uint64_t num_entries_ = 0;
  std::string smallest_key_;
  std::string largest_key_;
  std::string data_block_;
  std::string index_block_;
  BloomFilterBuilder filter_;
};

// Counters that several readers can share.
struct SSTableReadStats {
  std::atomic<std::uint64_t> bloom_filter_skips{0};
  std::atomic<std::uint64_t> data_block_reads{0};
};

// Reads one SSTable. Thread-safe. The filter and index stay in memory; data
// blocks are read and verified on each use.
class SSTableReader {
 public:
  class Iterator;

  // Verifies the footer, filter and index, and that the blocks exactly fill the
  // file. Data blocks are not read. Returns Corruption for a damaged table and
  // IOError if the file cannot be read. Counts in `stats` if given, otherwise
  // in counters of its own.
  //
  // With a `block_cache`, data blocks are looked up there before being read,
  // and added once verified. `file_number` must then be unique among the
  // tables that share the cache.
  static Status Open(const std::filesystem::path& path,
                     std::unique_ptr<SSTableReader>* out,
                     std::shared_ptr<SSTableReadStats> stats = nullptr,
                     std::shared_ptr<BlockCache> block_cache = nullptr,
                     std::uint64_t file_number = 0);

  // Finds the newest entry for `user_key` with sequence <= `snapshot_seq`. The
  // results are those of MemTable::Get, or Corruption or IOError. A lookup reads
  // at most one data block, and none if the filter rules the key out.
  Status Get(std::string_view user_key, SequenceNumber snapshot_seq,
             std::string* value_out, bool* found_tombstone = nullptr) const;

  // The iterator must not outlive the reader.
  [[nodiscard]] std::unique_ptr<Iterator> NewIterator() const;

  [[nodiscard]] std::uint64_t file_size() const noexcept {
    return file_.size();
  }
  [[nodiscard]] std::size_t num_data_blocks() const noexcept {
    return index_.size();
  }
  // Data blocks read from disk so far, by lookups and iterators. Cache hits are
  // not counted.
  [[nodiscard]] std::uint64_t data_block_reads() const noexcept {
    return stats_->data_block_reads.load(std::memory_order_relaxed);
  }
  // Lookups that the filter answered.
  [[nodiscard]] std::uint64_t bloom_filter_skips() const noexcept {
    return stats_->bloom_filter_skips.load(std::memory_order_relaxed);
  }

 private:
  struct Block {
    std::string last_key;
    BlockHandle handle;
  };

  SSTableReader() = default;

  Status Load();
  Status LoadIndex(std::string_view contents, const BlockHandle& filter);
  Status ReadBlock(const BlockHandle& handle, std::string* contents) const;
  // Sets `contents` to a verified data block: from the cache, held by `pinned`,
  // or else read from disk. Without a cache, it is read into `buffer`.
  Status ReadDataBlock(std::size_t block, std::string* buffer,
                       BlockCache::Value* pinned,
                       std::string_view* contents) const;
  // Index of the only block that can hold the first entry >= `internal_key`, or
  // num_data_blocks() if there is none.
  [[nodiscard]] std::size_t FindBlock(
      std::string_view internal_key) const noexcept;
  [[nodiscard]] Status CorruptionError(const char* what) const;

  RandomAccessFile file_;
  std::string filter_;
  std::vector<Block> index_;
  std::shared_ptr<SSTableReadStats> stats_;
  std::shared_ptr<BlockCache> block_cache_;
  std::uint64_t file_number_ = 0;
};

// Iterates all versions and tombstones.
class SSTableReader::Iterator final : public lsm::Iterator {
 public:
  explicit Iterator(const SSTableReader* table) noexcept : table_(table) {}

  [[nodiscard]] bool Valid() const noexcept override { return valid_; }
  [[nodiscard]] Status status() const override { return status_; }
  void SeekToFirst() override;
  void Seek(std::string_view target) override;
  void Next() override;
  [[nodiscard]] std::string_view key() const noexcept override {
    return entry_.internal_key;
  }
  [[nodiscard]] std::string_view value() const noexcept override {
    return entry_.value;
  }

 private:
  // Moves to the first entry of `block`, or past the end.
  void LoadBlock(std::size_t block);
  void ParseEntry();
  void Fail(Status s);

  const SSTableReader* table_;
  Status status_;
  bool valid_ = false;
  std::size_t block_ = 0;
  std::string buffer_;            // The block, when read without a cache.
  BlockCache::Value pinned_;      // The block, when it is in the cache.
  std::string_view rest_;         // Unparsed part of the block.
  DataEntry entry_;
};

}  // namespace lsm
