#include <gtest/gtest.h>

#include <memory>
#include <set>
#include <string>
#include <variant>
#include <vector>

#include "minifs/error_codes.h"

using minifs::ErrorCode;
using minifs::Result;
using minifs::error_to_string;

namespace {
const std::vector<ErrorCode> kAllCodes = {
    ErrorCode::OK,
    ErrorCode::ERR_NOT_FOUND,
    ErrorCode::ERR_ALREADY_EXISTS,
    ErrorCode::ERR_NOT_A_DIRECTORY,
    ErrorCode::ERR_IS_A_DIRECTORY,
    ErrorCode::ERR_NOT_EMPTY,
    ErrorCode::ERR_INVALID_PATH,
    ErrorCode::ERR_ROOT_PROTECTED,
    ErrorCode::ERR_CWD_DELETED,
    ErrorCode::ERR_NAME_TOO_LONG,
    ErrorCode::ERR_PATH_TOO_LONG,
    ErrorCode::ERR_IO_ERROR,
    ErrorCode::ERR_PROTOCOL_ERROR,
    ErrorCode::ERR_VERSION_MISMATCH,
    ErrorCode::ERR_FRAME_TOO_LARGE,
    ErrorCode::ERR_RESOURCE_LIMIT,
    ErrorCode::ERR_PERMISSION,
    ErrorCode::ERR_AUTH_REQUIRED,
    ErrorCode::ERR_DATA_CORRUPT,
    ErrorCode::ERR_TIMEOUT,
    ErrorCode::ERR_INTERNAL,
};
}  // namespace

TEST(ErrorCodes, ErrorCodeValues) {
    // Wire-stable values: must never change.
    EXPECT_EQ(static_cast<uint16_t>(ErrorCode::OK), 0);
    EXPECT_EQ(static_cast<uint16_t>(ErrorCode::ERR_NOT_FOUND), 1);
    EXPECT_EQ(static_cast<uint16_t>(ErrorCode::ERR_ALREADY_EXISTS), 2);
    EXPECT_EQ(static_cast<uint16_t>(ErrorCode::ERR_NOT_A_DIRECTORY), 3);
    EXPECT_EQ(static_cast<uint16_t>(ErrorCode::ERR_IS_A_DIRECTORY), 4);
    EXPECT_EQ(static_cast<uint16_t>(ErrorCode::ERR_NOT_EMPTY), 5);
    EXPECT_EQ(static_cast<uint16_t>(ErrorCode::ERR_INVALID_PATH), 6);
    EXPECT_EQ(static_cast<uint16_t>(ErrorCode::ERR_ROOT_PROTECTED), 7);
    EXPECT_EQ(static_cast<uint16_t>(ErrorCode::ERR_CWD_DELETED), 8);
    EXPECT_EQ(static_cast<uint16_t>(ErrorCode::ERR_NAME_TOO_LONG), 9);
    EXPECT_EQ(static_cast<uint16_t>(ErrorCode::ERR_PATH_TOO_LONG), 10);
    EXPECT_EQ(static_cast<uint16_t>(ErrorCode::ERR_IO_ERROR), 11);
    EXPECT_EQ(static_cast<uint16_t>(ErrorCode::ERR_PROTOCOL_ERROR), 12);
    EXPECT_EQ(static_cast<uint16_t>(ErrorCode::ERR_VERSION_MISMATCH), 13);
    EXPECT_EQ(static_cast<uint16_t>(ErrorCode::ERR_FRAME_TOO_LARGE), 14);
    EXPECT_EQ(static_cast<uint16_t>(ErrorCode::ERR_RESOURCE_LIMIT), 15);
    EXPECT_EQ(static_cast<uint16_t>(ErrorCode::ERR_PERMISSION), 16);
    EXPECT_EQ(static_cast<uint16_t>(ErrorCode::ERR_AUTH_REQUIRED), 17);
    EXPECT_EQ(static_cast<uint16_t>(ErrorCode::ERR_DATA_CORRUPT), 18);
    EXPECT_EQ(static_cast<uint16_t>(ErrorCode::ERR_TIMEOUT), 19);
    EXPECT_EQ(static_cast<uint16_t>(ErrorCode::ERR_INTERNAL), 255);
}

TEST(ErrorCodes, ValuesAreDistinct) {
    std::set<uint16_t> seen;
    for (ErrorCode c : kAllCodes) {
        EXPECT_TRUE(seen.insert(static_cast<uint16_t>(c)).second);
    }
}

TEST(ErrorCodes, ErrorToString_AllCodes) {
    std::set<std::string> seen;
    for (ErrorCode c : kAllCodes) {
        const char* s = error_to_string(c);
        ASSERT_NE(s, nullptr);
        EXPECT_GT(std::string(s).size(), 0u);
        EXPECT_TRUE(seen.insert(s).second) << "duplicate message: " << s;
    }
}

TEST(ErrorCodes, ErrorToString_UnknownCode) {
    EXPECT_STREQ(error_to_string(static_cast<ErrorCode>(9999)), "unknown error");
}

TEST(Result, OkInt) {
    auto r = Result<int>::ok(42);
    EXPECT_TRUE(r.is_ok());
    EXPECT_FALSE(r.is_err());
    EXPECT_EQ(r.value(), 42);
}

TEST(Result, ErrInt) {
    auto r = Result<int>::err(ErrorCode::ERR_NOT_FOUND);
    EXPECT_TRUE(r.is_err());
    EXPECT_FALSE(r.is_ok());
    EXPECT_EQ(r.error(), ErrorCode::ERR_NOT_FOUND);
}

TEST(Result, OkVoid) {
    auto r = Result<void>::ok();
    EXPECT_TRUE(r.is_ok());
    EXPECT_FALSE(r.is_err());
    EXPECT_EQ(r.error(), ErrorCode::OK);
}

TEST(Result, ErrVoid) {
    auto r = Result<void>::err(ErrorCode::ERR_NOT_FOUND);
    EXPECT_TRUE(r.is_err());
    EXPECT_FALSE(r.is_ok());
    EXPECT_EQ(r.error(), ErrorCode::ERR_NOT_FOUND);
}

TEST(Result, MoveSemantics) {
    auto r = Result<std::string>::ok("hello");
    ASSERT_TRUE(r.is_ok());
    std::string s = r.take_value();
    EXPECT_EQ(s, "hello");
}

TEST(Result, MoveOnlyType) {
    auto r = Result<std::unique_ptr<int>>::ok(std::make_unique<int>(7));
    ASSERT_TRUE(r.is_ok());
    auto p = r.take_value();
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(*p, 7);
}

TEST(Result, ValueOnErrorThrows) {
    auto r = Result<int>::err(ErrorCode::ERR_INTERNAL);
    EXPECT_THROW(r.value(), std::bad_variant_access);
}

TEST(Result, ErrorOnOkThrows) {
    auto r = Result<int>::ok(1);
    EXPECT_THROW(r.error(), std::bad_variant_access);
}
