#include "lsm/cli.h"

#include <gtest/gtest.h>
#include <sys/wait.h>

#include <cstdlib>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>

#include "lsm/db.h"
#include "lsm/file_util.h"
#include "test_util.h"

namespace lsm {
namespace {

using std::string_literals::operator""s;

class CliTest : public ::testing::Test {
 protected:
  CliTest() {
    const Status s = DB::Open(dir_.File("db"), {}, &db_);
    EXPECT_TRUE(s.ok()) << s.ToString();
  }

  // The output of a command that must give `expected`.
  std::string Run(std::string_view line,
                  CommandResult expected = CommandResult::kOk) {
    std::ostringstream out;
    EXPECT_EQ(ExecuteCommand(*db_, line, out), expected) << line;
    return out.str();
  }
  std::string RunError(std::string_view line) {
    return Run(line, CommandResult::kError);
  }

  test::TempDir dir_;
  std::unique_ptr<DB> db_;
};

TEST_F(CliTest, PutGetDel) {
  EXPECT_EQ(Run("get k"), "(not found)\n");
  EXPECT_EQ(Run("put k hello"), "OK\n");
  EXPECT_EQ(Run("get k"), "hello\n");
  EXPECT_EQ(Run("put k again"), "OK\n");
  EXPECT_EQ(Run("get k"), "again\n");
  EXPECT_EQ(Run("del k"), "OK\n");
  EXPECT_EQ(Run("get k"), "(not found)\n");
  EXPECT_EQ(Run("del k"), "OK\n");
}

TEST_F(CliTest, ValuesKeepTheirSpaces) {
  Run("put a two words");
  EXPECT_EQ(Run("get a"), "two words\n");
  Run("put b  lead and trail ");  // One space separates; the rest is value.
  EXPECT_EQ(Run("get b"), " lead and trail \n");
  Run("put empty ");
  EXPECT_EQ(Run("get empty"), "\n");
}

TEST_F(CliTest, SpacesAroundCommandsAreIgnored) {
  EXPECT_EQ(Run(""), "");
  EXPECT_EQ(Run(" \t "), "");
  EXPECT_EQ(Run("\r"), "");
  EXPECT_EQ(Run("  put   k v\r"), "OK\n");
  EXPECT_EQ(Run("\tget\tk  "), "v\n");
}

TEST_F(CliTest, ControlCharactersAreEscaped) {
  ASSERT_TRUE(db_->Put("k\n"s, "a\0b\x1B[2J\x7F\xC3\xA9"s).ok());
  EXPECT_EQ(Run("scan"),
            "k\\x0A => a\\x00b\\x1B[2J\\x7F\xC3\xA9\n(1 entry)\n");
}

TEST_F(CliTest, Scan) {
  EXPECT_EQ(Run("scan"), "(0 entries)\n");
  for (const char* line : {"put a 1", "put b 2", "put c 3", "put d 4"}) {
    Run(line);
  }
  Run("del b");
  EXPECT_EQ(Run("scan"), "a => 1\nc => 3\nd => 4\n(3 entries)\n");
  EXPECT_EQ(Run("scan b"), "c => 3\nd => 4\n(2 entries)\n");
  EXPECT_EQ(Run("scan a 2"), "a => 1\nc => 3\n(2 entries)\n");
  EXPECT_EQ(Run("scan a 99"), "a => 1\nc => 3\nd => 4\n(3 entries)\n");
  EXPECT_EQ(Run("scan a 0"), "(0 entries)\n");
  EXPECT_EQ(Run("scan z"), "(0 entries)\n");
}

TEST_F(CliTest, FlushCompactStats) {
  Run("put a 1");
  EXPECT_NE(Run("stats").find("L0=0 L1=0"), std::string::npos);
  EXPECT_EQ(Run("flush"), "OK\n");
  EXPECT_NE(Run("stats").find("L0=1 L1=0"), std::string::npos);
  EXPECT_EQ(Run("compact"), "OK\n");
  Run("get a");
  const std::string stats = Run("stats");
  EXPECT_NE(stats.find("L0=0 L1=1"), std::string::npos);
  for (const char* line :
       {"L6=0\n", "sstable bytes: ", "memtable bytes: ",
        "wal bytes written: 27\n", "sstable bytes written: ",
        "bloom filter skips: 0\n", "data block reads: 1\n",
        "block cache hits: 0\n", "block cache misses: 1\n"}) {
    EXPECT_NE(stats.find(line), std::string::npos) << line << stats;
  }
}

TEST_F(CliTest, HelpAndQuit) {
  const std::string help = Run("help");
  for (const char* command : {"put", "get", "del", "scan", "flush", "compact",
                              "stats", "help", "quit", "exit"}) {
    EXPECT_NE(help.find(command), std::string::npos) << command;
  }
  EXPECT_EQ(Run("quit", CommandResult::kQuit), "");
  EXPECT_EQ(Run("exit", CommandResult::kQuit), "");
}

TEST_F(CliTest, UsageErrors) {
  EXPECT_EQ(RunError("put"), "usage: put <key> <value>\n");
  EXPECT_EQ(RunError("put k"), "usage: put <key> <value>\n");
  EXPECT_EQ(RunError("get"), "usage: get <key>\n");
  EXPECT_EQ(RunError("get a b"), "usage: get <key>\n");
  EXPECT_EQ(RunError("del"), "usage: del <key>\n");
  EXPECT_EQ(RunError("del a b"), "usage: del <key>\n");
  for (const char* line :
       {"scan a x", "scan a -1", "scan a 1x", "scan a 1 b",
        "scan a 99999999999999999999999"}) {
    EXPECT_EQ(RunError(line), "usage: scan [start_key] [limit]\n") << line;
  }
  for (const char* name :
       {"flush", "compact", "stats", "help", "quit", "exit"}) {
    EXPECT_EQ(RunError(name + " x"s), "usage: "s + name + "\n");
  }
  EXPECT_EQ(Run("scan"), "(0 entries)\n");  // Nothing was stored.
}

TEST_F(CliTest, UnknownCommand) {
  EXPECT_EQ(RunError("frob k"), "unknown command: frob (try help)\n");
  EXPECT_EQ(RunError("PUT k v"), "unknown command: PUT (try help)\n");
  EXPECT_EQ(RunError("\x1B[2J"), "unknown command: \\x1B[2J (try help)\n");
}

TEST_F(CliTest, EngineErrorsAreReported) {
  EXPECT_EQ(RunError("put " + std::string(100000, 'k') + " v"),
            "error: InvalidArgument: key empty or too large\n");
}

TEST_F(CliTest, RunCommandsUntilQuitOrEnd) {
  std::ostringstream out;
  std::istringstream with_quit("put a 1\nget a\nquit\nput a 2\n");
  EXPECT_TRUE(RunCommands(*db_, with_quit, out, false));
  EXPECT_EQ(out.str(), "OK\n1\n");

  out.str("");
  std::istringstream no_newline("get a");  // Ended by the end of input.
  EXPECT_TRUE(RunCommands(*db_, no_newline, out, true));
  EXPECT_EQ(out.str(), "lsm> 1\nlsm> \n");

  out.str("");
  std::istringstream failing("bogus\nget a\n");  // Goes on after errors.
  EXPECT_FALSE(RunCommands(*db_, failing, out, false));
  EXPECT_EQ(out.str(), "unknown command: bogus (try help)\n1\n");
}

// ---- The program itself ----

class CliProgramTest : public ::testing::Test {
 protected:
  // Runs lsm_cli with piped input. Returns its exit status.
  int Run(const std::string& arguments, std::string_view input) {
    const std::string in = dir_.File("in");
    const std::string out = dir_.File("out");
    std::ofstream(in, std::ios::binary) << input;
    const std::string command = "'" + std::string(LSM_CLI_PATH) + "' " +
                                arguments + " < '" + in + "' > '" + out +
                                "' 2> /dev/null";
    const int status = std::system(command.c_str());
    EXPECT_TRUE(ReadFile(out, &output_).ok());
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  }

  test::TempDir dir_;
  std::string output_;
};

TEST_F(CliProgramTest, PipedCommandsPersistAcrossRuns) {
  const std::string db = "'" + dir_.File("db") + "'";
  EXPECT_EQ(Run(db, "put a hello world\nput b 2\nflush\ndel b\n"), 0);
  EXPECT_EQ(output_, "OK\nOK\nOK\nOK\n");
  EXPECT_EQ(Run(db, "scan\nexit\n"), 0);
  EXPECT_EQ(output_, "a => hello world\n(1 entry)\n");
  EXPECT_EQ(Run(db, ""), 0);
  EXPECT_EQ(output_, "");
}

TEST_F(CliProgramTest, ExitStatus) {
  EXPECT_EQ(Run("'" + dir_.File("db") + "'", "bogus\n"), 1);
  EXPECT_EQ(Run("", ""), 2);
  EXPECT_EQ(Run("a b", ""), 2);
  std::ofstream(dir_.File("file")) << "x";
  EXPECT_EQ(Run("'" + dir_.File("file") + "'", ""), 1);
}

}  // namespace
}  // namespace lsm
