#include "lsm/file_util.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <system_error>

namespace lsm {
namespace {

Status PosixError(const char* op, const std::string& path, int err) {
  return Status::IOError(std::string(op) + " " + path + ": " +
                         std::generic_category().message(err));
}

// Closes on scope exit, ignoring errors: for descriptors with no unsynced data.
class ScopedFd {
 public:
  explicit ScopedFd(int fd) noexcept : fd_(fd) {}
  ~ScopedFd() {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }
  ScopedFd(const ScopedFd&) = delete;
  ScopedFd& operator=(const ScopedFd&) = delete;

  [[nodiscard]] int get() const noexcept { return fd_; }

 private:
  int fd_;
};

int OpenRetry(const std::string& path, int flags) {
  int fd = -1;
  do {
    fd = ::open(path.c_str(), flags | O_CLOEXEC, 0644);
  } while (fd < 0 && errno == EINTR);
  return fd;
}

}  // namespace

AppendFile::~AppendFile() {
  if (fd_ >= 0) {
    ::close(fd_);
  }
}

Status AppendFile::Create(const std::string& path) {
  return Open(path, O_CREAT | O_EXCL);
}

Status AppendFile::OpenExisting(const std::string& path) {
  return Open(path, 0);
}

Status AppendFile::Open(const std::string& path, int extra_flags) {
  if (is_open()) {
    return Status::InvalidArgument("file already open: " + path_);
  }
  const int fd = OpenRetry(path, O_WRONLY | O_APPEND | extra_flags);
  if (fd < 0) {
    return PosixError("open", path, errno);
  }
  fd_ = fd;
  path_ = path;
  return Status::OK();
}

Status AppendFile::Append(std::string_view data) {
  if (!is_open()) {
    return Status::IOError("append to closed file");
  }
  while (!data.empty()) {
    const ssize_t n = ::write(fd_, data.data(), data.size());
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return PosixError("write", path_, errno);
    }
    if (n == 0) {
      return Status::IOError("write " + path_ + ": no progress");
    }
    data.remove_prefix(static_cast<std::size_t>(n));
  }
  return Status::OK();
}

Status AppendFile::Sync() {
  if (!is_open()) {
    return Status::IOError("sync of closed file");
  }
  if (::fsync(fd_) != 0) {
    return PosixError("fsync", path_, errno);
  }
  return Status::OK();
}

Status AppendFile::Close() {
  if (!is_open()) {
    return Status::OK();
  }
  // Not retried on EINTR: Linux has already released the descriptor.
  const int result = ::close(fd_);
  fd_ = -1;
  if (result != 0 && errno != EINTR) {
    return PosixError("close", path_, errno);
  }
  return Status::OK();
}

RandomAccessFile::~RandomAccessFile() {
  if (fd_ >= 0) {
    ::close(fd_);
  }
}

Status RandomAccessFile::Open(const std::string& path) {
  if (fd_ >= 0) {
    return Status::InvalidArgument("file already open: " + path_);
  }
  const int fd = OpenRetry(path, O_RDONLY);
  if (fd < 0) {
    return PosixError("open", path, errno);
  }
  struct stat info {};
  if (::fstat(fd, &info) != 0) {
    const int err = errno;
    ::close(fd);
    return PosixError("fstat", path, err);
  }
  if (!S_ISREG(info.st_mode)) {
    ::close(fd);
    return Status::IOError("open " + path + ": not a regular file");
  }
  fd_ = fd;
  size_ = static_cast<std::uint64_t>(info.st_size);
  path_ = path;
  return Status::OK();
}

Status RandomAccessFile::Read(std::uint64_t offset, std::size_t size,
                              std::string* result) const {
  result->clear();
  if (offset > size_ || size > size_ - offset) {
    return Status::Corruption("read past end of " + path_);
  }
  result->resize(size);
  std::size_t done = 0;
  while (done < size) {
    const ssize_t n = ::pread(fd_, result->data() + done, size - done,
                              static_cast<off_t>(offset + done));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      const int err = errno;
      result->clear();
      return PosixError("read", path_, err);
    }
    if (n == 0) {
      result->clear();
      return Status::Corruption("unexpected end of " + path_);
    }
    done += static_cast<std::size_t>(n);
  }
  return Status::OK();
}

FileLock::~FileLock() {
  if (fd_ >= 0) {
    ::close(fd_);
  }
}

Status FileLock::Acquire(const std::string& path) {
  if (fd_ >= 0) {
    return Status::InvalidArgument("lock already held");
  }
  const int fd = OpenRetry(path, O_RDWR | O_CREAT);
  if (fd < 0) {
    return PosixError("open", path, errno);
  }
  int result = 0;
  do {
    result = ::flock(fd, LOCK_EX | LOCK_NB);
  } while (result != 0 && errno == EINTR);
  if (result != 0) {
    const int err = errno;
    ::close(fd);
    return PosixError("lock", path, err);
  }
  fd_ = fd;
  return Status::OK();
}

Status ReadFile(const std::string& path, std::string* contents) {
  contents->clear();
  RandomAccessFile file;
  Status s = file.Open(path);
  if (s.ok()) {
    s = file.Read(0, static_cast<std::size_t>(file.size()), contents);
  }
  return s;
}

Status RenameFile(const std::string& from, const std::string& to) {
  if (std::rename(from.c_str(), to.c_str()) != 0) {
    return PosixError("rename", from, errno);
  }
  return Status::OK();
}

Status RemoveFileIfExists(const std::string& path) {
  if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
    return PosixError("unlink", path, errno);
  }
  return Status::OK();
}

Status TruncateFile(const std::string& path, std::uint64_t size) {
  const ScopedFd fd(OpenRetry(path, O_WRONLY));
  if (fd.get() < 0) {
    return PosixError("open", path, errno);
  }
  int result = 0;
  do {
    result = ::ftruncate(fd.get(), static_cast<off_t>(size));
  } while (result != 0 && errno == EINTR);
  if (result != 0) {
    return PosixError("ftruncate", path, errno);
  }
  if (::fsync(fd.get()) != 0) {
    return PosixError("fsync", path, errno);
  }
  return Status::OK();
}

Status SyncDirectory(const std::string& dir) {
  const ScopedFd fd(OpenRetry(dir, O_RDONLY | O_DIRECTORY));
  if (fd.get() < 0) {
    return PosixError("open", dir, errno);
  }
  if (::fsync(fd.get()) != 0) {
    return PosixError("fsync", dir, errno);
  }
  return Status::OK();
}

Status SyncParentDirectory(const std::string& path) {
  const std::string parent = std::filesystem::path(path).parent_path().string();
  return SyncDirectory(parent.empty() ? "." : parent);
}

}  // namespace lsm
