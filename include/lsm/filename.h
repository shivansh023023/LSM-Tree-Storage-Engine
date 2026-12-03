#pragma once

#include <cstdint>
#include <string>
#include <string_view>

// Names of the files in a database directory.

namespace lsm {

enum class FileType : std::uint8_t {
  kSSTable,   // <number>.sst
  kWAL,       // <number>.wal
  kManifest,  // MANIFEST-<number>
  kCurrent,   // CURRENT
  kLock,      // LOCK
  kTemp,      // *.tmp
};

[[nodiscard]] std::string SSTableFileName(const std::string& dir,
                                          std::uint64_t number);
[[nodiscard]] std::string WALFileName(const std::string& dir,
                                      std::uint64_t number);
[[nodiscard]] std::string ManifestFileName(const std::string& dir,
                                           std::uint64_t number);
[[nodiscard]] std::string CurrentFileName(const std::string& dir);
[[nodiscard]] std::string LockFileName(const std::string& dir);
[[nodiscard]] std::string TempFileName(const std::string& path);

// Parses a name without its directory. `number` is 0 for types without one.
// Returns false for names the engine does not use.
[[nodiscard]] bool ParseFileName(std::string_view name, FileType* type,
                                 std::uint64_t* number) noexcept;

}  // namespace lsm
