#include "lsm/status.h"

#include <string>
#include <string_view>

namespace lsm {
namespace {

// No default case, so -Wall flags any enumerator added without a name.
std::string_view CodeName(StatusCode code) noexcept {
  switch (code) {
    case StatusCode::kOk:
      return "OK";
    case StatusCode::kNotFound:
      return "NotFound";
    case StatusCode::kCorruption:
      return "Corruption";
    case StatusCode::kIOError:
      return "IOError";
    case StatusCode::kInvalidArgument:
      return "InvalidArgument";
  }
  return "Unknown";
}

}  // namespace

std::string Status::ToString() const {
  std::string result(CodeName(code_));
  if (!message_.empty()) {
    result += ": ";
    result += message_;
  }
  return result;
}

}  // namespace lsm
