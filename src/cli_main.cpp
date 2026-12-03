#include <unistd.h>

#include <exception>
#include <iostream>
#include <memory>

#include "lsm/cli.h"
#include "lsm/db.h"

// Exit status: 0 on success, 1 if opening or any piped command failed, 2 for bad
// usage.
int main(int argc, char** argv) {
  if (argc != 2) {
    std::cerr << "usage: " << (argc > 0 ? argv[0] : "lsm_cli")
              << " <db_path>\n";
    return 2;
  }
  try {
    std::unique_ptr<lsm::DB> db;
    const lsm::Status s = lsm::DB::Open(argv[1], {}, &db);
    if (!s.ok()) {
      std::cerr << "cannot open database: " << s.ToString() << '\n';
      return 1;
    }
    const bool interactive = ::isatty(STDIN_FILENO) != 0;
    if (interactive) {
      std::cout << "Type help for commands.\n";
    }
    const bool ok = lsm::RunCommands(*db, std::cin, std::cout, interactive);
    return ok || interactive ? 0 : 1;
  } catch (const std::exception& e) {
    std::cerr << "fatal: " << e.what() << '\n';
    return 1;
  }
}
