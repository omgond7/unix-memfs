#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "minifs/path.h"

using namespace minifs;
using V = std::vector<std::string>;

namespace {
void expect_parsed(const std::string& in, bool abs, const V& comps) {
    auto r = parse_path(in);
    ASSERT_TRUE(r.is_ok()) << "path: " << in;
    EXPECT_EQ(r.value().is_absolute, abs) << "path: " << in;
    EXPECT_EQ(r.value().components, comps) << "path: " << in;
}
}  // namespace

TEST(PathParser, ParseAbsoluteSimple) { expect_parsed("/a/b/c", true, {"a", "b", "c"}); }
TEST(PathParser, ParseRelativeSimple) { expect_parsed("a/b/c", false, {"a", "b", "c"}); }
TEST(PathParser, ParseRoot) { expect_parsed("/", true, {}); }
TEST(PathParser, ParseDot) { expect_parsed("./a", false, {"a"}); }
TEST(PathParser, ParseDotDot) { expect_parsed("../a", false, {"..", "a"}); }
TEST(PathParser, ParseDotDotAbsolute) { expect_parsed("/../a", true, {"a"}); }
TEST(PathParser, ParseRepeatedSlashes) { expect_parsed("//a///b//", true, {"a", "b"}); }
TEST(PathParser, ParseTrailingSlash) { expect_parsed("/a/b/", true, {"a", "b"}); }
TEST(PathParser, ParseDotInMiddle) { expect_parsed("/a/./b", true, {"a", "b"}); }
TEST(PathParser, ParseDotDotInMiddle) { expect_parsed("/a/b/../c", true, {"a", "c"}); }
TEST(PathParser, ParseSingleComponent) { expect_parsed("foo", false, {"foo"}); }
TEST(PathParser, ParseOnlyDots) { expect_parsed(".", false, {}); }
TEST(PathParser, ParseComplexDotDot) { expect_parsed("/a/b/c/../../d", true, {"a", "d"}); }
TEST(PathParser, ParseRelativeDotDot) { expect_parsed("a/b/../../..", false, {".."}); }
TEST(PathParser, ParseRelativeLeadingDotDots) { expect_parsed("../../a", false, {"..", "..", "a"}); }
TEST(PathParser, ParseAbsoluteDotDotPastRoot) { expect_parsed("/../../..", true, {}); }

TEST(PathParser, ParseEmptyPath) {
    EXPECT_EQ(parse_path("").error(), ErrorCode::ERR_INVALID_PATH);
}

TEST(PathParser, ParsePathTooLong) {
    EXPECT_EQ(parse_path(std::string(5000, 'a')).error(), ErrorCode::ERR_PATH_TOO_LONG);
    EXPECT_EQ(parse_path("/" + std::string(MAX_PATH_LENGTH, 'a')).error(),
              ErrorCode::ERR_PATH_TOO_LONG);
}

TEST(PathParser, ParseNameTooLong) {
    EXPECT_EQ(parse_path("/" + std::string(256, 'a')).error(), ErrorCode::ERR_NAME_TOO_LONG);
    EXPECT_TRUE(parse_path("/" + std::string(255, 'a')).is_ok());
}

TEST(PathParser, ParseEmbeddedNul) {
    EXPECT_EQ(parse_path(std::string("a\0b", 3)).error(), ErrorCode::ERR_INVALID_PATH);
}
