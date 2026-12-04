#include "lsm/wal.h"

#include <gtest/gtest.h>
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "lsm/coding.h"
#include "lsm/crc32c.h"
#include "lsm/file_util.h"
#include "lsm/limits.h"
#include "lsm/log_record.h"
#include "test_util.h"

namespace lsm {
namespace {

using std::string_literals::operator""s;
using test::ScopedFileSizeLimit;
using test::TempDir;

std::string ReadAll(const std::string& path) {
  std::string contents;
  const Status s = ReadFile(path, &contents);
  EXPECT_TRUE(s.ok()) << s.ToString();
  return contents;
}

std::unique_ptr<WALWriter> CreateWal(const std::string& path) {
  std::unique_ptr<WALWriter> writer;
  const Status s = WALWriter::Create(path, &writer);
  EXPECT_TRUE(s.ok()) << s.ToString();
  return writer;
}

TEST(LogRecordTest, RoundTripWithArbitraryType) {
  std::string buf;
  AppendLogRecord(&buf, 0x7F, "hello");
  AppendLogRecord(&buf, 0x01, "");
  std::string_view input = buf;

  LogRecordView record;
  ASSERT_TRUE(ParseLogRecord(input, &record));
  EXPECT_TRUE(VerifyLogRecord(record));
  EXPECT_EQ(record.type, 0x7F);
  EXPECT_EQ(record.payload, "hello");
  input.remove_prefix(record.EncodedSize());

  ASSERT_TRUE(ParseLogRecord(input, &record));
  EXPECT_TRUE(VerifyLogRecord(record));
  EXPECT_EQ(record.type, 0x01);
  EXPECT_EQ(record.payload, "");
  input.remove_prefix(record.EncodedSize());
  EXPECT_TRUE(input.empty());
}

TEST(LogRecordTest, DetectsTruncationAndEveryBitFlip) {
  std::string buf;
  AppendLogRecord(&buf, 1, "payload");
  LogRecordView record;
  for (std::size_t n = 0; n < buf.size(); ++n) {
    EXPECT_FALSE(ParseLogRecord(std::string_view(buf).substr(0, n), &record));
  }
  for (std::size_t bit = 0; bit < buf.size() * 8; ++bit) {
    std::string bad = buf;
    bad[bit / 8] = static_cast<char>(bad[bit / 8] ^ (1 << (bit % 8)));
    EXPECT_FALSE(ParseLogRecord(bad, &record) && VerifyLogRecord(record))
        << bit;
  }
}

TEST(WALWriterTest, WritesSpecifiedBytes) {
  const TempDir dir;
  const std::string path = dir.File("1.wal");
  const std::unique_ptr<WALWriter> w = CreateWal(path);
  ASSERT_TRUE(w->Append(0x0102, kTypeValue, "ab", "xyz", false).ok());
  ASSERT_TRUE(w->Append(0x0103, kTypeDeletion, "k", "ignored", false).ok());
  ASSERT_TRUE(w->Close().ok());

  const std::string put =
      "\x15\0\0\0" "\x01" "\x02\x01\0\0\0\0\0\0" "\x02\0\0\0" "ab"
      "\x03\0\0\0" "xyz"s;
  const std::string del =
      "\x11\0\0\0" "\x00" "\x03\x01\0\0\0\0\0\0" "\x01\0\0\0" "k"
      "\0\0\0\0"s;
  std::string expected;
  for (const std::string& body : {put, del}) {
    PutFixed32(&expected,
               crc32c::Mask(crc32c::Value(body.data(), body.size())));
    expected += body;
  }
  EXPECT_EQ(ReadAll(path), expected);
}

TEST(WALWriterTest, BatchWritesTheSameBytesAsSingleAppends) {
  const TempDir dir;
  const std::unique_ptr<WALWriter> single = CreateWal(dir.File("1.wal"));
  ASSERT_TRUE(single->Append(1, kTypeValue, "a", "1", false).ok());
  ASSERT_TRUE(single->Append(2, kTypeDeletion, "b", "", false).ok());
  ASSERT_TRUE(single->Append(5, kTypeValue, "c", "", false).ok());

  const std::unique_ptr<WALWriter> batch = CreateWal(dir.File("2.wal"));
  const std::vector<WALWriteEntry> entries = {{1, kTypeValue, "a", "1"},
                                              {2, kTypeDeletion, "b", "x"},
                                              {5, kTypeValue, "c", ""}};
  ASSERT_TRUE(batch->AppendBatch(entries, true).ok());
  EXPECT_EQ(ReadAll(dir.File("2.wal")), ReadAll(dir.File("1.wal")));
  EXPECT_EQ(batch->bytes_written(), single->bytes_written());
  ASSERT_TRUE(batch->AppendBatch({}, true).ok());  // Nothing to write.
  EXPECT_EQ(ReadAll(dir.File("2.wal")), ReadAll(dir.File("1.wal")));
  EXPECT_EQ(batch->Append(5, kTypeValue, "k", "v", false).code(),
            StatusCode::kInvalidArgument);  // Continues from the batch.
}

TEST(WALWriterTest, InvalidEntryRejectsWholeBatch) {
  const TempDir dir;
  const std::unique_ptr<WALWriter> w = CreateWal(dir.File("1.wal"));
  for (const auto& bad :
       {std::vector<WALWriteEntry>{{1, kTypeValue, "a", "1"},
                                   {1, kTypeValue, "b", "2"}},
        std::vector<WALWriteEntry>{{1, kTypeValue, "a", "1"},
                                   {2, kTypeValue, "", "2"}},
        std::vector<WALWriteEntry>{{2, kTypeValue, "a", "1"},
                                   {1, kTypeValue, "b", "2"}}}) {
    EXPECT_EQ(w->AppendBatch(bad, false).code(),
              StatusCode::kInvalidArgument);
  }
  EXPECT_TRUE(ReadAll(dir.File("1.wal")).empty());
  EXPECT_TRUE(w->status().ok());
}

TEST(WALWriterTest, CreateRefusesExistingFileAndMissingDirectory) {
  const TempDir dir;
  const std::string path = dir.File("1.wal");
  CreateWal(path);
  std::unique_ptr<WALWriter> w;
  EXPECT_TRUE(WALWriter::Create(path, &w).IsIOError());
  EXPECT_TRUE(WALWriter::Create(dir.File("no/1.wal"), &w).IsIOError());
  EXPECT_TRUE(WALWriter::OpenExisting(dir.File("no.wal"), 0, &w).IsIOError());
  EXPECT_EQ(w, nullptr);
}

TEST(WALWriterTest, RejectsInvalidArgumentsWithoutWritingOrLatching) {
  const TempDir dir;
  const std::string path = dir.File("1.wal");
  const std::unique_ptr<WALWriter> w = CreateWal(path);
  const auto code = [&](SequenceNumber seq, std::string_view key,
                        std::string_view value) {
    return w->Append(seq, kTypeValue, key, value, false).code();
  };
  constexpr StatusCode kBad = StatusCode::kInvalidArgument;
  EXPECT_EQ(code(1, "", "v"), kBad);
  EXPECT_EQ(code(1, std::string(kMaxKeySize + 1, 'k'), "v"), kBad);
  EXPECT_EQ(code(1, "k", std::string(kMaxValueSize + 1, 'v')), kBad);
  EXPECT_EQ(code(0, "k", "v"), kBad);
  EXPECT_EQ(code(kMaxSequenceNumber + 1, "k", "v"), kBad);
  EXPECT_EQ(w->Append(1, static_cast<ValueType>(2), "k", "v", false).code(),
            kBad);
  EXPECT_TRUE(ReadAll(path).empty());

  EXPECT_TRUE(w->status().ok());
  EXPECT_EQ(code(5, "k", "v"), StatusCode::kOk);
  const std::size_t size = ReadAll(path).size();
  EXPECT_EQ(code(5, "k", "v"), kBad);
  EXPECT_EQ(code(4, "k", "v"), kBad);
  EXPECT_EQ(ReadAll(path).size(), size);
  EXPECT_EQ(code(6, "k", "v"), StatusCode::kOk);
}

TEST(WALWriterTest, WriteFailureLatches) {
  if (!std::filesystem::exists("/dev/full")) {
    GTEST_SKIP() << "needs /dev/full";
  }
  std::unique_ptr<WALWriter> w;
  ASSERT_TRUE(WALWriter::OpenExisting("/dev/full", 0, &w).ok());
  const Status first = w->Append(1, kTypeValue, "k", "v", false);
  EXPECT_TRUE(first.IsIOError()) << first.ToString();
  EXPECT_TRUE(w->Append(2, kTypeValue, "k", "v", false).IsIOError());
  // The latched error wins over argument validation.
  EXPECT_TRUE(w->Append(3, kTypeValue, "", "v", false).IsIOError());
  EXPECT_TRUE(w->Sync().IsIOError());
  EXPECT_EQ(w->Close().ToString(), first.ToString());
}

TEST(WALWriterTest, SyncFailureLatches) {
  // /dev/null accepts writes but not fsync.
  std::unique_ptr<WALWriter> w;
  ASSERT_TRUE(WALWriter::OpenExisting("/dev/null", 0, &w).ok());
  ASSERT_TRUE(w->Append(1, kTypeValue, "k", "v", false).ok());
  EXPECT_TRUE(w->Append(2, kTypeValue, "k", "v", true).IsIOError());
  // This write alone would succeed.
  EXPECT_TRUE(w->Append(3, kTypeValue, "k", "v", false).IsIOError());

  ASSERT_TRUE(WALWriter::OpenExisting("/dev/null", 0, &w).ok());
  EXPECT_TRUE(w->Sync().IsIOError());
  EXPECT_TRUE(w->Append(1, kTypeValue, "k", "v", false).IsIOError());
}

TEST(WALWriterTest, PartialWriteLatchesEvenAfterSpaceReturns) {
  const TempDir dir;
  const std::string path = dir.File("1.wal");
  const std::unique_ptr<WALWriter> w = CreateWal(path);
  ASSERT_TRUE(w->Append(1, kTypeValue, "k", "v", true).ok());
  const std::size_t good_size = ReadAll(path).size();
  {
    const ScopedFileSizeLimit limit(good_size + 50);
    EXPECT_TRUE(
        w->Append(2, kTypeValue, "k", std::string(1000, 'v'), false)
            .IsIOError());
  }
  EXPECT_EQ(ReadAll(path).size(), good_size + 50);  // A torn record.
  EXPECT_TRUE(w->Append(3, kTypeValue, "k", "v", false).IsIOError());
  EXPECT_EQ(ReadAll(path).size(), good_size + 50);
}

TEST(WALWriterTest, AppendAfterCloseFails) {
  const TempDir dir;
  const std::unique_ptr<WALWriter> w = CreateWal(dir.File("1.wal"));
  EXPECT_TRUE(w->Close().ok());
  EXPECT_TRUE(w->Close().ok());
  EXPECT_TRUE(w->Append(1, kTypeValue, "k", "v", false).IsIOError());
  EXPECT_TRUE(w->Sync().IsIOError());
}

TEST(FileUtilTest, SyncDirectory) {
  const TempDir dir;
  EXPECT_TRUE(SyncParentDirectory(dir.File("any")).ok());
  EXPECT_TRUE(SyncParentDirectory("relative-name").ok());
  EXPECT_TRUE(SyncDirectory(dir.File("missing")).IsIOError());
}

// ---- Replay ----

using Op = std::tuple<SequenceNumber, ValueType, std::string, std::string>;

struct ReplayResult {
  Status status;
  std::vector<Op> ops;
  SequenceNumber max_sequence = 0;
  std::uint64_t truncated_bytes = 0;
};

ReplayResult Replay(const std::string& path, bool allow_torn_tail) {
  ReplayResult result;
  WALReader reader(path);
  result.status = reader.Replay(
      [&](const WALRecord& r) {
        result.ops.emplace_back(r.sequence, r.type, r.key, r.value);
        return Status::OK();
      },
      allow_torn_tail);
  result.max_sequence = reader.max_sequence();
  result.truncated_bytes = reader.truncated_bytes();
  return result;
}

void WriteAll(const std::string& path, std::string_view contents) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << contents;
  out.close();
  ASSERT_TRUE(out);
}

std::string FlipBit(std::string s, std::size_t bit) {
  s[bit / 8] = static_cast<char>(s[bit / 8] ^ (1 << (bit % 8)));
  return s;
}

std::vector<Op> FiveOps() {
  return {{1, kTypeValue, "alpha", "one"},
          {2, kTypeValue, "beta", ""},
          {3, kTypeDeletion, "alpha", ""},
          {7, kTypeValue, "g\0m"s, "\0v\xFF"s},
          {300, kTypeValue, "delta", "last"}};
}

std::vector<Op> FirstOps(std::size_t n) {
  std::vector<Op> ops = FiveOps();
  ops.resize(n);
  return ops;
}

// Writes `ops` to a new WAL. Returns the offset at which each record ends.
std::vector<std::size_t> WriteOps(const std::string& path,
                                  const std::vector<Op>& ops,
                                  bool sync = false) {
  std::vector<std::size_t> ends;
  const std::unique_ptr<WALWriter> w = CreateWal(path);
  for (const auto& [seq, type, key, value] : ops) {
    EXPECT_TRUE(w->Append(seq, type, key, value, sync).ok());
    ends.push_back(std::filesystem::file_size(path));
  }
  EXPECT_TRUE(w->Close().ok());
  return ends;
}

// Replays damaged `contents` as a newest and as an older WAL. Expects the first
// `n` ops and a truncation to `valid_size`, or Corruption, respectively.
void ExpectTornTail(const std::string& contents, std::size_t n,
                    std::size_t valid_size) {
  const TempDir dir;
  const std::string path = dir.File("1.wal");
  WriteAll(path, contents);

  const ReplayResult strict = Replay(path, false);
  EXPECT_TRUE(strict.status.IsCorruption());
  EXPECT_EQ(ReadAll(path), contents);

  const ReplayResult lenient = Replay(path, true);
  EXPECT_TRUE(lenient.status.ok()) << lenient.status.ToString();
  EXPECT_EQ(lenient.ops, FirstOps(n));
  EXPECT_EQ(lenient.truncated_bytes, contents.size() - valid_size);
  EXPECT_EQ(ReadAll(path), contents.substr(0, valid_size));

  // The repaired file is fully valid.
  const ReplayResult again = Replay(path, false);
  EXPECT_TRUE(again.status.ok()) << again.status.ToString();
  EXPECT_EQ(again.ops, FirstOps(n));
}

void ExpectCorruptionUntouched(const std::string& contents) {
  const TempDir dir;
  const std::string path = dir.File("1.wal");
  WriteAll(path, contents);
  EXPECT_TRUE(Replay(path, false).status.IsCorruption());
  EXPECT_TRUE(Replay(path, true).status.IsCorruption());
  EXPECT_EQ(ReadAll(path), contents);
}

class WALReplayTest : public ::testing::Test {
 protected:
  WALReplayTest() : path_(dir_.File("1.wal")) {
    ends_ = WriteOps(path_, FiveOps());
    contents_ = ReadAll(path_);
  }

