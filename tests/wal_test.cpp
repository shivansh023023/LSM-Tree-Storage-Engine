#include "lsm/wal.h"

#include <gtest/gtest.h>
#include <sys/resource.h>

#include <csignal>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#include "lsm/coding.h"
#include "lsm/crc32c.h"
#include "lsm/file_util.h"
#include "lsm/limits.h"
#include "lsm/log_record.h"
#include "test_util.h"

namespace lsm {
namespace {

using std::string_literals::operator""s;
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

// Limits file sizes for this process, so that a write is cut short.
class ScopedFileSizeLimit {
 public:
  explicit ScopedFileSizeLimit(rlim_t bytes)
      : old_handler_(std::signal(SIGXFSZ, SIG_IGN)) {
    EXPECT_EQ(::getrlimit(RLIMIT_FSIZE, &old_limit_), 0);
    rlimit limit = old_limit_;
    limit.rlim_cur = bytes;
    EXPECT_EQ(::setrlimit(RLIMIT_FSIZE, &limit), 0);
  }
  ~ScopedFileSizeLimit() {
    EXPECT_EQ(::setrlimit(RLIMIT_FSIZE, &old_limit_), 0);
    std::signal(SIGXFSZ, old_handler_);
  }
  ScopedFileSizeLimit(const ScopedFileSizeLimit&) = delete;
  ScopedFileSizeLimit& operator=(const ScopedFileSizeLimit&) = delete;

 private:
  void (*old_handler_)(int);
  rlimit old_limit_{};
};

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

}  // namespace
}  // namespace lsm
