#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "lsm/internal_key.h"
#include "lsm/log_record.h"
#include "lsm/status.h"

// Write-ahead log: log records whose type is a ValueType and whose payload is
//
//   [seq_num (8B) | key_len (4B) | key | val_len (4B) | value]

namespace lsm {

struct WALWriteEntry {
  SequenceNumber sequence = 0;
  ValueType type = kTypeValue;
  std::string_view key;
  std::string_view value;  // Ignored for deletions.
};

// Not thread-safe. The destructor closes the file without syncing.
class WALWriter {
 public:
  // Creates a new WAL and makes its directory entry durable. Fails if the file
  // exists.
  static Status Create(const std::string& path,
                       std::unique_ptr<WALWriter>* result);

  // Continues an existing WAL. Only valid after a successful replay of it, with
  // `last_sequence` the highest sequence number replayed.
  static Status OpenExisting(const std::string& path,
                             SequenceNumber last_sequence,
                             std::unique_ptr<WALWriter>* result);

  // `value` is ignored for deletions. Returns InvalidArgument, writing nothing,
  // for an empty or oversized key, an oversized value, or a sequence number
  // that is not above the previous one or exceeds kMaxSequenceNumber.
  //
  // Any I/O failure is latched: this and every later call returns IOError, and
  // whether the failed record is on disk is unknown.
  Status Append(SequenceNumber seq, ValueType type, std::string_view key,
                std::string_view value, bool sync);
  // Appends every entry in one write, and syncs once if `sync`. Each entry is
  // checked as by Append(), and if any is invalid, nothing is written.
  Status AppendBatch(std::span<const WALWriteEntry> entries, bool sync);
  Status Sync() { return log_.Sync(); }
  // Does not sync.
  Status Close() { return log_.Close(); }

  [[nodiscard]] std::uint64_t bytes_written() const noexcept {
    return log_.bytes_written();
  }
  // OK unless a failure has been latched.
  [[nodiscard]] const Status& status() const noexcept { return log_.status(); }

 private:
  explicit WALWriter(SequenceNumber last_sequence) noexcept
      : last_sequence_(last_sequence) {}

  LogWriter log_;
  SequenceNumber last_sequence_;
  std::string payloads_;
  std::vector<LogRecordInput> records_;
};

// Views are valid only during the replay callback.
struct WALRecord {
  SequenceNumber sequence = 0;
  ValueType type = kTypeDeletion;
  std::string_view key;
  std::string_view value;
};

// Replays one WAL. Loads the whole file into memory; WAL size is bounded by the
// MemTable threshold plus one maximum-size record.
class WALReader {
 public:
  // A non-OK return stops the replay, which then returns that status.
  using Callback = std::function<Status(const WALRecord&)>;

  explicit WALReader(std::string path) : path_(std::move(path)) {}

  // Calls `callback` for each valid record in order. At the first record that
  // is incomplete, corrupt or not valid for a WAL:
  //
  //   allow_torn_tail = false  Corruption. Use for every WAL but the newest.
  //   allow_torn_tail = true   If any valid record with a higher sequence number
  //                            follows: Corruption. Otherwise it is a torn tail:
  //                            truncates the file after the last valid record,
  //                            syncs it and returns OK.
  //
  // The file is changed only in that last case. Records before the damage have
  // already been passed to the callback, so discard them unless this returns
  // OK.
  Status Replay(const Callback& callback, bool allow_torn_tail);

  // Results of the last Replay().

  // Highest sequence number seen in a valid record, or 0.
  [[nodiscard]] SequenceNumber max_sequence() const noexcept {
    return max_sequence_;
  }
  // Length of the valid prefix of the file.
  [[nodiscard]] std::uint64_t valid_bytes() const noexcept {
    return valid_bytes_;
  }
  // Bytes removed as a torn tail.
  [[nodiscard]] std::uint64_t truncated_bytes() const noexcept {
    return truncated_bytes_;
  }

 private:
  std::string path_;
  SequenceNumber max_sequence_ = 0;
  std::uint64_t valid_bytes_ = 0;
  std::uint64_t truncated_bytes_ = 0;
};

}  // namespace lsm
