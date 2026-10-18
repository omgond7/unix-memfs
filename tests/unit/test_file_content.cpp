#include <gtest/gtest.h>

#include <chrono>
#include <thread>

#include "minifs/filesystem.h"

using namespace minifs;
using E = ErrorCode;
using Bytes = std::vector<uint8_t>;

namespace {
void tick() { std::this_thread::sleep_for(std::chrono::milliseconds(3)); }

struct Fx {
    Filesystem fs;
    InodeNumber f;
    Fx() { f = fs.add_child(INODE_ROOT, "f", InodeType::File).value(); }
};
}  // namespace

// --- Inode-based (MFS-020) ---

TEST(FileContent, WriteAndReadFile) {
    Fx x;
    ASSERT_TRUE(x.fs.write_file(x.f, {'h', 'i'}).is_ok());
    EXPECT_EQ(x.fs.read_file(x.f).value(), (Bytes{'h', 'i'}));
}

TEST(FileContent, WriteBinaryData) {
    Fx x;
    Bytes data{0, 1, 0, 255, 254, 0, 0, 128};
    ASSERT_TRUE(x.fs.write_file(x.f, data).is_ok());
    EXPECT_EQ(x.fs.read_file(x.f).value(), data);
}

TEST(FileContent, WriteEmptyData) {
    Fx x;
    x.fs.write_file(x.f, {1, 2, 3});
    ASSERT_TRUE(x.fs.write_file(x.f, {}).is_ok());
    EXPECT_EQ(x.fs.get_inode(x.f)->metadata.size, 0u);
    EXPECT_TRUE(x.fs.read_file(x.f).value().empty());
}

TEST(FileContent, OverwriteReplacesContent) {
    Fx x;
    x.fs.write_file(x.f, {1, 2, 3, 4});
    x.fs.write_file(x.f, {9});
    EXPECT_EQ(x.fs.read_file(x.f).value(), Bytes{9});
}

TEST(FileContent, AppendToFile) {
    Fx x;
    x.fs.write_file(x.f, {1, 2});
    ASSERT_TRUE(x.fs.append_file(x.f, {3, 4}).is_ok());
    EXPECT_EQ(x.fs.read_file(x.f).value(), (Bytes{1, 2, 3, 4}));
}

TEST(FileContent, AppendToEmpty) {
    Fx x;
    ASSERT_TRUE(x.fs.append_file(x.f, {5}).is_ok());
    EXPECT_EQ(x.fs.read_file(x.f).value(), Bytes{5});
}

TEST(FileContent, TruncateFile) {
    Fx x;
    x.fs.write_file(x.f, {1, 2, 3});
    ASSERT_TRUE(x.fs.truncate_file(x.f).is_ok());
    EXPECT_TRUE(x.fs.read_file(x.f).value().empty());
    EXPECT_EQ(x.fs.get_inode(x.f)->metadata.size, 0u);
}

TEST(FileContent, WriteUpdatesTimestamp) {
    Fx x;
    auto before = x.fs.get_inode(x.f)->metadata.modified_at;
    tick();
    x.fs.write_file(x.f, {1});
    EXPECT_GT(x.fs.get_inode(x.f)->metadata.modified_at, before);
}

TEST(FileContent, WriteUpdatesSize) {
    Fx x;
    x.fs.write_file(x.f, Bytes(10, 1));
    EXPECT_EQ(x.fs.get_inode(x.f)->metadata.size, 10u);
    x.fs.append_file(x.f, Bytes(5, 2));
    EXPECT_EQ(x.fs.get_inode(x.f)->metadata.size, 15u);
    EXPECT_EQ(x.fs.total_size(), 15u);
}

TEST(FileContent, ReadNonexistent) {
    Fx x;
    EXPECT_EQ(x.fs.read_file(InodeNumber(999)).error(), E::ERR_NOT_FOUND);
}

TEST(FileContent, WriteToDirectory) {
    Fx x;
    EXPECT_EQ(x.fs.write_file(INODE_ROOT, {1}).error(), E::ERR_IS_A_DIRECTORY);
    EXPECT_EQ(x.fs.read_file(INODE_ROOT).error(), E::ERR_IS_A_DIRECTORY);
    EXPECT_EQ(x.fs.append_file(INODE_ROOT, {1}).error(), E::ERR_IS_A_DIRECTORY);
    EXPECT_EQ(x.fs.truncate_file(INODE_ROOT).error(), E::ERR_IS_A_DIRECTORY);
}

TEST(FileContent, LargeFileContent) {
    Fx x;
    Bytes data(1024 * 1024);
    for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint8_t>(i * 7);
    ASSERT_TRUE(x.fs.write_file(x.f, data).is_ok());
    EXPECT_EQ(x.fs.read_file(x.f).value(), data);
    EXPECT_EQ(x.fs.get_inode(x.f)->metadata.size, data.size());
}

// --- Offset-based (MFS-024) ---

