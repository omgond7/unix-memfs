#include <gtest/gtest.h>

#include <string>

#include "minifs/filesystem.h"

using namespace minifs;
using E = ErrorCode;
using Bytes = std::vector<uint8_t>;

TEST(Limits, DefaultsMatchSpec) {
    ResourceLimits l;
    EXPECT_EQ(l.max_path_length, 4096u);
    EXPECT_EQ(l.max_name_length, 255u);
    EXPECT_EQ(l.max_file_size, 256ull * 1024 * 1024);
    EXPECT_EQ(l.max_total_size, 1024ull * 1024 * 1024);
    EXPECT_EQ(l.max_children, 65536u);
    EXPECT_EQ(l.max_inodes, 1000000u);
}

TEST(Limits, FileTooBig) {
    ResourceLimits l;
    l.max_file_size = 100;
    Filesystem fs(l);
    fs.touch("/f");
    EXPECT_TRUE(fs.write_file("/f", Bytes(100, 1)).is_ok());
    EXPECT_EQ(fs.write_file("/f", Bytes(101, 1)).error(), E::ERR_RESOURCE_LIMIT);
    EXPECT_EQ(fs.append_file("/f", Bytes(1, 1)).error(), E::ERR_RESOURCE_LIMIT);
    EXPECT_EQ(fs.write_file_at("/f", 100, Bytes(1, 1)).error(), E::ERR_RESOURCE_LIMIT);
    // A failed write leaves the file untouched.
    EXPECT_EQ(fs.read_file("/f").value(), Bytes(100, 1));
    EXPECT_EQ(fs.total_size(), 100u);
}

TEST(Limits, TotalSizeTooBig) {
    ResourceLimits l;
    l.max_total_size = 150;
    Filesystem fs(l);
    fs.touch("/a");
    fs.touch("/b");
    ASSERT_TRUE(fs.write_file("/a", Bytes(100, 1)).is_ok());
    EXPECT_EQ(fs.write_file("/b", Bytes(51, 1)).error(), E::ERR_RESOURCE_LIMIT);
    EXPECT_TRUE(fs.write_file("/b", Bytes(50, 1)).is_ok());
    // Replacing a file frees its old size first.
    EXPECT_TRUE(fs.write_file("/a", Bytes(100, 2)).is_ok());
    // Deleting frees space.
    fs.rm("/a");
    EXPECT_TRUE(fs.write_file("/b", Bytes(150, 3)).is_ok());
}

TEST(Limits, TotalSizeReleasedByRmRf) {
    Filesystem fs;
    fs.mkdir("/d");
    fs.touch("/d/a");
    fs.write_file("/d/a", Bytes(10, 1));
    fs.rm_rf("/d");
    EXPECT_EQ(fs.total_size(), 0u);
}

TEST(Limits, TooManyChildren) {
    ResourceLimits l;
    l.max_children = 2;
    Filesystem fs(l);
    EXPECT_TRUE(fs.mkdir("/a").is_ok());
    EXPECT_TRUE(fs.touch("/b").is_ok());
    EXPECT_EQ(fs.mkdir("/c").error(), E::ERR_RESOURCE_LIMIT);
    EXPECT_EQ(fs.touch("/d").error(), E::ERR_RESOURCE_LIMIT);
    EXPECT_TRUE(fs.touch("/b").is_ok());  // touching existing is fine
    fs.rm("/b");
    EXPECT_TRUE(fs.mkdir("/c").is_ok());
}

TEST(Limits, MvIntoFullDirectory) {
    ResourceLimits l;
    l.max_children = 2;
    Filesystem fs(l);
    fs.mkdir("/full");
    fs.touch("/full/x");
    fs.touch("/full/y");
    fs.touch("/f");
    EXPECT_EQ(fs.mv("/f", "/full").error(), E::ERR_RESOURCE_LIMIT);
    EXPECT_TRUE(fs.resolve_path("/f").is_ok());
    // Replacing an existing entry does not add one, so it is allowed.
    fs.rm("/f");
    ASSERT_TRUE(fs.touch("/x").is_ok());
    EXPECT_TRUE(fs.mv("/x", "/full").is_ok());
    // Renaming within the same directory is always fine.
    EXPECT_TRUE(fs.mv("/full/x", "/full/z").is_ok());
}

TEST(Limits, TooManyInodes) {
    ResourceLimits l;
    l.max_inodes = 3;  // root + 2
    Filesystem fs(l);
    EXPECT_TRUE(fs.mkdir("/a").is_ok());
    EXPECT_TRUE(fs.mkdir("/b").is_ok());
    EXPECT_EQ(fs.mkdir("/c").error(), E::ERR_RESOURCE_LIMIT);
    fs.rm("/a");
    EXPECT_TRUE(fs.mkdir("/c").is_ok());
}

TEST(Limits, WithinLimits) {
    Filesystem fs;
    EXPECT_TRUE(fs.mkdir("/d").is_ok());
    EXPECT_TRUE(fs.touch("/d/f").is_ok());
    EXPECT_TRUE(fs.write_file("/d/f", Bytes(1000, 1)).is_ok());
    EXPECT_TRUE(fs.mv("/d/f", "/g").is_ok());
}

TEST(Limits, CustomLimits) {
    ResourceLimits l;
    l.max_name_length = 4;
    l.max_path_length = 10;
    Filesystem fs(l);
    EXPECT_EQ(fs.limits().max_name_length, 4u);
    EXPECT_TRUE(fs.mkdir("/abcd").is_ok());
    EXPECT_EQ(fs.mkdir("/abcde").error(), E::ERR_NAME_TOO_LONG);
    EXPECT_EQ(fs.mkdir("/abcd/abcd/abcd").error(), E::ERR_PATH_TOO_LONG);
    EXPECT_EQ(fs.mv("/abcd", "/abcde").error(), E::ERR_NAME_TOO_LONG);
}
