#include <gtest/gtest.h>

#include <utility>

#include "lsm/status.h"

namespace lsm {
namespace {

// Checks the code and that exactly the matching predicate (if any) is true.
void ExpectCode(const Status& s, StatusCode code) {
  EXPECT_EQ(s.code(), code);
  EXPECT_EQ(s.ok(), code == StatusCode::kOk);
  EXPECT_EQ(s.IsNotFound(), code == StatusCode::kNotFound);
  EXPECT_EQ(s.IsCorruption(), code == StatusCode::kCorruption);
  EXPECT_EQ(s.IsIOError(), code == StatusCode::kIOError);
}

TEST(StatusTest, DefaultIsOk) {
  const Status s;
  ExpectCode(s, StatusCode::kOk);
  EXPECT_TRUE(s.message().empty());
}

TEST(StatusTest, OkFactory) {
  const Status s = Status::OK();
  ExpectCode(s, StatusCode::kOk);
  EXPECT_TRUE(s.message().empty());
}

TEST(StatusTest, FactoriesSetCodeAndPredicates) {
  ExpectCode(Status::NotFound(), StatusCode::kNotFound);
  ExpectCode(Status::Corruption(), StatusCode::kCorruption);
  ExpectCode(Status::IOError(), StatusCode::kIOError);
  ExpectCode(Status::InvalidArgument(), StatusCode::kInvalidArgument);
}

TEST(StatusTest, FactoriesKeepMessage) {
  EXPECT_EQ(Status::NotFound("a").message(), "a");
  EXPECT_EQ(Status::Corruption("b").message(), "b");
  EXPECT_EQ(Status::IOError("c").message(), "c");
  EXPECT_EQ(Status::InvalidArgument("d").message(), "d");
}

TEST(StatusTest, ToStringWithoutMessage) {
  EXPECT_EQ(Status::OK().ToString(), "OK");
  EXPECT_EQ(Status::NotFound().ToString(), "NotFound");
  EXPECT_EQ(Status::Corruption().ToString(), "Corruption");
  EXPECT_EQ(Status::IOError().ToString(), "IOError");
  EXPECT_EQ(Status::InvalidArgument().ToString(), "InvalidArgument");
}

TEST(StatusTest, ToStringWithMessage) {
  EXPECT_EQ(Status::NotFound("key foo").ToString(), "NotFound: key foo");
  EXPECT_EQ(Status::Corruption("bad crc").ToString(), "Corruption: bad crc");
  EXPECT_EQ(Status::IOError("disk full").ToString(), "IOError: disk full");
  EXPECT_EQ(Status::InvalidArgument("empty key").ToString(),
            "InvalidArgument: empty key");
}

TEST(StatusTest, CopyAndMovePreserveState) {
  const Status original = Status::IOError("disk full");

  Status copy = original;
  ExpectCode(copy, StatusCode::kIOError);
  EXPECT_EQ(copy.message(), "disk full");
  EXPECT_EQ(original.message(), "disk full");

  const Status moved = std::move(copy);
  ExpectCode(moved, StatusCode::kIOError);
  EXPECT_EQ(moved.message(), "disk full");
}

}  // namespace
}  // namespace lsm
