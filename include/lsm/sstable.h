#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#include "lsm/bloom_filter.h"
#include "lsm/file_util.h"
#include "lsm/internal_key.h"
#include "lsm/sstable_format.h"
#include "lsm/status.h"

namespace lsm {

struct SSTableBuilderOptions {
  // A data block is closed once its contents reach this size.
  std::size_t block_size = 4096;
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

}  // namespace lsm
