#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "lsm/internal_key.h"
#include "lsm/manifest.h"
#include "lsm/sstable.h"
#include "lsm/status.h"

namespace lsm {

struct CompactionOptions {
  std::size_t l0_file_trigger = 4;
  std::uint64_t l1_max_bytes = std::uint64_t{16} << 20;
  std::uint64_t level_multiplier = 10;
  std::uint64_t target_file_size = std::uint64_t{4} << 20;
  SSTableBuilderOptions table;
};

// Byte budget of a level from 1 to kNumLevels - 2.
[[nodiscard]] std::uint64_t MaxBytesForLevel(const CompactionOptions& options,
                                             int level) noexcept;

// A chosen merge of files in `level` and `level + 1` into `level + 1`.
struct Compaction {
  int level = 0;
  Version::Files inputs;       // From `level`.
  Version::Files next_inputs;  // Every overlapping file in `level + 1`.
  std::shared_ptr<const Version> version;  // That the choice was made from.

  [[nodiscard]] int output_level() const noexcept { return level + 1; }
};

// Chooses compactions, rotating through the key range of each level. Not
// thread-safe.
class CompactionPicker {
 public:
  explicit CompactionPicker(const CompactionOptions& options)
      : options_(options) {}

  // Picks from the level furthest over its limit, or nothing if none is over.
  [[nodiscard]] std::optional<Compaction> Pick(
      std::shared_ptr<const Version> version);

 private:
  CompactionOptions options_;
  // Largest user key of the last file picked from each level.
  std::array<std::string, kNumLevels> cursor_;
};

struct CompactionStats {
  std::uint64_t entries_read = 0;
  std::uint64_t entries_written = 0;
  std::uint64_t bytes_read = 0;
  std::uint64_t bytes_written = 0;
  std::size_t output_files = 0;
};

// Merges the inputs, commits the result to the MANIFEST in one edit, and then
// passes each input to `remove_input`, which by default unlinks it.
//
// Versions that a snapshot at or above `min_snapshot_seq` can read are kept.
// Files in deeper levels must not change during the run.
//
// If anything fails before the commit, all outputs are removed and nothing else
// is changed. If the commit itself fails, its durability is unknown, so outputs
// and inputs are both left in place for recovery to resolve.
Status RunCompaction(
    const Compaction& compaction, SequenceNumber min_snapshot_seq,
    const CompactionOptions& options, VersionSet* versions,
    CompactionStats* stats = nullptr,
    const std::function<void(const FileMetaData&)>& remove_input = {});

}  // namespace lsm
