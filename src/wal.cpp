#include "lsm/wal.h"

#include <cstddef>
#include <cstdint>
#include <utility>

#include "lsm/coding.h"
#include "lsm/limits.h"

namespace lsm {
namespace {

constexpr std::size_t kMaxRetainedPayload = std::size_t{1} << 20;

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

}  // namespace lsm