  TempDir dir_;
  std::string path_;
  std::vector<std::size_t> ends_;
  std::string contents_;
};

TEST_F(WALReplayTest, RoundTrip) {
  for (const bool allow_torn_tail : {false, true}) {
    const ReplayResult r = Replay(path_, allow_torn_tail);
    EXPECT_TRUE(r.status.ok()) << r.status.ToString();
    EXPECT_EQ(r.ops, FiveOps());
    EXPECT_EQ(r.max_sequence, 300U);
    EXPECT_EQ(r.truncated_bytes, 0U);
    EXPECT_EQ(ReadAll(path_), contents_);
  }
}

TEST_F(WALReplayTest, RoundTripSynced) {
  const std::string path = dir_.File("2.wal");
  WriteOps(path, FiveOps(), true);
  EXPECT_EQ(ReadAll(path), contents_);
  EXPECT_EQ(Replay(path, false).ops, FiveOps());
}

TEST_F(WALReplayTest, RoundTripMaximumSizes) {
  const std::string path = dir_.File("2.wal");
  const std::vector<Op> ops = {
      {1, kTypeValue, std::string(kMaxKeySize, 'k'),
       std::string(kMaxValueSize, 'v')},
      {kMaxSequenceNumber, kTypeValue, "small", "x"}};
  WriteOps(path, ops);
  const ReplayResult r = Replay(path, false);
  EXPECT_TRUE(r.status.ok()) << r.status.ToString();
  EXPECT_TRUE(r.ops == ops);  // Not EXPECT_EQ: failure output would be huge.
  EXPECT_EQ(r.max_sequence, kMaxSequenceNumber);
}

TEST_F(WALReplayTest, EmptyFile) {
  const std::string path = dir_.File("2.wal");
  CreateWal(path);
  for (const bool allow_torn_tail : {false, true}) {
    const ReplayResult r = Replay(path, allow_torn_tail);
    EXPECT_TRUE(r.status.ok());
    EXPECT_TRUE(r.ops.empty());
    EXPECT_EQ(r.max_sequence, 0U);
  }
}

TEST_F(WALReplayTest, MissingFileIsIOError) {
  EXPECT_TRUE(Replay(dir_.File("missing.wal"), true).status.IsIOError());
}

TEST_F(WALReplayTest, CallbackErrorStopsReplay) {
  WriteAll(path_, contents_ + "torn");
  int calls = 0;
  WALReader reader(path_);
  const Status s = reader.Replay(
      [&](const WALRecord&) {
        return ++calls == 2 ? Status::InvalidArgument("stop") : Status::OK();
      },
      true);
  EXPECT_EQ(s.code(), StatusCode::kInvalidArgument);
  EXPECT_EQ(calls, 2);
  EXPECT_EQ(ReadAll(path_), contents_ + "torn");
}

// Covers partial headers and partial payloads of every record.
TEST_F(WALReplayTest, TruncationAtEveryByte) {
  for (std::size_t size = 0; size < contents_.size(); ++size) {
    SCOPED_TRACE(size);
    std::size_t n = 0;
    while (n < ends_.size() && ends_[n] <= size) {
      ++n;
    }
    const std::size_t valid = n == 0 ? 0 : ends_[n - 1];
    if (size == valid) {
      // Cut between records: nothing is torn.
      WriteAll(path_, contents_.substr(0, size));
      const ReplayResult r = Replay(path_, false);
      EXPECT_TRUE(r.status.ok());
      EXPECT_EQ(r.ops, FirstOps(n));
    } else {
      ExpectTornTail(contents_.substr(0, size), n, valid);
    }
  }
}

TEST_F(WALReplayTest, EveryBitFlipInLastRecordIsTornTail) {
  for (std::size_t bit = ends_[3] * 8; bit < ends_[4] * 8; ++bit) {
    SCOPED_TRACE(bit);
    ExpectTornTail(FlipBit(contents_, bit), 4, ends_[3]);
  }
}

// Includes flips in Length, after which the next record must be found by scan.
TEST_F(WALReplayTest, EveryBitFlipBeforeLastRecordIsCorruption) {
  for (std::size_t bit = 0; bit < ends_[3] * 8; ++bit) {
    SCOPED_TRACE(bit);
    ExpectCorruptionUntouched(FlipBit(contents_, bit));
  }
}

TEST_F(WALReplayTest, MidLogCorruptionInSecondOfFive) {
  WriteAll(path_, FlipBit(contents_, ends_[0] * 8 + 100));
  const ReplayResult r = Replay(path_, true);
  EXPECT_TRUE(r.status.IsCorruption());
  EXPECT_EQ(r.ops, FirstOps(1));
}

TEST_F(WALReplayTest, GarbageAndZeroTailsAreTruncated) {
  ExpectTornTail(contents_ + "garbage that is longer than a header", 5,
                 contents_.size());
  // Some file systems leave zeros after a crash.
  ExpectTornTail(contents_ + std::string(8192, '\0'), 5, contents_.size());
  ExpectTornTail(contents_ + std::string(8192, '\xFF'), 5, contents_.size());
}

TEST_F(WALReplayTest, AppendAfterTruncation) {
  WriteAll(path_, contents_.substr(0, ends_[2] + 5));
  const ReplayResult torn = Replay(path_, true);
  ASSERT_TRUE(torn.status.ok());
  ASSERT_EQ(torn.max_sequence, 3U);

  std::unique_ptr<WALWriter> w;
  ASSERT_TRUE(WALWriter::OpenExisting(path_, torn.max_sequence, &w).ok());
  EXPECT_EQ(w->Append(3, kTypeValue, "k", "v", false).code(),
            StatusCode::kInvalidArgument);
  ASSERT_TRUE(w->Append(4, kTypeValue, "new", "value", true).ok());
  ASSERT_TRUE(w->Close().ok());

  std::vector<Op> expected = FirstOps(3);
  expected.emplace_back(4, kTypeValue, "new", "value");
  const ReplayResult r = Replay(path_, false);
  EXPECT_TRUE(r.status.ok()) << r.status.ToString();
  EXPECT_EQ(r.ops, expected);
}

TEST_F(WALReplayTest, BogusLength) {
  for (const std::uint32_t length :
       {0U, 1U, 16U, 17U, 0x7FFFFFFFU, 0xFFFFFFFFU}) {
    SCOPED_TRACE(length);
    std::string encoded;
    PutFixed32(&encoded, length);
    std::string last = contents_;
    last.replace(ends_[3] + 4, 4, encoded);
    ExpectTornTail(last, 4, ends_[3]);
    std::string middle = contents_;
    middle.replace(ends_[1] + 4, 4, encoded);
    ExpectCorruptionUntouched(middle);
  }
}

// Payloads that break the WAL rules under a correct CRC.
TEST_F(WALReplayTest, InvalidPayloadsWithValidCrc) {
  const auto payload = [](std::uint64_t seq, std::uint32_t key_len,
                          std::string_view key, std::uint32_t val_len,
                          std::string_view value) {
    std::string p;
    PutFixed64(&p, seq);
    PutFixed32(&p, key_len);
    p += key;
    PutFixed32(&p, val_len);
    p += value;
    return p;
  };
  struct Case {
    const char* name;
    std::uint8_t type;
    std::string payload;
  };
  const std::vector<Case> cases = {
      {"too short", 1, "short"},
      {"empty payload", 1, ""},
      {"key_len too large", 1, payload(301, 100, "k", 1, "v")},
      {"key_len huge", 1, payload(301, 0xFFFFFFFFU, "k", 1, "v")},
      {"val_len too small", 1, payload(301, 1, "k", 0, "v")},
      {"val_len too large", 1, payload(301, 1, "k", 2, "v")},
      {"lengths wrap in 32 bits", 1, payload(301, 3, "kkk", 0xFFFFFFFEU, "")},
      {"empty key", 1, payload(301, 0, "", 1, "v")},
      {"oversized key", 1,
       payload(301, kMaxKeySize + 1, std::string(kMaxKeySize + 1, 'k'), 1,
               "v")},
      {"unknown type", 2, payload(301, 1, "k", 1, "v")},
      {"deletion with value", 0, payload(301, 1, "k", 1, "v")},
      {"repeated sequence", 1, payload(300, 1, "k", 1, "v")},
      {"decreasing sequence", 1, payload(5, 1, "k", 1, "v")},
      {"sequence over 56 bits", 1,
       payload(kMaxSequenceNumber + 1, 1, "k", 1, "v")},
  };
  for (const Case& c : cases) {
    SCOPED_TRACE(c.name);
    std::string contents = contents_;
    AppendLogRecord(&contents, c.type, c.payload);
    ExpectTornTail(contents, 5, contents_.size());
    AppendLogRecord(&contents, 1, payload(302, 1, "k", 1, "v"));
    ExpectCorruptionUntouched(contents);
  }
}

TEST_F(WALReplayTest, PartialWriteFromWriterIsRecovered) {
  const std::string path = dir_.File("2.wal");
  const std::unique_ptr<WALWriter> w = CreateWal(path);
  ASSERT_TRUE(w->Append(1, kTypeValue, "k", "v", true).ok());
  {
    const ScopedFileSizeLimit limit(ReadAll(path).size() + 50);
    ASSERT_TRUE(w->Append(2, kTypeValue, "k", std::string(1000, 'v'), true)
                    .IsIOError());
  }
  const ReplayResult r = Replay(path, true);
  EXPECT_TRUE(r.status.ok()) << r.status.ToString();
  EXPECT_EQ(r.ops, (std::vector<Op>{{1, kTypeValue, "k", "v"}}));
  EXPECT_EQ(r.truncated_bytes, 50U);
}

// A value can hold bytes that look like a WAL record. Intact, they are data.
TEST_F(WALReplayTest, EmbeddedRecordInValue) {
  std::string embedded;
  {
    const std::string other = dir_.File("other.wal");
    WriteOps(other, {{1000, kTypeValue, "inner", "x"}});
    embedded = ReadAll(other);
  }
  const std::string path = dir_.File("2.wal");
  const std::vector<Op> ops = {{1, kTypeValue, "k", "v"},
                               {2, kTypeValue, "outer", embedded + "tail"}};
  WriteOps(path, ops);
  EXPECT_EQ(Replay(path, false).ops, ops);

  // Torn after the embedded record, it cannot be told apart from mid-log
  // corruption, so recovery fails rather than guess.
  const std::string contents = ReadAll(path);
  ExpectCorruptionUntouched(contents.substr(0, contents.size() - 1));
}

// Every append acknowledged before SIGKILL must be replayed, in order.
TEST_F(WALReplayTest, KilledWriterProcess) {
  const std::string path = dir_.File("2.wal");
  int fds[2];
  ASSERT_EQ(::pipe(fds), 0);
  const pid_t child = ::fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    ::close(fds[0]);
    std::unique_ptr<WALWriter> w;
    if (!WALWriter::Create(path, &w).ok()) {
      ::_exit(1);
    }
    for (SequenceNumber seq = 1;; ++seq) {
      if (!w->Append(seq, kTypeValue, "key", std::string(5000, 'v'), false)
               .ok() ||
          ::write(fds[1], "x", 1) != 1) {
        ::_exit(1);
      }
    }
  }
  ::close(fds[1]);
  SequenceNumber acknowledged = 0;
  char byte = 0;
  while (acknowledged < 200 && ::read(fds[0], &byte, 1) == 1) {
    ++acknowledged;
  }
  ASSERT_EQ(::kill(child, SIGKILL), 0);
  int wait_status = 0;
  ASSERT_EQ(::waitpid(child, &wait_status, 0), child);
  ASSERT_TRUE(WIFSIGNALED(wait_status));
  while (::read(fds[0], &byte, 1) == 1) {
    ++acknowledged;
  }
  ::close(fds[0]);

  ASSERT_GE(acknowledged, 200U);
  const ReplayResult r = Replay(path, true);
  ASSERT_TRUE(r.status.ok()) << r.status.ToString();
  EXPECT_GE(r.ops.size(), acknowledged);
  EXPECT_LE(r.ops.size(), acknowledged + 1);
  EXPECT_EQ(r.max_sequence, r.ops.size());
}

}  // namespace
}  // namespace lsm
