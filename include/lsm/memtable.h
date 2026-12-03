#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include "lsm/arena.h"
#include "lsm/internal_key.h"
#include "lsm/skiplist.h"
#include "lsm/status.h"

namespace lsm {

// In-memory sorted table of versioned entries.
//
// Thread safety: Add() calls need external synchronization. All other methods
// are safe concurrently with one Add().
class MemTable {
  struct Entry {
    std::string_view internal_key;
    std::string_view value;
  };
  struct EntryLess {
    bool operator()(const Entry& a, const Entry& b) const noexcept {
      return InternalKeyComparator().Compare(a.internal_key, b.internal_key) <
             0;
    }
  };
  using Table = SkipList<Entry, EntryLess>;

 public:
  MemTable() : table_(&arena_) {}
  MemTable(const MemTable&) = delete;
  MemTable& operator=(const MemTable&) = delete;

  // Copies `key` and `value`. `value` is ignored for deletions. Returns
  // InvalidArgument, adding nothing, if `seq` exceeds kMaxSequenceNumber or the
  // same (key, seq, type) is already present.
  Status Add(SequenceNumber seq, ValueType type, std::string_view key,
             std::string_view value);

  // Finds the newest entry for `user_key` with sequence <= `snapshot_seq`.
  //
  //   value:      OK, *value_out set
  //   tombstone:  NotFound, *found_tombstone = true  (stop searching)
  //   no entry:   NotFound, *found_tombstone = false (search older tables)
  //
  // *value_out is unchanged unless OK. `found_tombstone` may be null.
  Status Get(std::string_view user_key, SequenceNumber snapshot_seq,
             std::string* value_out, bool* found_tombstone = nullptr) const;

  // Bytes held, for deciding when to flush. Grows in steps of an arena block.
  [[nodiscard]] std::size_t ApproximateMemoryUsage() const noexcept {
    return table_.ApproximateMemoryUsage();
  }

  // Iterates all versions and tombstones in InternalKey order. Must not outlive
  // the MemTable; returned views live as long as the MemTable.
  class Iterator {
   public:
    [[nodiscard]] bool Valid() const noexcept { return it_.Valid(); }
    void SeekToFirst() noexcept { it_.SeekToFirst(); }
    // Moves to the first entry >= the encoded internal key.
    void Seek(std::string_view internal_key) { it_.Seek({internal_key, {}}); }

    // These require Valid().
    void Next() noexcept { it_.Next(); }
    [[nodiscard]] std::string_view key() const noexcept {
      return it_.key().internal_key;
    }
    [[nodiscard]] std::string_view value() const noexcept {
      return it_.key().value;
    }

   private:
    friend class MemTable;
    explicit Iterator(const Table* table) noexcept : it_(table) {}

    Table::Iterator it_;
  };

  // The iterator starts out invalid.
  [[nodiscard]] Iterator NewIterator() const noexcept {
    return Iterator(&table_);
  }

 private:
  Arena arena_;  // Declared first: table_ allocates from it.
  Table table_;
};

}  // namespace lsm
