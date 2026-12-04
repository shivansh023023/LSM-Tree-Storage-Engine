#include "lsm/db.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <deque>
#include <iterator>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <set>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "lsm/compaction.h"
#include "lsm/db_iterator.h"
#include "lsm/file_util.h"
#include "lsm/filename.h"
#include "lsm/internal_key.h"
#include "lsm/limits.h"
#include "lsm/manifest.h"
#include "lsm/memtable.h"
#include "lsm/sstable.h"
#include "lsm/wal.h"

namespace lsm {
namespace {

// An open SSTable. Once marked obsolete, its file is removed when the last
// reader lets go of it.
class Table {
 public:
  Table(std::string path, std::unique_ptr<SSTableReader> reader)
      : path_(std::move(path)), reader_(std::move(reader)) {}
  ~Table() {
    reader_.reset();
    if (obsolete_.load(std::memory_order_acquire)) {
      // Best effort: Open() removes tables that are not live.
      static_cast<void>(RemoveFileIfExists(path_));
    }
  }
  Table(const Table&) = delete;
  Table& operator=(const Table&) = delete;

  [[nodiscard]] const SSTableReader& reader() const noexcept {
    return *reader_;
  }
  void MarkObsolete() noexcept {
    obsolete_.store(true, std::memory_order_release);
  }

 private:
  const std::string path_;
  std::unique_ptr<SSTableReader> reader_;
  std::atomic<bool> obsolete_{false};
};

// A version with its tables open, in the same order as its files.
struct TableSet {
  std::shared_ptr<const Version> version = std::make_shared<Version>();
  std::array<std::vector<std::shared_ptr<Table>>, kNumLevels> tables;
};

// Everything a read needs, immutable apart from inserts into `mem`.
struct ReadState {
  std::shared_ptr<MemTable> mem;
  std::shared_ptr<MemTable> imm;  // May be null.
  std::shared_ptr<const TableSet> tables;
};

// Iterates the tables of one non-overlapping level, opening an iterator on one
// at a time. The caller keeps `set` alive.
class LevelIterator final : public Iterator {
 public:
  LevelIterator(const TableSet* set, int level)
      : files_(set->version->files(level)),
        tables_(set->tables[static_cast<std::size_t>(level)]) {}

  [[nodiscard]] bool Valid() const override {
    return it_ != nullptr && it_->Valid();
  }
  [[nodiscard]] Status status() const override {
    return it_ != nullptr ? it_->status() : Status::OK();
  }
  void SeekToFirst() override {
    if (OpenTable(0)) {
      it_->SeekToFirst();
      SkipExhausted();
    }
  }
  void Seek(std::string_view target) override {
    const auto file = std::lower_bound(
        files_.begin(), files_.end(), target,
        [](const FileMetaData& f, std::string_view t) {
          return InternalKeyComparator().Compare(f.largest_key, t) < 0;
        });
    if (OpenTable(static_cast<std::size_t>(file - files_.begin()))) {
      it_->Seek(target);
      SkipExhausted();
    }
  }
  void Next() override {
    it_->Next();
    SkipExhausted();
  }
  [[nodiscard]] std::string_view key() const override { return it_->key(); }
  [[nodiscard]] std::string_view value() const override {
    return it_->value();
  }

 private:
  bool OpenTable(std::size_t index) {
    index_ = index;
    it_.reset();
    if (index >= tables_.size()) {
      return false;
    }
    it_ = tables_[index]->reader().NewIterator();
    return true;
  }

  void SkipExhausted() {
    while (!it_->Valid() && it_->status().ok() && OpenTable(index_ + 1)) {
      it_->SeekToFirst();
    }
    // Past the last table, it_ is null and the iterator invalid.
  }

  const Version::Files& files_;
  const std::vector<std::shared_ptr<Table>>& tables_;
  std::size_t index_ = 0;
  std::unique_ptr<Iterator> it_;
};

// Sequence numbers pinned by snapshots.
class SnapshotList {
 public:
  // `last_sequence` is read under the lock, so that a concurrent Oldest() sees
  // either the new pin or a value no greater than it.
  SequenceNumber Pin(const std::atomic<SequenceNumber>& last_sequence) {
    const std::lock_guard lock(mutex_);
    const SequenceNumber seq = last_sequence.load(std::memory_order_acquire);
    pinned_.insert(seq);
    return seq;
  }
  void Unpin(SequenceNumber seq) {
    const std::lock_guard lock(mutex_);
    pinned_.erase(pinned_.find(seq));
  }
  SequenceNumber Oldest(const std::atomic<SequenceNumber>& last_sequence) {
    const std::lock_guard lock(mutex_);
    return pinned_.empty() ? last_sequence.load(std::memory_order_acquire)
                           : *pinned_.begin();
  }

