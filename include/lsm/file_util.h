#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "lsm/status.h"

// Thin wrappers over POSIX files. Failures are IOError with path and reason.

namespace lsm {

// Owns a descriptor opened for appending. Not thread-safe.
class AppendFile {
 public:
  AppendFile() = default;
  ~AppendFile();
  AppendFile(const AppendFile&) = delete;
  AppendFile& operator=(const AppendFile&) = delete;

  // Creates a new file; fails if the path exists. The directory entry is not
  // durable until SyncParentDirectory().
  Status Create(const std::string& path);
  // Opens an existing file.
  Status OpenExisting(const std::string& path);

  // Writes all of `data`. On failure, part of it may have been written.
  Status Append(std::string_view data);
  // Never retry a failed Sync: the kernel may have dropped the dirty pages and
  // would then report success.
  Status Sync();
  // Does not sync. OK if not open.
  Status Close();

  [[nodiscard]] bool is_open() const noexcept { return fd_ >= 0; }

 private:
  Status Open(const std::string& path, int extra_flags);

  int fd_ = -1;
  std::string path_;
};

// Owns a descriptor opened for positional reads. Read() is thread-safe.
class RandomAccessFile {
 public:
  RandomAccessFile() = default;
  ~RandomAccessFile();
  RandomAccessFile(const RandomAccessFile&) = delete;
  RandomAccessFile& operator=(const RandomAccessFile&) = delete;

  // Fails unless `path` is a regular file.
  Status Open(const std::string& path);

  // Replaces `*result` with exactly `size` bytes. Corruption if the file ends
  // first.
  Status Read(std::uint64_t offset, std::size_t size,
              std::string* result) const;

  // Size when opened.
  [[nodiscard]] std::uint64_t size() const noexcept { return size_; }
  [[nodiscard]] const std::string& path() const noexcept { return path_; }

 private:
  int fd_ = -1;
  std::uint64_t size_ = 0;
  std::string path_;
};

// An exclusive lock between processes, and between holders in one process.
// Released on destruction; the file is left in place.
class FileLock {
 public:
  FileLock() = default;
  ~FileLock();
  FileLock(const FileLock&) = delete;
  FileLock& operator=(const FileLock&) = delete;

  // Creates the file if needed. Does not wait: IOError if the lock is held.
  Status Acquire(const std::string& path);

 private:
  int fd_ = -1;
};

Status ReadFile(const std::string& path, std::string* contents);

// Replaces `to` if it exists. Durable once the directory is synced.
Status RenameFile(const std::string& from, const std::string& to);
Status RemoveFileIfExists(const std::string& path);

// Truncates and syncs.
Status TruncateFile(const std::string& path, std::uint64_t size);

// Makes creations, renames and deletions in a directory durable.
Status SyncDirectory(const std::string& dir);
Status SyncParentDirectory(const std::string& path);

}  // namespace lsm
