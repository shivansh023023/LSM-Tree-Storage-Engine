#include "lsm/log_record.h"

#include <cassert>
#include <limits>
#include <utility>

#include "lsm/coding.h"
#include "lsm/crc32c.h"

namespace lsm {
namespace {

constexpr std::size_t kCrcSize = 4;
constexpr std::size_t kTypeOffset = 8;

// Larger buffers are released after use rather than kept for reuse.
constexpr std::size_t kMaxRetainedBuffer = std::size_t{1} << 20;

}  // namespace

void AppendLogRecord(std::string* dst, std::uint8_t type,
                     std::string_view payload) {
  assert(payload.size() <= std::numeric_limits<std::uint32_t>::max());
  std::string length_and_type;
  PutFixed32(&length_and_type, static_cast<std::uint32_t>(payload.size()));
  length_and_type.push_back(static_cast<char>(type));

  std::uint32_t crc =
      crc32c::Value(length_and_type.data(), length_and_type.size());
  crc = crc32c::Extend(crc, payload.data(), payload.size());

  dst->reserve(dst->size() + kLogHeaderSize + payload.size());
  PutFixed32(dst, crc32c::Mask(crc));
  dst->append(length_and_type);
  dst->append(payload);
}

bool ParseLogRecord(std::string_view input, LogRecordView* record) noexcept {
  if (input.size() < kLogHeaderSize) {
    return false;
  }
  const std::size_t length = DecodeFixed32(input.data() + kCrcSize);
  if (length > input.size() - kLogHeaderSize) {
    return false;
  }
  record->masked_crc = DecodeFixed32(input.data());
  record->type = static_cast<std::uint8_t>(input[kTypeOffset]);
  record->payload = {input.data() + kLogHeaderSize, length};
  record->checked = {input.data() + kCrcSize,
                     kLogHeaderSize - kCrcSize + length};
  return true;
}

bool VerifyLogRecord(const LogRecordView& record) noexcept {
  return crc32c::Unmask(record.masked_crc) ==
         crc32c::Value(record.checked.data(), record.checked.size());
}

Status LogWriter::Create(const std::string& path) {
  Status s = file_.Create(path);
  if (s.ok()) {
    s = SyncParentDirectory(path);
  }
  return Latch(std::move(s));
}

Status LogWriter::OpenExisting(const std::string& path) {
  return Latch(file_.OpenExisting(path));
}

Status LogWriter::AddRecord(std::uint8_t type, std::string_view payload,
                            bool sync) {
  const LogRecordInput record{type, payload};
  return AddRecords({&record, 1}, sync);
}

Status LogWriter::AddRecords(std::span<const LogRecordInput> records,
                             bool sync) {
  if (!status_.ok()) {
    return status_;
  }
  for (const LogRecordInput& record : records) {
    if (record.payload.size() > std::numeric_limits<std::uint32_t>::max()) {
      return Status::InvalidArgument("log payload too large");
    }
  }
  buffer_.clear();
  for (const LogRecordInput& record : records) {
    AppendLogRecord(&buffer_, record.type, record.payload);
  }
  Status s = file_.Append(buffer_);
  if (s.ok()) {
    bytes_written_ += buffer_.size();
  }
  if (buffer_.capacity() > kMaxRetainedBuffer) {
    std::string().swap(buffer_);
  }
  if (s.ok() && sync) {
    s = file_.Sync();
  }
  return Latch(std::move(s));
}

Status LogWriter::Sync() {
  if (!status_.ok()) {
    return status_;
  }
  return Latch(file_.Sync());
}

Status LogWriter::Close() {
  Status s = file_.Close();
  if (!status_.ok()) {
    return status_;
  }
  return Latch(std::move(s));
}

Status LogWriter::Latch(Status s) {
  if (status_.ok() && !s.ok()) {
    status_ = std::move(s);
  }
  return status_;
}

}  // namespace lsm