 private:
  std::mutex mutex_;
  std::multiset<SequenceNumber> pinned_;
};

class SnapshotImpl final : public Snapshot {
 public:
  SnapshotImpl(std::shared_ptr<SnapshotList> list,
               const std::atomic<SequenceNumber>& last_sequence)
      : list_(std::move(list)), sequence_(list_->Pin(last_sequence)) {}
  ~SnapshotImpl() override { list_->Unpin(sequence_); }

  [[nodiscard]] SequenceNumber sequence() const noexcept { return sequence_; }

 private:
  const std::shared_ptr<SnapshotList> list_;
  const SequenceNumber sequence_;
};

struct DirectoryEntry {
  std::string path;
  FileType type{};
  std::uint64_t number = 0;
};

// The engine's own files in `dir`.
Status ListDirectory(const std::string& dir,
                     std::vector<DirectoryEntry>* entries) {
  std::error_code error;
  std::filesystem::directory_iterator it(dir, error);
  for (const std::filesystem::directory_iterator end; !error && it != end;
       it.increment(error)) {
    DirectoryEntry entry;
    entry.path = it->path().string();
    if (ParseFileName(it->path().filename().string(), &entry.type,
                      &entry.number)) {
      entries->push_back(std::move(entry));
    }
  }
  return error ? Status::IOError("list " + dir + ": " + error.message())
               : Status::OK();
}

}  // namespace

class DB::Impl {
 public:
  Impl(std::string dir, const Options& options)
      : dir_(std::move(dir)),
        options_(Sanitize(options)),
        picker_(CompactionConfig()) {}
  ~Impl() { Close(); }
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;

  Status Open();
  Status Write(ValueType type, std::string_view key, std::string_view value,
               bool sync);
  Status Get(std::string_view key, std::string* value_out,
             const ReadOptions& opts) const;
  std::unique_ptr<Iterator> NewScanIterator(const ReadOptions& opts) const;
  std::shared_ptr<const Snapshot> GetSnapshot() const {
    return std::make_shared<SnapshotImpl>(snapshots_, last_sequence_);
  }
  Status Flush();
  Status CompactRange();
  Status WaitForBackgroundWork();
  DBStats GetStats() const;

 private:
  // A state and the sequence number to read it at.
  struct View {
    std::shared_ptr<const ReadState> state;
    SequenceNumber sequence = 0;
  };

  // Ensures that writes never wait for a compaction that is not due.
  [[nodiscard]] static Options Sanitize(Options o) {
    o.max_l0_files = std::max<std::size_t>(o.max_l0_files, 1);
    o.l0_stop_writes_trigger =
        std::max(o.l0_stop_writes_trigger, o.max_l0_files);
    return o;
  }

  [[nodiscard]] CompactionOptions CompactionConfig() const {
    CompactionOptions c;
    c.l0_file_trigger = options_.max_l0_files;
    c.l1_max_bytes = options_.l1_max_bytes;
    c.target_file_size = options_.target_file_size;
    c.table.bloom_bits_per_key = options_.bloom_bits_per_key;
    return c;
  }

  // Opening.
  Status RecoverVersions();
  Status ReplayWALs(MemTable* mem, SequenceNumber* last_sequence,
                    std::vector<std::uint64_t>* replayed);
  Status RemoveTempFiles();
  Status RemoveObsoleteFiles();

  void Close();

  // A pending Put, Delete or Flush, owned by the waiting caller.
  struct WriteRequest {
    ValueType type = kTypeValue;
    std::string_view key;
    std::string_view value;
    bool sync = false;
    bool flush = false;  // Rotate the MemTable rather than write.
    std::uint64_t flush_target = 0;  // Set for a flush: rotations_ after it.
    // Guarded by write_mutex_.
    Status status;
    bool done = false;
    std::condition_variable cv;
  };

  // Queues `req`, and returns once it is done. The caller at the front of the
  // queue is the leader: it writes its own request and as many of those behind
  // it as fit into one group, with one WAL write and at most one sync.
  Status Submit(WriteRequest* req);
  // Writes `group` to the WAL and the MemTable. Requires leadership.
  Status WriteGroup(const std::vector<WriteRequest*>& group);

  // These require leadership, and `lock` to hold mutex_. With `force`, rotates
  // a non-empty MemTable whatever its size.
  Status MakeRoom(std::unique_lock<std::mutex>* lock, bool force = false);
  Status Rotate(std::unique_lock<std::mutex>* lock);

  // Background thread.
  void BackgroundLoop();
  Status FlushImmutable();
  Status RunOneCompaction(const Compaction& compaction);
  // The next step of a manual compaction, or nothing when it is complete.
  std::optional<Compaction> NextManualStep();
  // Writes `mem` to a new L0 table, not yet live.
  Status WriteLevel0Table(const MemTable& mem, FileMetaData* file);
  // Call after each committed edit. `newly_obsolete` are WALs that this edit
  // made obsolete; those of the edit before it are removed.
  void RetireWALs(std::vector<std::uint64_t> newly_obsolete);
  // Opens the tables of the current version, sharing those already open.
  Status LoadTables(std::shared_ptr<const TableSet>* result) const;

