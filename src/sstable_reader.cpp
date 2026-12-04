#include <algorithm>
#include <cassert>
#include <utility>

#include "lsm/sstable.h"

namespace lsm {
namespace {

// Whether `handle` and its trailer end exactly at `end`, without overflow.
bool EndsAt(const BlockHandle& handle, std::uint64_t end) noexcept {
  return handle.offset <= end && end - handle.offset >= kBlockTrailerSize &&
         handle.size == end - handle.offset - kBlockTrailerSize;
}

}  // namespace

Status SSTableReader::Open(const std::filesystem::path& path,
                           std::unique_ptr<SSTableReader>* out,
                           std::shared_ptr<SSTableReadStats> stats,
                           std::shared_ptr<BlockCache> block_cache,
                           std::uint64_t file_number) {
  std::unique_ptr<SSTableReader> reader(new SSTableReader());
  reader->block_cache_ = std::move(block_cache);
  reader->file_number_ = file_number;
  reader->stats_ = stats != nullptr ? std::move(stats)
                                    : std::make_shared<SSTableReadStats>();
  Status s = reader->file_.Open(path.string());
  if (s.ok()) {
    s = reader->Load();
  }
  if (s.ok()) {
    *out = std::move(reader);
  }
  return s;
}

Status SSTableReader::Load() {
  if (file_.size() < kFooterSize) {
    return CorruptionError("file too short");
  }
  const std::uint64_t footer_offset = file_.size() - kFooterSize;
  std::string buffer;
  Status s = file_.Read(footer_offset, kFooterSize, &buffer);
  if (!s.ok()) {
    return s;
  }
  Footer footer;
  s = Footer::Decode(buffer, &footer);
  if (!s.ok()) {
    return CorruptionError(s.message().c_str());
  }
  if (!EndsAt(footer.index, footer_offset) ||
      !EndsAt(footer.filter, footer.index.offset)) {
    return CorruptionError("block out of place");
  }

  s = ReadBlock(footer.filter, &filter_);
  if (!s.ok()) {
    return s;
  }
  if (!IsValidBloomFilter(filter_)) {
    return CorruptionError("malformed filter block");
  }
  s = ReadBlock(footer.index, &buffer);
  if (!s.ok()) {
    return s;
  }
  return LoadIndex(buffer, footer.filter);
}

Status SSTableReader::LoadIndex(std::string_view contents,
                                const BlockHandle& filter) {
  std::uint64_t offset = 0;
  while (!contents.empty()) {
    IndexEntry entry;
    if (!GetIndexEntry(&contents, &entry)) {
      return CorruptionError("malformed index entry");
    }
    const std::uint64_t available = filter.offset - offset;
    if (entry.handle.offset != offset || entry.handle.size == 0 ||
        available < kBlockTrailerSize ||
        entry.handle.size > available - kBlockTrailerSize) {
      return CorruptionError("block out of place");
    }
    if (!index_.empty() && InternalKeyComparator().Compare(
                               index_.back().last_key, entry.last_key) >= 0) {
      return CorruptionError("index out of order");
    }
    offset += entry.handle.size + kBlockTrailerSize;
    index_.push_back({std::string(entry.last_key), entry.handle});
  }
  if (offset != filter.offset) {
    return CorruptionError("data not covered by index");
  }
  return Status::OK();
}

Status SSTableReader::ReadBlock(const BlockHandle& handle,
                                std::string* contents) const {
  Status s = file_.Read(
      handle.offset, static_cast<std::size_t>(handle.size) + kBlockTrailerSize,
      contents);
  if (!s.ok()) {
    return s;
  }
  std::string_view verified;
  s = VerifyBlock(*contents, &verified);
  if (!s.ok()) {
    return CorruptionError(s.message().c_str());
  }
  contents->resize(verified.size());
  return Status::OK();
}

Status SSTableReader::ReadDataBlock(std::size_t block, std::string* buffer,
                                    BlockCache::Value* pinned,
                                    std::string_view* contents) const {
  const BlockHandle& handle = index_[block].handle;
  if (block_cache_ != nullptr) {
    *pinned = block_cache_->Lookup(file_number_, handle.offset);
    if (*pinned != nullptr) {
      *contents = **pinned;
      return Status::OK();
    }
  }
  stats_->data_block_reads.fetch_add(1, std::memory_order_relaxed);
  if (block_cache_ == nullptr) {
    Status s = ReadBlock(handle, buffer);
    *contents = *buffer;
    return s;
  }
  std::string block_data;
  Status s = ReadBlock(handle, &block_data);
  if (!s.ok()) {
    return s;  // Only verified blocks are cached.
  }
  *pinned = std::make_shared<const std::string>(std::move(block_data));
  block_cache_->Insert(file_number_, handle.offset, *pinned);
  *contents = **pinned;
  return Status::OK();
}

std::size_t SSTableReader::FindBlock(
    std::string_view internal_key) const noexcept {
  const auto it = std::lower_bound(
      index_.begin(), index_.end(), internal_key,
      [](const Block& block, std::string_view target) {
        return InternalKeyComparator().Compare(block.last_key, target) < 0;
      });
  return static_cast<std::size_t>(it - index_.begin());
}

Status SSTableReader::CorruptionError(const char* what) const {
  return Status::Corruption(file_.path() + ": " + what);
}

Status SSTableReader::Get(std::string_view user_key,
                          SequenceNumber snapshot_seq, std::string* value_out,
                          bool* found_tombstone) const {
  if (found_tombstone != nullptr) {
    *found_tombstone = false;
  }
  if (!BloomFilterMayContain(filter_, user_key)) {
    stats_->bloom_filter_skips.fetch_add(1, std::memory_order_relaxed);
    return Status::NotFound();
  }
  const LookupKey lookup(user_key, std::min(snapshot_seq, kMaxSequenceNumber));
  Iterator it(this);
  it.Seek(lookup.internal_key());
  if (!it.status().ok()) {
    return it.status();
  }
  if (!it.Valid() || ExtractUserKey(it.key()) != user_key) {
    return Status::NotFound();
  }
  if ((ExtractTag(it.key()) & 0xFF) == kTypeDeletion) {
    if (found_tombstone != nullptr) {
      *found_tombstone = true;
    }
    return Status::NotFound();
  }
  value_out->assign(it.value());
  return Status::OK();
}

std::unique_ptr<SSTableReader::Iterator> SSTableReader::NewIterator() const {
  return std::make_unique<Iterator>(this);
}

void SSTableReader::Iterator::SeekToFirst() { LoadBlock(0); }

void SSTableReader::Iterator::Seek(std::string_view target) {
  if (target.size() < kTagSize) {
    Fail(Status::InvalidArgument("malformed internal key"));
    return;
  }
  const InternalKeyComparator comparator;
  LoadBlock(table_->FindBlock(target));
  // The last key of the block is >= the target, so this stays in the block.
  while (valid_ && comparator.Compare(key(), target) < 0) {
    Next();
  }
}

void SSTableReader::Iterator::Next() {
  assert(valid_);
  if (rest_.empty()) {
    LoadBlock(block_ + 1);
  } else {
    ParseEntry();
  }
}

void SSTableReader::Iterator::LoadBlock(std::size_t block) {
  status_ = Status::OK();
  valid_ = false;
  block_ = block;
  rest_ = {};
  if (block >= table_->index_.size()) {
    return;
  }
  Status s = table_->ReadDataBlock(block, &buffer_, &pinned_, &rest_);
  if (!s.ok()) {
    Fail(std::move(s));
    return;
  }
  ParseEntry();
}

void SSTableReader::Iterator::ParseEntry() {
  if (!GetDataEntry(&rest_, &entry_)) {
    Fail(table_->CorruptionError("malformed data entry"));
    return;
  }
  if (rest_.empty() && entry_.internal_key != table_->index_[block_].last_key) {
    Fail(table_->CorruptionError("data block does not match index"));
    return;
  }
  valid_ = true;
}

void SSTableReader::Iterator::Fail(Status s) {
  status_ = std::move(s);
  valid_ = false;
  rest_ = {};
  pinned_.reset();
}

}  // namespace lsm
