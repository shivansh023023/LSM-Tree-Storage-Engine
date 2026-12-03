#include <utility>

#include "lsm/limits.h"
#include "lsm/sstable.h"

namespace lsm {

Status SSTableBuilder::Create(const std::filesystem::path& path,
                              const SSTableBuilderOptions& options,
                              std::unique_ptr<SSTableBuilder>* result) {
  std::unique_ptr<SSTableBuilder> builder(new SSTableBuilder(options));
  Status s = builder->file_.Create(path.string());
  if (s.ok()) {
    *result = std::move(builder);
  }
  return s;
}

Status SSTableBuilder::CheckOpen() const {
  if (!status_.ok()) {
    return status_;
  }
  if (closed_) {
    return Status::InvalidArgument("SSTable builder is closed");
  }
  return Status::OK();
}

Status SSTableBuilder::Add(std::string_view internal_key,
                           std::string_view value) {
  Status s = CheckOpen();
  if (!s.ok()) {
    return s;
  }
  ParsedInternalKey parsed;
  if (!ParseInternalKey(internal_key, &parsed)) {
    return Status::InvalidArgument("malformed internal key");
  }
  if (parsed.user_key.empty() || parsed.user_key.size() > kMaxKeySize) {
    return Status::InvalidArgument("user key empty or too large");
  }
  if (value.size() > kMaxValueSize) {
    return Status::InvalidArgument("value too large");
  }
  if (num_entries_ == 0) {
    smallest_key_ = internal_key;
    filter_.AddKey(parsed.user_key);
  } else {
    if (InternalKeyComparator().Compare(largest_key_, internal_key) >= 0) {
      return Status::InvalidArgument("keys not in increasing order");
    }
    // Versions of a key are adjacent, so this adds each key once.
    if (ExtractUserKey(largest_key_) != parsed.user_key) {
      filter_.AddKey(parsed.user_key);
    }
  }
  largest_key_ = internal_key;
  ++num_entries_;
  PutDataEntry(&data_block_, internal_key, value);
  if (data_block_.size() >= options_.block_size) {
    return FlushDataBlock();
  }
  return Status::OK();
}

Status SSTableBuilder::Finish() {
  Status s = CheckOpen();
  if (s.ok() && !data_block_.empty()) {
    s = FlushDataBlock();
  }
  Footer footer;
  if (s.ok()) {
    std::string filter_block = options_.bloom_bits_per_key == 0
                                   ? MatchAllBloomFilter()
                                   : filter_.Finish();
    s = WriteBlock(&filter_block, &footer.filter);
  }
  if (s.ok()) {
    s = WriteBlock(&index_block_, &footer.index);
  }
  if (s.ok()) {
    s = Write(footer.Encode());
  }
  if (s.ok()) {
    s = status_ = file_.Sync();
  }
  if (s.ok()) {
    s = status_ = file_.Close();
  }
  Abandon();
  return s;
}

void SSTableBuilder::Abandon() {
  closed_ = true;
  // The file is incomplete or already closed, so an error here means nothing.
  static_cast<void>(file_.Close());
}

Status SSTableBuilder::FlushDataBlock() {
  BlockHandle handle;
  Status s = WriteBlock(&data_block_, &handle);
  if (s.ok()) {
    PutIndexEntry(&index_block_, largest_key_, handle);
  }
  return s;
}

Status SSTableBuilder::WriteBlock(std::string* block, BlockHandle* handle) {
  *handle = {offset_, block->size()};
  AppendBlockTrailer(block, *block);
  Status s = Write(*block);
  block->clear();
  return s;
}

Status SSTableBuilder::Write(std::string_view data) {
  status_ = file_.Append(data);
  if (status_.ok()) {
    offset_ += data.size();
  }
  return status_;
}

}  // namespace lsm
