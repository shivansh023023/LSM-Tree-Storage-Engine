#include "lsm/wal.h"

#include <cstddef>
#include <cstdint>
#include <utility>

#include "lsm/coding.h"
#include "lsm/file_util.h"
#include "lsm/limits.h"

namespace lsm {
namespace {

constexpr std::size_t kMaxRetainedPayload = std::size_t{1} << 20;

constexpr std::size_t kSeqSize = 8;
constexpr std::size_t kLenSize = 4;
constexpr std::size_t kPayloadOverhead = kSeqSize + 2 * kLenSize;

bool DecodePayload(std::uint8_t type, std::string_view payload,
                   WALRecord* record) noexcept {
  if (type != kTypeDeletion && type != kTypeValue) {
    return false;
  }
  if (payload.size() < kPayloadOverhead) {
    return false;
  }
  // Subtracting from a size known to be large enough cannot wrap.
  const std::size_t data_size = payload.size() - kPayloadOverhead;
  const std::size_t key_len = DecodeFixed32(payload.data() + kSeqSize);
  if (key_len == 0 || key_len > kMaxKeySize || key_len > data_size) {
    return false;
  }
  const std::size_t val_len =
      DecodeFixed32(payload.data() + kSeqSize + kLenSize + key_len);
  if (val_len > kMaxValueSize || key_len + val_len != data_size) {
    return false;
  }
  if (type == kTypeDeletion && val_len != 0) {
    return false;
  }
  const SequenceNumber sequence = DecodeFixed64(payload.data());
  if (sequence > kMaxSequenceNumber) {
    return false;
  }
  record->sequence = sequence;
  record->type = static_cast<ValueType>(type);
  record->key = payload.substr(kSeqSize + kLenSize, key_len);
  record->value = payload.substr(kPayloadOverhead + key_len, val_len);
  return true;
}

// Reads a valid record with sequence above `after` from the front of `input`.
// The CRC is checked last, so that scanning garbage byte by byte stays cheap.
bool ReadRecord(std::string_view input, SequenceNumber after,
                WALRecord* record, std::size_t* size) noexcept {
  LogRecordView frame;
  if (!ParseLogRecord(input, &frame) ||
      !DecodePayload(frame.type, frame.payload, record) ||
      record->sequence <= after || !VerifyLogRecord(frame)) {
    return false;
  }
  *size = frame.EncodedSize();
  return true;
}

}  // namespace

Status WALWriter::Create(const std::string& path,
                         std::unique_ptr<WALWriter>* result) {
  std::unique_ptr<WALWriter> writer(new WALWriter(0));
  Status s = writer->log_.Create(path);
  if (s.ok()) {
    *result = std::move(writer);
  }
  return s;
}

Status WALWriter::OpenExisting(const std::string& path,
                               SequenceNumber last_sequence,
                               std::unique_ptr<WALWriter>* result) {
  std::unique_ptr<WALWriter> writer(new WALWriter(last_sequence));
  Status s = writer->log_.OpenExisting(path);
  if (s.ok()) {
    *result = std::move(writer);
  }
  return s;
}

Status WALWriter::Append(SequenceNumber seq, ValueType type,
                         std::string_view key, std::string_view value,
                         bool sync) {
  if (!status().ok()) {
    return status();
  }
  if (type == kTypeDeletion) {
    value = {};
  } else if (type != kTypeValue) {
    return Status::InvalidArgument("unknown value type");
  }
  if (key.empty()) {
    return Status::InvalidArgument("empty key");
  }
  if (key.size() > kMaxKeySize) {
    return Status::InvalidArgument("key too large");
  }
  if (value.size() > kMaxValueSize) {
    return Status::InvalidArgument("value too large");
  }
  // Replay rejects records that break this, so they must never be written.
  if (seq <= last_sequence_ || seq > kMaxSequenceNumber) {
    return Status::InvalidArgument("sequence number out of order or range");
  }

  payload_.clear();
  PutFixed64(&payload_, seq);
  PutFixed32(&payload_, static_cast<std::uint32_t>(key.size()));
  payload_.append(key);
  PutFixed32(&payload_, static_cast<std::uint32_t>(value.size()));
  payload_.append(value);

  Status s = log_.AddRecord(type, payload_, sync);
  if (s.ok()) {
    last_sequence_ = seq;
  }
  if (payload_.capacity() > kMaxRetainedPayload) {
    std::string().swap(payload_);
  }
  return s;
}

Status WALReader::Replay(const Callback& callback, bool allow_torn_tail) {
  max_sequence_ = 0;
  valid_bytes_ = 0;
  truncated_bytes_ = 0;

  std::string contents;
  Status s = ReadFile(path_, &contents);
  if (!s.ok()) {
    return s;
  }

  std::string_view rest = contents;
  WALRecord record;
  std::size_t size = 0;
  while (ReadRecord(rest, max_sequence_, &record, &size)) {
    max_sequence_ = record.sequence;
    valid_bytes_ += size;
    rest.remove_prefix(size);
    s = callback(record);
    if (!s.ok()) {
      return s;
    }
  }
  if (rest.empty()) {
    return Status::OK();
  }

  const std::string where =
      path_ + " at offset " + std::to_string(valid_bytes_);
  if (!allow_torn_tail) {
    return Status::Corruption("invalid WAL record in " + where);
  }
  for (std::size_t i = 1; i < rest.size(); ++i) {
    if (ReadRecord(rest.substr(i), max_sequence_, &record, &size)) {
      return Status::Corruption("invalid WAL record in " + where +
                                " is followed by a valid one at offset " +
                                std::to_string(valid_bytes_ + i));
    }
  }
  s = TruncateFile(path_, valid_bytes_);
  if (s.ok()) {
    truncated_bytes_ = rest.size();
  }
  return s;
}

}  // namespace lsm
