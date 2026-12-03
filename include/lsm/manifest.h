#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "lsm/internal_key.h"
#include "lsm/log_record.h"
#include "lsm/status.h"

namespace lsm {

inline constexpr int kNumLevels = 7;

struct FileMetaData {
  int level = 0;
  std::uint64_t file_number = 0;
  std::uint64_t file_size = 0;
  std::string smallest_key;  // Encoded internal keys.
  std::string largest_key;

  [[nodiscard]] std::string_view smallest_user_key() const noexcept {
    return ExtractUserKey(smallest_key);
  }
  [[nodiscard]] std::string_view largest_user_key() const noexcept {
    return ExtractUserKey(largest_key);
  }
  // Whether the inclusive user key ranges intersect.
  [[nodiscard]] bool Overlaps(std::string_view lo,
                              std::string_view hi) const noexcept {
    return smallest_user_key() <= hi && lo <= largest_user_key();
  }

  friend bool operator==(const FileMetaData&, const FileMetaData&) = default;
};

// One atomic change to the set of live files. Deletions apply before additions.
struct VersionEdit {
  std::optional<std::uint64_t> log_number;
  std::optional<std::uint64_t> next_file_number;
  std::optional<SequenceNumber> last_sequence;
  std::vector<std::pair<int, std::uint64_t>> deleted_files;  // Level, number.
  std::vector<FileMetaData> added_files;

  [[nodiscard]] std::string Encode() const;
  [[nodiscard]] static bool Decode(std::string_view input, VersionEdit* edit);

  friend bool operator==(const VersionEdit&, const VersionEdit&) = default;
};

// An immutable set of live files. L0 is sorted newest first; deeper levels are
// sorted by key and do not overlap by user key.
class Version {
 public:
  using Files = std::vector<FileMetaData>;

  [[nodiscard]] const Files& files(int level) const {
    return levels_[static_cast<std::size_t>(level)];
  }
  [[nodiscard]] std::uint64_t LevelBytes(int level) const;
  [[nodiscard]] Files Overlapping(int level, std::string_view lo,
                                  std::string_view hi) const;
  [[nodiscard]] bool AnyFileCovers(int level, std::string_view user_key) const;

  // Sets `result` to this version changed by `edit`. InvalidArgument if the
  // edit does not fit it or breaks an invariant.
  Status Apply(const VersionEdit& edit, Version* result) const;

 private:
  std::array<Files, kNumLevels> levels_;
};

// The live files and counters of a database, backed by its MANIFEST. The caller
// must hold the database lock. Thread-safe.
class VersionSet {
 public:
  // Starts a database in `dir`, which must exist. Corruption if CURRENT is
  // missing but the directory holds tables or a non-empty WAL.
  // InvalidArgument if CURRENT exists.
  static Status Create(const std::string& dir,
                       std::unique_ptr<VersionSet>* result);

  // Loads the state named by CURRENT, checks it against the files on disk, and
  // starts a new MANIFEST holding it. A torn final edit is dropped. Nothing is
  // changed on failure to load.
  static Status Recover(const std::string& dir,
                        std::unique_ptr<VersionSet>* result);

  // Makes `edit` durable, then current. The edit that is written also records
  // the next file number. InvalidArgument, changing nothing, if the edit does
  // not fit. I/O failures are latched, and whether the edit that failed is
  // durable is then unknown: delete neither its inputs nor its outputs.
  Status LogAndApply(const VersionEdit& edit);

  [[nodiscard]] std::shared_ptr<const Version> current() const;
  // Durable once used by a committed edit. Numbers found on disk when opening
  // are never returned.
  [[nodiscard]] std::uint64_t NewFileNumber();
  [[nodiscard]] std::uint64_t next_file_number() const;
  [[nodiscard]] SequenceNumber last_sequence() const;
  [[nodiscard]] std::uint64_t log_number() const;
  [[nodiscard]] std::uint64_t manifest_number() const;
  [[nodiscard]] const std::string& dir() const noexcept { return dir_; }

 private:
  struct State {
    std::shared_ptr<const Version> version = std::make_shared<Version>();
    std::uint64_t log_number = 0;
    std::uint64_t next_file_number = 1;
    SequenceNumber last_sequence = 0;
  };

  explicit VersionSet(std::string dir) : dir_(std::move(dir)) {}

  static Status ApplyEdit(const State& base, const VersionEdit& edit,
                          State* result);
  Status Load();
  Status Replay(const std::string& path);
  Status CheckFiles() const;
  // Raises the next file number above every number in the directory.
  Status SkipNumbersOnDisk();
  // Writes the state to a new MANIFEST and points CURRENT at it.
  Status StartManifest();

  const std::string dir_;

  std::mutex log_mutex_;  // Serializes edits. Acquired before mutex_.
  LogWriter log_;

  mutable std::mutex mutex_;  // Guards the fields below.
  State state_;
  std::uint64_t manifest_number_ = 0;
};

}  // namespace lsm
