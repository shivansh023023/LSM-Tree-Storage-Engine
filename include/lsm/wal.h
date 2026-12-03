#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "lsm/internal_key.h"
#include "lsm/log_record.h"
#include "lsm/status.h"

// Write-ahead log: log records whose type is a ValueType and whose payload is
//
//   [seq_num (8B) | key_len (4B) | key | val_len (4B) | value]

namespace lsm {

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
  Status Sync() { return log_.Sync(); }
  // Does not sync.
  Status Close() { return log_.Close(); }

  // OK unless a failure has been latched.
  [[nodiscard]] const Status& status() const noexcept { return log_.status(); }

 private:
  explicit WALWriter(SequenceNumber last_sequence) noexcept
      : last_sequence_(last_sequence) {}

  LogWriter log_;
  SequenceNumber last_sequence_;
  std::string payload_;
};

}  // namespace lsm
