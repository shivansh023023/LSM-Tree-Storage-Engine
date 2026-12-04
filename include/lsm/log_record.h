#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "lsm/file_util.h"
#include "lsm/status.h"

// Record framing shared by the WAL and the MANIFEST:
//
//   [masked CRC32C (4B) | Length (4B) | Type (1B) | Payload (Length bytes)]
//
// The CRC covers Length, Type and Payload. The meaning of Type and Payload
// belongs to the layer above.

namespace lsm {

inline constexpr std::size_t kLogHeaderSize = 9;

// Requires payload.size() <= UINT32_MAX.
void AppendLogRecord(std::string* dst, std::uint8_t type,
                     std::string_view payload);

// Views into the parsed buffer.
struct LogRecordView {
  std::uint32_t masked_crc = 0;
  std::uint8_t type = 0;
  std::string_view payload;
  std::string_view checked;  // The bytes the CRC covers.

  [[nodiscard]] std::size_t EncodedSize() const noexcept {
    return kLogHeaderSize + payload.size();
  }
};

// Reads the frame at the front of `input`. Fails, leaving `record` unchanged,
// if it is incomplete. Does not verify the CRC, so that callers can reject
// implausible records cheaply first.
[[nodiscard]] bool ParseLogRecord(std::string_view input,
                                  LogRecordView* record) noexcept;
[[nodiscard]] bool VerifyLogRecord(const LogRecordView& record) noexcept;

struct LogRecordInput {
  std::uint8_t type = 0;
  std::string_view payload;
};

// Appends records to a file. Not thread-safe.
//
// Any write, sync or close failure is latched: every later call returns that
// error. A partial record may be on disk, and a record appended after it would
// be lost on replay.
class LogWriter {
 public:
  LogWriter() = default;

  // Creates a new log and makes its directory entry durable.
  Status Create(const std::string& path);
  // Continues an existing log, which must end on a record boundary.
  Status OpenExisting(const std::string& path);

  Status AddRecord(std::uint8_t type, std::string_view payload, bool sync);
  // Appends all of `records` in one write, and syncs once if `sync`.
  Status AddRecords(std::span<const LogRecordInput> records, bool sync);
  Status Sync();
  // Does not sync. Later appends fail. Closing again is harmless.
  Status Close();

  // By this writer, in complete records.
  [[nodiscard]] std::uint64_t bytes_written() const noexcept {
    return bytes_written_;
  }
  // OK unless a failure has been latched.
  [[nodiscard]] const Status& status() const noexcept { return status_; }

 private:
  // Latches `s` if it is an error, and returns the latched status.
  Status Latch(Status s);

  AppendFile file_;
  Status status_;
  std::string buffer_;
  std::uint64_t bytes_written_ = 0;
};

}  // namespace lsm
