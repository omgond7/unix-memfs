#include <gtest/gtest.h>

#include <chrono>
#include <thread>

#include "minifs/filesystem.h"

using namespace minifs;
using E = ErrorCode;
using Bytes = std::vector<uint8_t>;

namespace {
void tick() { std::this_thread::sleep_for(std::chrono::milliseconds(3)); }
}  // namespace

TEST(Mv, MvRenameFile) {
    Filesystem fs;
    fs.touch("/a");
    ASSERT_TRUE(fs.mv("/a", "/b").is_ok());
    EXPECT_EQ(fs.resolve_path("/a").error(), E::ERR_NOT_FOUND);
    EXPECT_TRUE(fs.resolve_path("/b").is_ok());
    EXPECT_EQ(fs.get_inode(fs.resolve_path("/b").value())->metadata.name, "b");
}

TEST(Mv, MvRenameDir) {
    Filesystem fs;
    fs.mkdir("/a");
    fs.touch("/a/f");
    ASSERT_TRUE(fs.mv("/a", "/b").is_ok());
    EXPECT_EQ(fs.resolve_path("/a").error(), E::ERR_NOT_FOUND);
    EXPECT_TRUE(fs.resolve_path("/b/f").is_ok());
}

TEST(Mv, MvFileIntoDir) {
    Filesystem fs;
    fs.touch("/f");
    fs.mkdir("/d");
    ASSERT_TRUE(fs.mv("/f", "/d").is_ok());
    EXPECT_EQ(fs.resolve_path("/f").error(), E::ERR_NOT_FOUND);
    EXPECT_TRUE(fs.resolve_path("/d/f").is_ok());
}

TEST(Mv, MvDirIntoDir) {
    Filesystem fs;
    fs.mkdir("/a");
    fs.mkdir("/d");
    ASSERT_TRUE(fs.mv("/a", "/d").is_ok());
    EXPECT_TRUE(fs.resolve_path("/d/a").is_ok());
    EXPECT_EQ(fs.resolve_path("/a").error(), E::ERR_NOT_FOUND);
}

TEST(Mv, MvReplaceFile) {
    Filesystem fs;
    fs.touch("/a");
    fs.touch("/b");
    fs.write_file("/a", {1, 2, 3});
    fs.write_file("/b", {9});
    auto a = fs.resolve_path("/a").value();
    auto b_old = fs.resolve_path("/b").value();
    ASSERT_TRUE(fs.mv("/a", "/b").is_ok());
    EXPECT_EQ(fs.resolve_path("/a").error(), E::ERR_NOT_FOUND);
    EXPECT_EQ(fs.resolve_path("/b").value(), a);
    EXPECT_EQ(fs.read_file("/b").value(), (Bytes{1, 2, 3}));
    EXPECT_EQ(fs.get_inode(b_old), nullptr);
    EXPECT_EQ(fs.total_size(), 3u);
}

TEST(Mv, MvDirToFile) {
    Filesystem fs;
    fs.mkdir("/d");
    fs.touch("/f");
    EXPECT_EQ(fs.mv("/d", "/f").error(), E::ERR_NOT_A_DIRECTORY);
    EXPECT_TRUE(fs.resolve_path("/d").is_ok());
}

TEST(Mv, MvRoot) {
    Filesystem fs;
    fs.mkdir("/d");
    EXPECT_EQ(fs.mv("/", "/d").error(), E::ERR_ROOT_PROTECTED);
}

TEST(Mv, MvNotFound) {
    Filesystem fs;
    EXPECT_EQ(fs.mv("/nope", "/x").error(), E::ERR_NOT_FOUND);
}

TEST(Mv, MvPreservesInode) {
    Filesystem fs;
    fs.touch("/f");
    fs.mkdir("/d");
    auto ino = fs.resolve_path("/f").value();
    fs.mv("/f", "/d/g");
    EXPECT_EQ(fs.resolve_path("/d/g").value(), ino);
    EXPECT_EQ(fs.get_inode(ino)->metadata.parent_ino, fs.resolve_path("/d").value());
}

TEST(Mv, MvUpdatesParentTimestamps) {
    Filesystem fs;
    fs.mkdir("/p1");
    fs.mkdir("/p2");
    fs.touch("/p1/f");
    auto p1 = fs.resolve_path("/p1").value();
    auto p2 = fs.resolve_path("/p2").value();
    auto t1 = fs.get_inode(p1)->metadata.modified_at;
    auto t2 = fs.get_inode(p2)->metadata.modified_at;
    tick();
    fs.mv("/p1/f", "/p2/f");
    EXPECT_GT(fs.get_inode(p1)->metadata.modified_at, t1);
    EXPECT_GT(fs.get_inode(p2)->metadata.modified_at, t2);
    EXPECT_EQ(fs.get_inode(p1)->metadata.size, 0u);
    EXPECT_EQ(fs.get_inode(p2)->metadata.size, 1u);
}

