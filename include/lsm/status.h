#pragma once

#include <cstdint>
#include <string>
#include <utility>

namespace lsm {

enum class StatusCode : std::uint8_t {
  kOk = 0,
  kNotFound,
  kCorruption,
  kIOError,
  kInvalidArgument,
};

// Result of an operation that can fail. Nodiscard at class level, so ignoring
// a returned Status is a compile error under -Werror.
class [[nodiscard]] Status {
 public:
  Status() noexcept = default;

  static Status OK() noexcept { return Status(); }
  static Status NotFound(std::string msg = {}) {
    return Status(StatusCode::kNotFound, std::move(msg));
  }
  static Status Corruption(std::string msg = {}) {
    return Status(StatusCode::kCorruption, std::move(msg));
  }
  static Status IOError(std::string msg = {}) {
    return Status(StatusCode::kIOError, std::move(msg));
  }
  static Status InvalidArgument(std::string msg = {}) {
    return Status(StatusCode::kInvalidArgument, std::move(msg));
  }

  [[nodiscard]] bool ok() const noexcept { return code_ == StatusCode::kOk; }
  [[nodiscard]] bool IsNotFound() const noexcept {
    return code_ == StatusCode::kNotFound;
  }
  [[nodiscard]] bool IsCorruption() const noexcept {
    return code_ == StatusCode::kCorruption;
  }
  [[nodiscard]] bool IsIOError() const noexcept {
    return code_ == StatusCode::kIOError;
  }

  [[nodiscard]] StatusCode code() const noexcept { return code_; }
  [[nodiscard]] const std::string& message() const noexcept { return message_; }

  // "<Code>" without a message, "<Code>: <message>" with one.
  [[nodiscard]] std::string ToString() const;

 private:
  Status(StatusCode code, std::string msg) noexcept
      : code_(code), message_(std::move(msg)) {}

  StatusCode code_ = StatusCode::kOk;
  std::string message_;
};

}  // namespace lsm