TEST(FileContent, OffsetReadPartial) {
    Fx x;
    x.fs.write_file(x.f, {0, 1, 2, 3, 4, 5});
    EXPECT_EQ(x.fs.read_file_at(x.f, 2, 3).value(), (Bytes{2, 3, 4}));
    EXPECT_EQ(x.fs.read_file_at(x.f, 4, 100).value(), (Bytes{4, 5}));
    EXPECT_TRUE(x.fs.read_file_at(x.f, 50, 1).value().empty());
}

TEST(FileContent, OffsetWriteMiddle) {
    Fx x;
    x.fs.write_file(x.f, {1, 2, 3, 4, 5});
    ASSERT_TRUE(x.fs.write_file_at(x.f, 1, {8, 8}).is_ok());
    EXPECT_EQ(x.fs.read_file(x.f).value(), (Bytes{1, 8, 8, 4, 5}));
    EXPECT_EQ(x.fs.get_inode(x.f)->metadata.size, 5u);
}

TEST(FileContent, OffsetWriteExtend) {
    Fx x;
    x.fs.write_file(x.f, {1});
    ASSERT_TRUE(x.fs.write_file_at(x.f, 3, {7}).is_ok());
    EXPECT_EQ(x.fs.read_file(x.f).value(), (Bytes{1, 0, 0, 7}));
    EXPECT_EQ(x.fs.get_inode(x.f)->metadata.size, 4u);
    EXPECT_EQ(x.fs.total_size(), 4u);
}

TEST(FileContent, OffsetWriteHugeOffsetRejected) {
    Fx x;
    EXPECT_EQ(x.fs.write_file_at(x.f, UINT64_MAX - 1, {1, 2, 3}).error(), E::ERR_RESOURCE_LIMIT);
    EXPECT_EQ(x.fs.get_inode(x.f)->metadata.size, 0u);
}

// --- Path-based (MFS-021) ---

TEST(FileContentPath, WriteReadByAbsPath) {
    Filesystem fs;
    fs.mkdir("/a");
    fs.touch("/a/file");
    ASSERT_TRUE(fs.write_file("/a/file", {1, 2, 3}).is_ok());
    EXPECT_EQ(fs.read_file("/a/file").value(), (Bytes{1, 2, 3}));
}

TEST(FileContentPath, WriteReadByRelPath) {
    Filesystem fs;
    fs.mkdir("/a");
    fs.touch("/a/file");
    auto a = fs.resolve_path("/a").value();
    ASSERT_TRUE(fs.write_file("file", {4, 5}, a).is_ok());
    EXPECT_EQ(fs.read_file("file", a).value(), (Bytes{4, 5}));
    EXPECT_EQ(fs.read_file("/a/file").value(), (Bytes{4, 5}));
}

TEST(FileContentPath, WriteToNonexistent) {
    Filesystem fs;
    EXPECT_EQ(fs.write_file("/nope", {1}).error(), E::ERR_NOT_FOUND);
}

TEST(FileContentPath, ReadNonexistent) {
    Filesystem fs;
    EXPECT_EQ(fs.read_file("/nope").error(), E::ERR_NOT_FOUND);
}

TEST(FileContentPath, ReadDirectory) {
    Filesystem fs;
    fs.mkdir("/d");
    EXPECT_EQ(fs.read_file("/d").error(), E::ERR_IS_A_DIRECTORY);
}

TEST(FileContentPath, AppendByPath) {
    Filesystem fs;
    fs.touch("/f");
    fs.write_file("/f", {1});
    ASSERT_TRUE(fs.append_file("/f", {2}).is_ok());
    EXPECT_EQ(fs.read_file("/f").value(), (Bytes{1, 2}));
}

TEST(FileContentPath, TruncateByPath) {
    Filesystem fs;
    fs.touch("/f");
    fs.write_file("/f", {1, 2});
    ASSERT_TRUE(fs.truncate_file("/f").is_ok());
    EXPECT_TRUE(fs.read_file("/f").value().empty());
}

TEST(FileContentPath, OffsetByPath) {
    Filesystem fs;
    fs.touch("/f");
    fs.write_file("/f", {1, 2, 3});
    ASSERT_TRUE(fs.write_file_at("/f", 1, {9}).is_ok());
    EXPECT_EQ(fs.read_file_at("/f", 0, 3).value(), (Bytes{1, 9, 3}));
}

TEST(FileContentPath, CwdDeleted) {
    Filesystem fs;
    fs.mkdir("/a");
    auto a = fs.resolve_path("/a").value();
    fs.rm("/a");
    EXPECT_EQ(fs.read_file("f", a).error(), E::ERR_CWD_DELETED);
}

TEST(FileContentPath, RemovingFileReleasesTotal) {
    Filesystem fs;
    fs.touch("/f");
    fs.write_file("/f", Bytes(100, 1));
    EXPECT_EQ(fs.total_size(), 100u);
    fs.rm("/f");
    EXPECT_EQ(fs.total_size(), 0u);
}
