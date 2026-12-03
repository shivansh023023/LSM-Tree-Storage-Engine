#pragma once

#include <cstdint>
#include <iosfwd>
#include <string_view>

namespace lsm {

class DB;

enum class CommandResult : std::uint8_t {
  kOk,
  kError,  // Bad usage or a failed operation, reported on `out`.
  kQuit,
};

// Runs one line of the command language of lsm_cli. Blank lines do nothing.
[[nodiscard]] CommandResult ExecuteCommand(DB& db, std::string_view line,
                                           std::ostream& out);

// Runs commands from `in` until quit or end of input, with a prompt if
// `interactive`. Returns whether every command succeeded.
[[nodiscard]] bool RunCommands(DB& db, std::istream& in, std::ostream& out,
                               bool interactive);

}  // namespace lsm