TEST(Mv, MvRelative) {
    Filesystem fs;
    fs.mkdir("/a");
    fs.touch("/a/f");
    auto a = fs.resolve_path("/a").value();
    ASSERT_TRUE(fs.mv("f", "../g", a).is_ok());
    EXPECT_TRUE(fs.resolve_path("/g").is_ok());
}

TEST(Mv, MvOntoItselfIsNoop) {
    Filesystem fs;
    fs.touch("/f");
    EXPECT_TRUE(fs.mv("/f", "/f").is_ok());
    EXPECT_TRUE(fs.resolve_path("/f").is_ok());
    fs.mkdir("/d");
    fs.touch("/d/x");
    EXPECT_TRUE(fs.mv("/d/x", "/d").is_ok());  // already inside
    EXPECT_TRUE(fs.resolve_path("/d/x").is_ok());
}

TEST(Mv, MvMissingDstParent) {
    Filesystem fs;
    fs.touch("/f");
    EXPECT_EQ(fs.mv("/f", "/nope/x").error(), E::ERR_NOT_FOUND);
    EXPECT_TRUE(fs.resolve_path("/f").is_ok());
}

TEST(Mv, MvIntoDirWithNameClash) {
    Filesystem fs;
    fs.mkdir("/d");
    fs.mkdir("/d/x");
    fs.mkdir("/x");
    EXPECT_EQ(fs.mv("/x", "/d").error(), E::ERR_ALREADY_EXISTS);
    fs.touch("/y");
    fs.mkdir("/e");
    fs.mkdir("/e/y");
    EXPECT_EQ(fs.mv("/y", "/e").error(), E::ERR_ALREADY_EXISTS);  // file onto dir
}

TEST(Mv, MvFileIntoDirReplacesFile) {
    Filesystem fs;
    fs.mkdir("/d");
    fs.touch("/d/f");
    fs.touch("/f");
    fs.write_file("/f", {5});
    ASSERT_TRUE(fs.mv("/f", "/d").is_ok());
    EXPECT_EQ(fs.read_file("/d/f").value(), Bytes{5});
}

// --- Cycle prevention (MFS-026) ---

TEST(MvCycle, MvDirIntoSelf) {
    Filesystem fs;
    fs.mkdir("/a");
    EXPECT_EQ(fs.mv("/a", "/a/a").error(), E::ERR_INVALID_PATH);
    EXPECT_TRUE(fs.mv("/a", "/a/").is_ok());  // "/a/" is /a itself: no-op
    EXPECT_TRUE(fs.resolve_path("/a").is_ok());
}

TEST(MvCycle, MvDirIntoDescendant) {
    Filesystem fs;
    fs.mkdir("/a");
    fs.mkdir("/a/b");
    fs.mkdir("/a/b/c");
    EXPECT_EQ(fs.mv("/a", "/a/b/c").error(), E::ERR_INVALID_PATH);
    EXPECT_EQ(fs.mv("/a", "/a/b/c/new").error(), E::ERR_INVALID_PATH);
    EXPECT_TRUE(fs.resolve_path("/a/b/c").is_ok());
}

TEST(MvCycle, MvDirIntoSibling) {
    Filesystem fs;
    fs.mkdir("/a");
    fs.mkdir("/b");
    ASSERT_TRUE(fs.mv("/a", "/b").is_ok());
    EXPECT_TRUE(fs.resolve_path("/b/a").is_ok());
}

TEST(MvCycle, MvFileIntoDirNoCycleCheck) {
    Filesystem fs;
    fs.mkdir("/a");
    fs.touch("/a/f");
    fs.mkdir("/a/b");
    ASSERT_TRUE(fs.mv("/a/f", "/a/b").is_ok());
    EXPECT_TRUE(fs.resolve_path("/a/b/f").is_ok());
}

TEST(MvCycle, MvDeeplyNestedCycle) {
    Filesystem fs;
    fs.mkdir("/a");
    fs.mkdir("/a/b");
    fs.mkdir("/a/b/c");
    fs.mkdir("/a/b/c/d");
    fs.mkdir("/a/b/c/d/e");
    EXPECT_EQ(fs.mv("/a/b/c/d", "/a/b/c/d/e").error(), E::ERR_INVALID_PATH);
    EXPECT_TRUE(fs.resolve_path("/a/b/c/d/e").is_ok());
}

TEST(MvCycle, MvDirUpIsFine) {
    Filesystem fs;
    fs.mkdir("/a");
    fs.mkdir("/a/b");
    ASSERT_TRUE(fs.mv("/a/b", "/").is_ok());
    EXPECT_TRUE(fs.resolve_path("/b").is_ok());
}

TEST(MvCycle, IsAncestor) {
    Filesystem fs;
    fs.mkdir("/a");
    fs.mkdir("/a/b");
    auto a = fs.resolve_path("/a").value();
    auto b = fs.resolve_path("/a/b").value();
    EXPECT_TRUE(fs.is_ancestor(a, b));
    EXPECT_TRUE(fs.is_ancestor(a, a));
    EXPECT_FALSE(fs.is_ancestor(b, a));
    EXPECT_TRUE(fs.is_ancestor(INODE_ROOT, b));
}
