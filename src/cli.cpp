#include "lsm/cli.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <istream>
#include <limits>
#include <memory>
#include <ostream>
#include <string>
#include <system_error>

#include "lsm/db.h"

namespace lsm {
namespace {

constexpr std::string_view kSpaces = " \t";

constexpr std::string_view kHelp =
    "put <key> <value>          store a value; it may contain spaces\n"
    "get <key>                  print a value\n"
    "del <key>                  delete a key\n"
    "scan [start_key] [limit]   list pairs in key order\n"
    "flush                      write the MemTable to a table\n"
    "compact                    flush and merge all levels\n"
    "stats                      print statistics\n"
    "help                       print this text\n"
    "quit | exit                leave\n";

// Removes and returns the first word, with the spaces before it.
std::string_view TakeWord(std::string_view* line) {
  line->remove_prefix(std::min(line->find_first_not_of(kSpaces), line->size()));
  const std::size_t end = std::min(line->find_first_of(kSpaces), line->size());
  const std::string_view word = line->substr(0, end);
  line->remove_prefix(end);
  return word;
}

bool IsBlank(std::string_view s) {
  return s.find_first_not_of(kSpaces) == std::string_view::npos;
}

// Control characters are escaped, so that stored data cannot drive a terminal.
void PrintEscaped(std::ostream& out, std::string_view s) {
  constexpr std::string_view kHex = "0123456789ABCDEF";
  for (const char c : s) {
    const auto byte = static_cast<unsigned char>(c);
    if (byte < 0x20 || byte == 0x7F) {
      out << "\\x" << kHex[byte >> 4] << kHex[byte & 0xF];
    } else {
      out << c;
    }
  }
}

CommandResult Usage(std::ostream& out, std::string_view usage) {
  out << "usage: " << usage << '\n';
  return CommandResult::kError;
}

// Prints "OK" or the error.
CommandResult Report(std::ostream& out, const Status& s) {
  if (s.ok()) {
    out << "OK\n";
    return CommandResult::kOk;
  }
  out << "error: ";
  PrintEscaped(out, s.ToString());
  out << '\n';
  return CommandResult::kError;
}

CommandResult Put(DB& db, std::string_view args, std::ostream& out) {
  const std::string_view key = TakeWord(&args);
  if (key.empty() || args.empty()) {
    return Usage(out, "put <key> <value>");
  }
  args.remove_prefix(1);  // One separator; the rest is the value.
  return Report(out, db.Put(key, args));
}

CommandResult Get(DB& db, std::string_view args, std::ostream& out) {
  const std::string_view key = TakeWord(&args);
  if (key.empty() || !IsBlank(args)) {
    return Usage(out, "get <key>");
  }
  std::string value;
  const Status s = db.Get(key, &value);
  if (s.IsNotFound()) {
    out << "(not found)\n";
    return CommandResult::kOk;
  }
  if (!s.ok()) {
    return Report(out, s);
  }
  PrintEscaped(out, value);
  out << '\n';
  return CommandResult::kOk;
}

CommandResult Delete(DB& db, std::string_view args, std::ostream& out) {
  const std::string_view key = TakeWord(&args);
  if (key.empty() || !IsBlank(args)) {
    return Usage(out, "del <key>");
  }
  return Report(out, db.Delete(key));
}

CommandResult Scan(DB& db, std::string_view args, std::ostream& out) {
  const std::string_view start = TakeWord(&args);
  const std::string_view limit_text = TakeWord(&args);
  std::uint64_t limit = std::numeric_limits<std::uint64_t>::max();
  const char* const end = limit_text.data() + limit_text.size();
  bool ok = IsBlank(args);
  if (ok && !limit_text.empty()) {
    const auto [ptr, error] = std::from_chars(limit_text.data(), end, limit);
    ok = error == std::errc() && ptr == end;
  }
  if (!ok) {
    return Usage(out, "scan [start_key] [limit]");
  }
  const std::unique_ptr<Iterator> it = db.NewScanIterator();
  if (start.empty()) {
    it->SeekToFirst();
  } else {
    it->Seek(start);
  }
  std::uint64_t count = 0;
  for (; count < limit && it->Valid(); it->Next(), ++count) {
    PrintEscaped(out, it->key());
    out << " => ";
    PrintEscaped(out, it->value());
    out << '\n';
  }
  const Status s = it->status();
  if (!s.ok()) {
    return Report(out, s);
  }
  out << '(' << count << (count == 1 ? " entry" : " entries") << ")\n";
  return CommandResult::kOk;
}

CommandResult Stats(DB& db, std::ostream& out) {
  const DBStats stats = db.GetStats();
  out << "files per level:";
  for (std::size_t level = 0; level < stats.num_files_per_level.size();
       ++level) {
    out << " L" << level << '=' << stats.num_files_per_level[level];
  }
  out << "\nsstable bytes: " << stats.total_sstable_bytes
      << "\nmemtable bytes: " << stats.memtable_bytes
      << "\nwal bytes written: " << stats.wal_bytes_written
      << "\nwal syncs: " << stats.wal_sync_count
      << "\nsstable bytes written: " << stats.sstable_bytes_written
      << "\nbloom filter skips: " << stats.bloom_filter_skips
      << "\ndata block reads: " << stats.data_block_reads
      << "\nblock cache hits: " << stats.block_cache_hits
      << "\nblock cache misses: " << stats.block_cache_misses << '\n';
  return CommandResult::kOk;
}

}  // namespace

CommandResult ExecuteCommand(DB& db, std::string_view line,
                             std::ostream& out) {
  if (line.ends_with('\r')) {
    line.remove_suffix(1);
  }
  const std::string_view command = TakeWord(&line);
  if (command.empty()) {
    return CommandResult::kOk;
  }
  if (command == "put") {
    return Put(db, line, out);
  }
  if (command == "get") {
    return Get(db, line, out);
  }
  if (command == "del") {
    return Delete(db, line, out);
  }
  if (command == "scan") {
    return Scan(db, line, out);
  }

  constexpr std::array<std::string_view, 6> kNoArguments = {
      "flush", "compact", "stats", "help", "quit", "exit"};
  for (const std::string_view name : kNoArguments) {
    if (command == name && !IsBlank(line)) {
      return Usage(out, name);
    }
  }
  if (command == "flush") {
    return Report(out, db.Flush());
  }
  if (command == "compact") {
    return Report(out, db.CompactRange());
  }
  if (command == "stats") {
    return Stats(db, out);
  }
  if (command == "help") {
    out << kHelp;
    return CommandResult::kOk;
  }
  if (command == "quit" || command == "exit") {
    return CommandResult::kQuit;
  }
  out << "unknown command: ";
  PrintEscaped(out, command);
  out << " (try help)\n";
  return CommandResult::kError;
}

bool RunCommands(DB& db, std::istream& in, std::ostream& out,
                 bool interactive) {
  bool all_ok = true;
  std::string line;
  while (true) {
    if (interactive) {
      out << "lsm> " << std::flush;
    }
    if (!std::getline(in, line)) {
      if (interactive) {
        out << '\n';
      }
      return all_ok;
    }
    const CommandResult result = ExecuteCommand(db, line, out);
    out.flush();
    if (result == CommandResult::kQuit) {
      return all_ok;
    }
    all_ok = all_ok && result == CommandResult::kOk;
  }
}

}  // namespace lsm