  // These require mutex_.
  void PublishState();
  void SetError(const Status& s);

  [[nodiscard]] View GetView(const ReadOptions& opts) const;

  const std::string dir_;
  const Options options_;
  FileLock lock_;
  std::unique_ptr<VersionSet> versions_;
  const std::shared_ptr<SSTableReadStats> read_stats_ =
      std::make_shared<SSTableReadStats>();
  // Null when disabled. Compactions bypass it, so as not to evict hot blocks.
  const std::shared_ptr<BlockCache> block_cache_ =
      options_.block_cache_capacity_bytes == 0
          ? nullptr
          : std::make_shared<BlockCache>(options_.block_cache_capacity_bytes);
  const std::shared_ptr<SnapshotList> snapshots_ =
      std::make_shared<SnapshotList>();
  std::atomic<std::uint64_t> wal_bytes_{0};
  std::atomic<std::uint64_t> sstable_bytes_{0};

  // Sequence number of the last visible write.
  std::atomic<SequenceNumber> last_sequence_{0};

  // Guards the write queue, but is not held during I/O. Acquired before
  // mutex_.
  std::mutex write_mutex_;
  std::deque<WriteRequest*> writers_;  // Front: the leader.
  // Used only by the leader.
  std::unique_ptr<WALWriter> wal_;
  SequenceNumber mem_first_sequence_ = 0;  // 0 if mem_ is empty.
  std::atomic<std::uint64_t> wal_syncs_{0};

  // Guards the rest. Never held during I/O.
  mutable std::mutex mutex_;
  std::condition_variable work_cv_;  // Wakes the background thread.
  std::condition_variable done_cv_;  // Signals its progress.
  // Changed only by the leader, so it can read them without the lock.
  std::shared_ptr<MemTable> mem_ = std::make_shared<MemTable>();
  std::uint64_t wal_number_ = 0;
  std::shared_ptr<MemTable> imm_;
  std::uint64_t imm_wal_number_ = 0;
  SequenceNumber imm_last_sequence_ = 0;
  std::uint64_t rotations_ = 0;
  std::uint64_t flushes_ = 0;
  std::shared_ptr<const TableSet> tables_ = std::make_shared<TableSet>();
  std::shared_ptr<const ReadState> state_;
  Status error_;
  bool stop_ = false;
  bool compaction_due_ = false;
  std::uint64_t manual_requested_ = 0;
  std::uint64_t manual_done_ = 0;

  // Used only by Open() and the background thread.
  CompactionPicker picker_;
  std::vector<std::uint64_t> retired_wals_;
  int manual_level_ = 0;  // The next to compact.
  std::uint64_t manual_target_ = 0;

