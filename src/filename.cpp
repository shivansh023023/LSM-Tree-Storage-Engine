#include "lsm/filename.h"

#include <charconv>
#include <cstddef>
#include <system_error>

namespace lsm {
namespace {

constexpr std::string_view kManifestPrefix = "MANIFEST-";
constexpr std::size_t kMinDigits = 6;

std::string Padded(std::uint64_t number) {
  std::string digits = std::to_string(number);
  if (digits.size() < kMinDigits) {
    digits.insert(0, kMinDigits - digits.size(), '0');
  }
  return digits;
}

bool ParseNumber(std::string_view digits, std::uint64_t* number) noexcept {
  std::uint64_t result = 0;
  const char* const end = digits.data() + digits.size();
  const auto [ptr, error] = std::from_chars(digits.data(), end, result);
  if (digits.empty() || error != std::errc() || ptr != end) {
    return false;
  }
  *number = result;
  return true;
}

bool ParseSuffixed(std::string_view name, std::string_view suffix,
                   std::uint64_t* number) noexcept {
  return name.ends_with(suffix) &&
         ParseNumber(name.substr(0, name.size() - suffix.size()), number);
}

}  // namespace

std::string SSTableFileName(const std::string& dir, std::uint64_t number) {
  return dir + "/" + Padded(number) + ".sst";
}

std::string WALFileName(const std::string& dir, std::uint64_t number) {
  return dir + "/" + Padded(number) + ".wal";
}

std::string ManifestFileName(const std::string& dir, std::uint64_t number) {
  return dir + "/" + std::string(kManifestPrefix) + Padded(number);
}

std::string CurrentFileName(const std::string& dir) { return dir + "/CURRENT"; }

std::string LockFileName(const std::string& dir) { return dir + "/LOCK"; }

std::string TempFileName(const std::string& path) { return path + ".tmp"; }

bool ParseFileName(std::string_view name, FileType* type,
                   std::uint64_t* number) noexcept {
  std::uint64_t parsed = 0;
  FileType result{};
  if (name == "CURRENT") {
    result = FileType::kCurrent;
  } else if (name == "LOCK") {
    result = FileType::kLock;
  } else if (name.ends_with(".tmp")) {
    result = FileType::kTemp;
  } else if (ParseSuffixed(name, ".sst", &parsed)) {
    result = FileType::kSSTable;
  } else if (ParseSuffixed(name, ".wal", &parsed)) {
    result = FileType::kWAL;
  } else if (name.starts_with(kManifestPrefix) &&
             ParseNumber(name.substr(kManifestPrefix.size()), &parsed)) {
    result = FileType::kManifest;
  } else {
    return false;
  }
  *type = result;
  *number = parsed;
  return true;
}

}  // namespace lsm
