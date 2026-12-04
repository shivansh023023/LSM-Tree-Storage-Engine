#pragma once

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#include "lsm/iterator.h"
#include "lsm/options.h"
#include "lsm/status.h"

namespace lsm {

// A fixed point in the write history. The versions it can read are kept until
// it is destroyed. Only valid with the DB that created it.
class Snapshot {
 public:
  virtual ~Snapshot() = default;
  Snapshot(const Snapshot&) = delete;
  Snapshot& operator=(const Snapshot&) = delete;

 protected:
  Snapshot() = default;
};

// A persistent, ordered key-value store. Thread-safe. Every live table is kept
// open, so the limit on open files bounds the size of a database.
//
// Keys are 1 byte to 64 KiB and values up to 64 MiB; anything else is
// InvalidArgument.
//
// After a failed WAL write, flush or compaction, all writes fail with that error
// until the DB is reopened, while reads go on. Whether the write that failed is
// on disk is then unknown.
class DB {
 public:
  // Opens the database in `dir` and recovers its state. IOError if it is already
  // open, Corruption if it is damaged, and InvalidArgument if it does not exist
  // and may not be created.
  static Status Open(const std::filesystem::path& dir, const Options& options,
                     std::unique_ptr<DB>* db_out);

  // Completes any running flush or compaction and syncs the WAL. Iterators must
  // be destroyed first, and no other call may be in progress.
  ~DB();
  DB(const DB&) = delete;
  DB& operator=(const DB&) = delete;

  // Concurrent writes are combined into one WAL write and at most one sync,
  // which is made before any of them returns if any asked for it.
  Status Put(std::string_view key, std::string_view value,
             const WriteOptions& opts = {});
  Status Delete(std::string_view key, const WriteOptions& opts = {});
  // NotFound, leaving `value_out` unchanged, if the key is not live.
  Status Get(std::string_view key, std::string* value_out,
             const ReadOptions& opts = {});

  // Iterates live data in key order as of now, or of the given snapshot, whatever
  // is written later. Yields and seeks by user key. Holds on to the files and
  // memory that it reads until destroyed.
  [[nodiscard]] std::unique_ptr<Iterator> NewScanIterator(
      const ReadOptions& opts = {});

  [[nodiscard]] std::shared_ptr<const Snapshot> GetSnapshot();

  // Writes the MemTable out to a table, and waits for it.
  Status Flush();
  // Flushes, then merges every level into the deepest one in use (at least L1),
  // and waits for it.
  Status CompactRange();
  // Waits until no flush or automatic compaction is due or running.
  Status WaitForBackgroundWork();

  [[nodiscard]] DBStats GetStats() const;

 private:
  class Impl;
  explicit DB(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;
};

}  // namespace lsm