  std::thread background_;
};

// ---- Opening and closing ----

Status DB::Impl::Open() {
  std::error_code error;
  const bool dir_exists = std::filesystem::exists(dir_, error);
  if (error) {
    return Status::IOError("stat " + dir_ + ": " + error.message());
  }
  if (!dir_exists) {
    if (!options_.create_if_missing) {
      return Status::InvalidArgument("database does not exist: " + dir_);
    }
    std::filesystem::create_directories(dir_, error);
    if (error) {
      return Status::IOError("create " + dir_ + ": " + error.message());
    }
    Status s = SyncParentDirectory(dir_);
    if (!s.ok()) {
      return s;
    }
  }

  Status s = lock_.Acquire(LockFileName(dir_));
  if (s.ok()) {
    s = RemoveTempFiles();
  }
  if (s.ok()) {
    s = RecoverVersions();
  }
  SequenceNumber last_sequence = 0;
  std::vector<std::uint64_t> replayed;
  auto recovered = std::make_shared<MemTable>();
  if (s.ok()) {
    s = ReplayWALs(recovered.get(), &last_sequence, &replayed);
  }
  if (!s.ok()) {
    return s;
  }

  VersionEdit edit;
  if (last_sequence > versions_->last_sequence()) {
    FileMetaData file;
    s = WriteLevel0Table(*recovered, &file);
    if (!s.ok()) {
      return s;
    }
    edit.added_files.push_back(std::move(file));
    edit.last_sequence = last_sequence;
  }
  recovered.reset();
  wal_number_ = versions_->NewFileNumber();
  s = WALWriter::Create(WALFileName(dir_, wal_number_), &wal_);
  if (s.ok()) {
    edit.log_number = wal_number_;
    s = versions_->LogAndApply(edit);
  }
  if (!s.ok()) {
    return s;
  }
  // Kept until the next edit, like those of any flush.
  retired_wals_ = std::move(replayed);
  last_sequence_.store(last_sequence, std::memory_order_release);

  s = LoadTables(&tables_);
  if (s.ok()) {
    s = RemoveObsoleteFiles();
  }
  if (!s.ok()) {
    return s;
  }
  PublishState();
  compaction_due_ = options_.enable_compaction;
  background_ = std::thread([this] { BackgroundLoop(); });
  return Status::OK();
}

Status DB::Impl::RecoverVersions() {
  std::error_code error;
  const bool exists = std::filesystem::exists(CurrentFileName(dir_), error);
  if (error) {
    return Status::IOError("stat " + dir_ + ": " + error.message());
  }
  if (exists) {
    return VersionSet::Recover(dir_, &versions_);
  }
  if (!options_.create_if_missing) {
    return Status::InvalidArgument("database does not exist: " + dir_);
  }
  return VersionSet::Create(dir_, &versions_);
}

Status DB::Impl::ReplayWALs(MemTable* mem, SequenceNumber* last_sequence,
                            std::vector<std::uint64_t>* replayed) {
  std::vector<DirectoryEntry> entries;
  Status s = ListDirectory(dir_, &entries);
  if (!s.ok()) {
    return s;
  }
  const std::uint64_t log_number = versions_->log_number();
  for (const DirectoryEntry& e : entries) {
    if (e.type == FileType::kWAL && e.number >= log_number) {
      replayed->push_back(e.number);
    }
  }
  std::sort(replayed->begin(), replayed->end());
  // It was created before the edit that names it.
  if (log_number != 0 &&
      (replayed->empty() || replayed->front() != log_number)) {
    return Status::Corruption("live WAL is missing: " +
                              WALFileName(dir_, log_number));
  }

  const SequenceNumber persisted = versions_->last_sequence();
  *last_sequence = persisted;
  for (const std::uint64_t number : *replayed) {
    const std::string path = WALFileName(dir_, number);
    WALReader reader(path);
    s = reader.Replay(
        [&](const WALRecord& r) {
          if (r.sequence <= persisted) {
            return Status::OK();  // Already in a table.
          }
          // Sequence numbers have no gaps, so one means lost writes.
          if (r.sequence != *last_sequence + 1) {
            return Status::Corruption(path + ": expected sequence " +
                                      std::to_string(*last_sequence + 1) +
                                      ", found " +
                                      std::to_string(r.sequence));
          }
          *last_sequence = r.sequence;
          return mem->Add(r.sequence, r.type, r.key, r.value);
        },
        number == replayed->back());
    if (!s.ok()) {
      return s;
    }
  }
  return Status::OK();
}

Status DB::Impl::RemoveTempFiles() {
  std::vector<DirectoryEntry> entries;
  Status s = ListDirectory(dir_, &entries);
  for (const DirectoryEntry& e : entries) {
    if (s.ok() && e.type == FileType::kTemp) {
      s = RemoveFileIfExists(e.path);
    }
  }
  return s;
}

Status DB::Impl::RemoveObsoleteFiles() {
  std::set<std::uint64_t> live_tables;
  for (int level = 0; level < kNumLevels; ++level) {
    for (const FileMetaData& f : versions_->current()->files(level)) {
      live_tables.insert(f.file_number);
    }
  }
  std::set<std::uint64_t> kept_wals(retired_wals_.begin(),
                                    retired_wals_.end());
  kept_wals.insert(wal_number_);

  std::vector<DirectoryEntry> entries;
  Status s = ListDirectory(dir_, &entries);
  for (const DirectoryEntry& e : entries) {
    bool obsolete = false;
    switch (e.type) {
      case FileType::kSSTable:
        obsolete = !live_tables.contains(e.number);
        break;
      case FileType::kWAL:
        obsolete = !kept_wals.contains(e.number);
        break;
      case FileType::kManifest:
        obsolete = e.number != versions_->manifest_number();
        break;
      case FileType::kTemp:
        obsolete = true;
        break;
      case FileType::kCurrent:
      case FileType::kLock:
        break;
    }
    if (s.ok() && obsolete) {
      s = RemoveFileIfExists(e.path);
    }
  }
  return s;
}

void DB::Impl::Close() {
  if (background_.joinable()) {
    {
      const std::lock_guard lock(mutex_);
      stop_ = true;
    }
    work_cv_.notify_all();
    background_.join();
  }
  if (wal_ != nullptr) {
    // Writes that asked for durability already have it, so there is nobody to
    // report a failure to.
    static_cast<void>(wal_->Sync());
    static_cast<void>(wal_->Close());
  }
}

// ---- Writing ----

Status DB::Impl::Write(ValueType type, std::string_view key,
                       std::string_view value, bool sync) {
  if (key.empty() || key.size() > kMaxKeySize) {
    return Status::InvalidArgument("key empty or too large");
  }
  if (value.size() > kMaxValueSize) {
    return Status::InvalidArgument("value too large");
  }
  WriteRequest req;
  req.type = type;
  req.key = key;
  req.value = value;
  req.sync = sync;
  return Submit(&req);
}

Status DB::Impl::Submit(WriteRequest* req) {
  std::unique_lock write_lock(write_mutex_);
  writers_.push_back(req);
  req->cv.wait(write_lock,
               [&] { return req->done || writers_.front() == req; });
  if (req->done) {
    return req->status;  // Written by a leader.
  }

  // The leader. Others may queue up while it works without the lock.
  write_lock.unlock();
  Status s;
  {
    std::unique_lock lock(mutex_);
    s = MakeRoom(&lock, req->flush);
    req->flush_target = rotations_;
  }
  std::vector<WriteRequest*> group = {req};
  if (s.ok() && !req->flush) {
    // At most about 1 MiB, so that the leader's own write is not delayed for
    // long. A write that need not sync never waits for one that does.
    constexpr std::size_t kMaxGroupBytes = std::size_t{1} << 20;
    std::size_t bytes = req->key.size() + req->value.size();
    write_lock.lock();
    for (auto it = std::next(writers_.begin()); it != writers_.end(); ++it) {
      const WriteRequest* next = *it;
      bytes += next->key.size() + next->value.size();
      if (next->flush || (next->sync && !req->sync) ||
          bytes > kMaxGroupBytes) {
        break;
      }
      group.push_back(*it);
    }
    write_lock.unlock();
    s = WriteGroup(group);
  }

  write_lock.lock();
  for (WriteRequest* member : group) {
    // The group is the front of the queue.
    assert(writers_.front() == member);
    writers_.pop_front();
    member->status = s;
    member->done = true;
    if (member != req) {
      member->cv.notify_one();
    }
  }
  if (!writers_.empty()) {
    writers_.front()->cv.notify_one();  // The next leader.
  }
  return s;
}

Status DB::Impl::WriteGroup(const std::vector<WriteRequest*>& group) {
  // Only leaders change it.
  const SequenceNumber first =
      last_sequence_.load(std::memory_order_relaxed) + 1;
  if (kMaxSequenceNumber - first + 1 < group.size()) {
    return Status::InvalidArgument("out of sequence numbers");
  }
  std::vector<WALWriteEntry> entries;
  entries.reserve(group.size());
  bool sync = false;
  for (std::size_t i = 0; i < group.size(); ++i) {
    const WriteRequest& w = *group[i];
    entries.push_back({first + i, w.type, w.key, w.value});
    sync = sync || w.sync;
  }
  const std::uint64_t before = wal_->bytes_written();
  Status s = wal_->AppendBatch(entries, sync);
  wal_bytes_.fetch_add(wal_->bytes_written() - before,
                       std::memory_order_relaxed);
  if (s.ok() && sync) {
    wal_syncs_.fetch_add(1, std::memory_order_relaxed);
  }
  for (std::size_t i = 0; s.ok() && i < entries.size(); ++i) {
    s = mem_->Add(entries[i].sequence, entries[i].type, entries[i].key,
                  entries[i].value);
  }
  if (!s.ok()) {
    const std::lock_guard lock(mutex_);
    SetError(s);
    return s;
  }
  if (mem_first_sequence_ == 0) {
    mem_first_sequence_ = first;
  }
  // Readers see the whole group at once.
  last_sequence_.store(entries.back().sequence, std::memory_order_release);
  return Status::OK();
}

Status DB::Impl::MakeRoom(std::unique_lock<std::mutex>* lock, bool force) {
  while (true) {
    if (!error_.ok()) {
      return error_;
    }
    if (mem_first_sequence_ == 0 ||
        (!force &&
         mem_->ApproximateMemoryUsage() < options_.write_buffer_size)) {
      return Status::OK();
    }
    // A flush waits only for the previous one.
    const bool l0_full = !force && options_.enable_compaction &&
                         tables_->version->files(0).size() >=
                             options_.l0_stop_writes_trigger;
    if (imm_ != nullptr || l0_full) {
      done_cv_.wait(*lock);
      continue;
    }
    return Rotate(lock);
  }
}

Status DB::Impl::Rotate(std::unique_lock<std::mutex>* lock) {
  assert(imm_ == nullptr);
  // Only the leader sets imm_, so it stays null while mutex_ is released.
  lock->unlock();
  const std::uint64_t number = versions_->NewFileNumber();
  std::unique_ptr<WALWriter> wal;
  auto mem = std::make_shared<MemTable>();
  // Replay tolerates a torn tail only in the newest WAL.
  Status s = wal_->Sync();
  if (s.ok()) {
    s = wal_->Close();
  }
  if (s.ok()) {
    s = WALWriter::Create(WALFileName(dir_, number), &wal);
  }
  lock->lock();
  if (!s.ok()) {
    SetError(s);
    return s;
  }
  wal_ = std::move(wal);
  imm_ = std::move(mem_);
  imm_wal_number_ = wal_number_;
  imm_last_sequence_ = last_sequence_.load(std::memory_order_relaxed);
  mem_ = std::move(mem);
  mem_first_sequence_ = 0;
  wal_number_ = number;
  ++rotations_;
  PublishState();
  work_cv_.notify_all();
  return Status::OK();
}

Status DB::Impl::Flush() {
  WriteRequest req;
  req.flush = true;
  Status s = Submit(&req);
  if (!s.ok()) {
    return s;
  }
  std::unique_lock lock(mutex_);
  done_cv_.wait(lock,
                [&] { return flushes_ >= req.flush_target || !error_.ok(); });
  return flushes_ >= req.flush_target ? Status::OK() : error_;
}

Status DB::Impl::CompactRange() {
  Status s = Flush();
  if (!s.ok()) {
    return s;
  }
  std::unique_lock lock(mutex_);
  const std::uint64_t target = ++manual_requested_;
  work_cv_.notify_all();
  done_cv_.wait(lock, [&] { return manual_done_ >= target || !error_.ok(); });
  return manual_done_ >= target ? Status::OK() : error_;
}

Status DB::Impl::WaitForBackgroundWork() {
  std::unique_lock lock(mutex_);
  done_cv_.wait(lock, [&] {
    return !error_.ok() ||
           (imm_ == nullptr && !compaction_due_ &&
            manual_done_ == manual_requested_);
  });
  return error_;
}

// ---- Reading ----

DB::Impl::View DB::Impl::GetView(const ReadOptions& opts) const {
  View view;
  const std::lock_guard lock(mutex_);
  // Under the lock, the state holds every write up to this sequence number, and
  // any compaction that can drop versions below it is in a later state.
  view.sequence = last_sequence_.load(std::memory_order_acquire);
  view.state = state_;
  if (opts.snapshot != nullptr) {
    view.sequence =
        static_cast<const SnapshotImpl&>(*opts.snapshot).sequence();
  }
  return view;
}

Status DB::Impl::Get(std::string_view key, std::string* value_out,
                     const ReadOptions& opts) const {
  const View view = GetView(opts);
  const ReadState& state = *view.state;
  bool tombstone = false;
  // Whether the search is over.
  const auto decided = [&](const Status& s) {
    return !s.IsNotFound() || tombstone;
  };

  for (const MemTable* mem : {state.mem.get(), state.imm.get()}) {
    if (mem != nullptr) {
      Status s = mem->Get(key, view.sequence, value_out, &tombstone);
      if (decided(s)) {
        return s;
      }
    }
  }
  const Version& version = *state.tables->version;
  for (int level = 0; level < kNumLevels; ++level) {
    const Version::Files& files = version.files(level);
    const auto& tables = state.tables->tables[static_cast<std::size_t>(level)];
    // L0 files overlap, so all may hold the key. Deeper, at most one does.
    std::size_t i = 0;
    if (level > 0) {
      i = static_cast<std::size_t>(
          std::lower_bound(files.begin(), files.end(), key,
                           [](const FileMetaData& f, std::string_view k) {
                             return f.largest_user_key() < k;
                           }) -
          files.begin());
    }
    const std::size_t end =
        level == 0 ? files.size() : std::min(i + 1, files.size());
    for (; i < end; ++i) {
      if (!files[i].Overlaps(key, key)) {
        continue;
      }
      Status s =
          tables[i]->reader().Get(key, view.sequence, value_out, &tombstone);
      if (decided(s)) {
        return s;
      }
    }
  }
  return Status::NotFound();
}

std::unique_ptr<Iterator> DB::Impl::NewScanIterator(
    const ReadOptions& opts) const {
  const View view = GetView(opts);
  const ReadState& state = *view.state;
  std::vector<std::unique_ptr<Iterator>> children;
  children.push_back(state.mem->NewUniqueIterator());
  if (state.imm != nullptr) {
    children.push_back(state.imm->NewUniqueIterator());
  }
  for (const auto& table : state.tables->tables[0]) {
    children.push_back(table->reader().NewIterator());
  }
  for (int level = 1; level < kNumLevels; ++level) {
    if (!state.tables->version->files(level).empty()) {
      children.push_back(
          std::make_unique<LevelIterator>(state.tables.get(), level));
    }
  }
  return NewDBIterator(NewMergingIterator(std::move(children)), view.sequence,
                       view.state);
}

DBStats DB::Impl::GetStats() const {
  DBStats stats;
  std::shared_ptr<const ReadState> state;
  {
    const std::lock_guard lock(mutex_);
    state = state_;
  }
  for (int level = 0; level < kNumLevels; ++level) {
    stats.num_files_per_level[static_cast<std::size_t>(level)] =
        state->tables->version->files(level).size();
    stats.total_sstable_bytes += state->tables->version->LevelBytes(level);
  }
  stats.memtable_bytes = state->mem->ApproximateMemoryUsage();
  if (state->imm != nullptr) {
    stats.memtable_bytes += state->imm->ApproximateMemoryUsage();
  }
  stats.wal_bytes_written = wal_bytes_.load(std::memory_order_relaxed);
  stats.wal_sync_count = wal_syncs_.load(std::memory_order_relaxed);
  stats.sstable_bytes_written = sstable_bytes_.load(std::memory_order_relaxed);
  stats.bloom_filter_skips =
      read_stats_->bloom_filter_skips.load(std::memory_order_relaxed);
  stats.data_block_reads =
      read_stats_->data_block_reads.load(std::memory_order_relaxed);
  if (block_cache_ != nullptr) {
    stats.block_cache_hits = block_cache_->hits();
    stats.block_cache_misses = block_cache_->misses();
  }
  return stats;
}

// ---- Background work ----

void DB::Impl::BackgroundLoop() {
  std::unique_lock lock(mutex_);
  while (true) {
    work_cv_.wait(lock, [&] {
      return stop_ ||
             (error_.ok() && (imm_ != nullptr || compaction_due_ ||
                              manual_done_ < manual_requested_));
    });
    if (!error_.ok()) {
      return;  // Only reached once stopping.
    }
    // Flushes come first, and are completed even when stopping.
    Status s;
    if (imm_ != nullptr) {
      lock.unlock();
      s = FlushImmutable();
      lock.lock();
    } else if (stop_) {
      return;
    } else {
      const bool manual = manual_done_ < manual_requested_;
      if (manual && manual_level_ == 0) {
        // Requests made once it is under way need another pass.
        manual_target_ = manual_requested_;
      }
      lock.unlock();
      const std::optional<Compaction> compaction =
          manual ? NextManualStep() : picker_.Pick(versions_->current());
      if (compaction) {
        s = RunOneCompaction(*compaction);
      }
      lock.lock();
      if (!compaction) {
        if (manual) {
          manual_done_ = manual_target_;
          manual_level_ = 0;
        } else {
          compaction_due_ = false;
        }
      }
    }
    if (!s.ok()) {
      SetError(s);
    }
    done_cv_.notify_all();
  }
}

Status DB::Impl::FlushImmutable() {
  std::shared_ptr<MemTable> imm;
  VersionEdit edit;
  std::uint64_t imm_wal = 0;
  {
    const std::lock_guard lock(mutex_);
    imm = imm_;
    imm_wal = imm_wal_number_;
    // Its successor: there is no further rotation until imm_ is null.
    edit.log_number = wal_number_;
    edit.last_sequence = imm_last_sequence_;
  }
  FileMetaData file;
  Status s = WriteLevel0Table(*imm, &file);
  if (!s.ok()) {
    return s;
  }
  edit.added_files.push_back(std::move(file));
  s = versions_->LogAndApply(edit);
  if (!s.ok()) {
    return s;
  }
  RetireWALs({imm_wal});
  std::shared_ptr<const TableSet> tables;
  s = LoadTables(&tables);
  if (!s.ok()) {
    return s;
  }
  const std::lock_guard lock(mutex_);
  tables_ = std::move(tables);
  imm_.reset();
  ++flushes_;
  compaction_due_ = options_.enable_compaction;
  PublishState();
  return Status::OK();
}

Status DB::Impl::WriteLevel0Table(const MemTable& mem, FileMetaData* file) {
  file->level = 0;
  file->file_number = versions_->NewFileNumber();
  const std::string path = SSTableFileName(dir_, file->file_number);
  const std::string temp = TempFileName(path);
  std::unique_ptr<SSTableBuilder> builder;
  Status s = SSTableBuilder::Create(temp, CompactionConfig().table, &builder);
  if (!s.ok()) {
    return s;
  }
  MemTable::Iterator it = mem.NewIterator();
  for (it.SeekToFirst(); s.ok() && it.Valid(); it.Next()) {
    s = builder->Add(it.key(), it.value());
  }
  if (s.ok()) {
    s = builder->Finish();
  }
  if (s.ok()) {
    s = RenameFile(temp, path);
  }
  if (s.ok()) {
    s = SyncDirectory(dir_);
  }
  if (!s.ok()) {
    // Not live yet. Best effort: Open() removes whatever is left.
    builder->Abandon();
    static_cast<void>(RemoveFileIfExists(temp));
    static_cast<void>(RemoveFileIfExists(path));
    return s;
  }
  file->file_size = builder->file_size();
  file->smallest_key = builder->smallest_key();
  file->largest_key = builder->largest_key();
  sstable_bytes_.fetch_add(file->file_size, std::memory_order_relaxed);
  return Status::OK();
}

Status DB::Impl::RunOneCompaction(const Compaction& compaction) {
  CompactionStats stats;
  std::set<std::uint64_t> inputs;
  Status s = RunCompaction(
      compaction, snapshots_->Oldest(last_sequence_), CompactionConfig(),
      versions_.get(), &stats,
      [&](const FileMetaData& f) { inputs.insert(f.file_number); });
  if (!s.ok()) {
    return s;
  }
  sstable_bytes_.fetch_add(stats.bytes_written, std::memory_order_relaxed);
  RetireWALs({});
  std::shared_ptr<const TableSet> tables;
  s = LoadTables(&tables);
  if (!s.ok()) {
    return s;  // Reads go on with the inputs, which are still in place.
  }
  // Released after the lock, since that may remove files.
  std::shared_ptr<const TableSet> old;
  std::shared_ptr<const ReadState> old_state;
  const std::lock_guard lock(mutex_);
  old = std::exchange(tables_, std::move(tables));
  old_state = state_;
  for (int level = 0; level < kNumLevels; ++level) {
    const Version::Files& files = old->version->files(level);
    for (std::size_t i = 0; i < files.size(); ++i) {
      if (inputs.contains(files[i].file_number)) {
        old->tables[static_cast<std::size_t>(level)][i]->MarkObsolete();
      }
    }
  }
  compaction_due_ = options_.enable_compaction;
  PublishState();
  return Status::OK();
}

std::optional<Compaction> DB::Impl::NextManualStep() {
  std::shared_ptr<const Version> version = versions_->current();
  int deepest = 1;
  for (int level = 1; level < kNumLevels; ++level) {
    if (!version->files(level).empty()) {
      deepest = level;
    }
  }
  while (manual_level_ < deepest) {
    Compaction c;
    c.level = manual_level_++;
    c.inputs = version->files(c.level);
    if (c.inputs.empty()) {
      continue;
    }
    std::string_view lo = c.inputs.front().smallest_user_key();
    std::string_view hi = c.inputs.front().largest_user_key();
    for (const FileMetaData& f : c.inputs) {
      lo = std::min(lo, f.smallest_user_key());
      hi = std::max(hi, f.largest_user_key());
    }
    c.next_inputs = version->Overlapping(c.output_level(), lo, hi);
    c.version = std::move(version);
    return c;
  }
  return std::nullopt;
}

void DB::Impl::RetireWALs(std::vector<std::uint64_t> newly_obsolete) {
  for (const std::uint64_t number : retired_wals_) {
    // Best effort: Open() removes WALs that are not live.
    static_cast<void>(RemoveFileIfExists(WALFileName(dir_, number)));
  }
  retired_wals_ = std::move(newly_obsolete);
}

Status DB::Impl::LoadTables(std::shared_ptr<const TableSet>* result) const {
  // Only Open() and the background thread change tables_, and only they call
  // this, so it can be read without the lock.
  std::unordered_map<std::uint64_t, std::shared_ptr<Table>> open;
  for (int level = 0; level < kNumLevels; ++level) {
    const Version::Files& files = tables_->version->files(level);
    for (std::size_t i = 0; i < files.size(); ++i) {
      open[files[i].file_number] =
          tables_->tables[static_cast<std::size_t>(level)][i];
    }
  }
  auto set = std::make_shared<TableSet>();
  set->version = versions_->current();
  for (int level = 0; level < kNumLevels; ++level) {
    for (const FileMetaData& f : set->version->files(level)) {
      std::shared_ptr<Table>& table = open[f.file_number];
      if (table == nullptr) {
        const std::string path = SSTableFileName(dir_, f.file_number);
        std::unique_ptr<SSTableReader> reader;
        Status s = SSTableReader::Open(path, &reader, read_stats_,
                                       block_cache_, f.file_number);
        if (!s.ok()) {
          return s;
        }
        table = std::make_shared<Table>(path, std::move(reader));
      }
      set->tables[static_cast<std::size_t>(level)].push_back(table);
    }
  }
  *result = std::move(set);
  return Status::OK();
}

void DB::Impl::PublishState() {
  auto state = std::make_shared<ReadState>();
  state->mem = mem_;
  state->imm = imm_;
  state->tables = tables_;
  state_ = std::move(state);
}

void DB::Impl::SetError(const Status& s) {
  if (error_.ok()) {
    error_ = s;
  }
  done_cv_.notify_all();
}

// ---- DB ----

DB::DB(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
DB::~DB() = default;

Status DB::Open(const std::filesystem::path& dir, const Options& options,
                std::unique_ptr<DB>* db_out) {
  auto impl = std::make_unique<Impl>(dir.string(), options);
  Status s = impl->Open();
  if (s.ok()) {
    db_out->reset(new DB(std::move(impl)));
  }
  return s;
}

Status DB::Put(std::string_view key, std::string_view value,
               const WriteOptions& opts) {
  return impl_->Write(kTypeValue, key, value, opts.sync);
}

Status DB::Delete(std::string_view key, const WriteOptions& opts) {
  return impl_->Write(kTypeDeletion, key, {}, opts.sync);
}

Status DB::Get(std::string_view key, std::string* value_out,
               const ReadOptions& opts) {
  return impl_->Get(key, value_out, opts);
}

std::unique_ptr<Iterator> DB::NewScanIterator(const ReadOptions& opts) {
  return impl_->NewScanIterator(opts);
}

std::shared_ptr<const Snapshot> DB::GetSnapshot() {
  return impl_->GetSnapshot();
}

Status DB::Flush() { return impl_->Flush(); }
Status DB::CompactRange() { return impl_->CompactRange(); }
Status DB::WaitForBackgroundWork() { return impl_->WaitForBackgroundWork(); }
DBStats DB::GetStats() const { return impl_->GetStats(); }

}  // namespace lsm
