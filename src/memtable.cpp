#include "lsm/memtable.h"

#include <algorithm>

namespace lsm {
namespace {

std::string_view CopyToArena(Arena* arena, std::string_view src) {
  if (src.empty()) {
    return {};
  }
  char* const dst = arena->Allocate(src.size());
  std::copy(src.begin(), src.end(), dst);
  return {dst, src.size()};
}

}  // namespace

Status MemTable::Add(SequenceNumber seq, ValueType type, std::string_view key,
                     std::string_view value) {
  if (seq > kMaxSequenceNumber) {
    return Status::InvalidArgument("sequence number exceeds 56 bits");
  }
  const InternalKey internal_key(key, seq, type);
  // Checked before copying, since the arena cannot give memory back.
  if (table_.Contains({internal_key.Encode(), {}})) {
    return Status::InvalidArgument("duplicate internal key");
  }
  Entry entry;
  entry.internal_key = CopyToArena(&arena_, internal_key.Encode());
  if (type == kTypeValue) {
    entry.value = CopyToArena(&arena_, value);
  }
  if (!table_.Insert(entry)) {
    return Status::InvalidArgument("duplicate internal key");
  }
  return Status::OK();
}

Status MemTable::Get(std::string_view user_key, SequenceNumber snapshot_seq,
                     std::string* value_out, bool* found_tombstone) const {
  if (found_tombstone != nullptr) {
    *found_tombstone = false;
  }
  const LookupKey lookup(user_key, std::min(snapshot_seq, kMaxSequenceNumber));
  Table::Iterator it(&table_);
  it.Seek({lookup.internal_key(), {}});
  if (!it.Valid()) {
    return Status::NotFound();
  }
  ParsedInternalKey found;
  if (!ParseInternalKey(it.key().internal_key, &found)) {
    return Status::Corruption("malformed internal key in memtable");
  }
  if (found.user_key != user_key) {
    return Status::NotFound();
  }
  if (found.type == kTypeDeletion) {
    if (found_tombstone != nullptr) {
      *found_tombstone = true;
    }
    return Status::NotFound();
  }
  value_out->assign(it.key().value);
  return Status::OK();
}

}  // namespace lsm
