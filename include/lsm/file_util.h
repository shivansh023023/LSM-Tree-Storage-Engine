#pragma once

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

Status ReadFile(const std::string& path, std::string* contents);

// Truncates and syncs.
Status TruncateFile(const std::string& path, std::uint64_t size);

// Makes creations, renames and deletions in a directory durable.
Status SyncDirectory(const std::string& dir);
Status SyncParentDirectory(const std::string& path);

}  // namespace lsm
