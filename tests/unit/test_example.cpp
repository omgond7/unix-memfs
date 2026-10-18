// Example tests validating the Google Test setup.
//
// Convention for adding tests:
//   - Name files test_<module>.cpp and place them in tests/unit/.
//   - The Makefile picks up tests/unit/*.cpp automatically; no edits needed.
//   - Tests link against src/common/*.cpp and gtest_main.
#include <gtest/gtest.h>

#include <string>

TEST(ExampleTest, TrueIsTrue) {
    EXPECT_TRUE(true);
}

TEST(ExampleTest, OnePlusOneIsTwo) {
    EXPECT_EQ(1 + 1, 2);
}

TEST(ExampleTest, EmptyStringIsEmpty) {
    std::string s;
    EXPECT_TRUE(s.empty());
}
