#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "minifs/filesystem.h"

using namespace minifs;
using E = ErrorCode;

namespace {
void tick() { std::this_thread::sleep_for(std::chrono::milliseconds(3)); }

std::vector<std::string> names(const Result<std::vector<Filesystem::LsEntry>>& r) {
    std::vector<std::string> out;
    for (const auto& e : r.value()) out.push_back(e.name);
    return out;
}
}  // namespace

// --- mkdir (MFS-015) ---

TEST(Mkdir, MkdirRoot) {
    Filesystem fs;
    ASSERT_TRUE(fs.mkdir("/dir").is_ok());
    auto ino = fs.resolve_path("/dir");
    ASSERT_TRUE(ino.is_ok());
    EXPECT_EQ(fs.get_inode(ino.value())->metadata.type, InodeType::Directory);
    EXPECT_TRUE(fs.get_inode(ino.value())->children.empty());
}

TEST(Mkdir, MkdirNested) {
    Filesystem fs;
    ASSERT_TRUE(fs.mkdir("/a").is_ok());
    EXPECT_TRUE(fs.mkdir("/a/b").is_ok());
    EXPECT_TRUE(fs.resolve_path("/a/b").is_ok());
}

TEST(Mkdir, MkdirDuplicate) {
    Filesystem fs;
    ASSERT_TRUE(fs.mkdir("/dir").is_ok());
    EXPECT_EQ(fs.mkdir("/dir").error(), E::ERR_ALREADY_EXISTS);
}

TEST(Mkdir, MkdirDuplicateOfFile) {
    Filesystem fs;
    fs.touch("/x");
    EXPECT_EQ(fs.mkdir("/x").error(), E::ERR_ALREADY_EXISTS);
}

TEST(Mkdir, MkdirSpecialExisting) {
    Filesystem fs;
    EXPECT_EQ(fs.mkdir("/").error(), E::ERR_ALREADY_EXISTS);
    EXPECT_EQ(fs.mkdir(".").error(), E::ERR_ALREADY_EXISTS);
    EXPECT_EQ(fs.mkdir("..").error(), E::ERR_ALREADY_EXISTS);
}

TEST(Mkdir, MkdirMissingParent) {
    Filesystem fs;
    EXPECT_EQ(fs.mkdir("/nonexistent/dir").error(), E::ERR_NOT_FOUND);
}

TEST(Mkdir, MkdirParentIsFile) {
    Filesystem fs;
    fs.touch("/file");
    EXPECT_EQ(fs.mkdir("/file/dir").error(), E::ERR_NOT_A_DIRECTORY);
}

TEST(Mkdir, MkdirRelative) {
    Filesystem fs;
    fs.mkdir("/a");
    auto a = fs.resolve_path("/a").value();
    ASSERT_TRUE(fs.mkdir("dir", a).is_ok());
    EXPECT_TRUE(fs.resolve_path("/a/dir").is_ok());
}

TEST(Mkdir, MkdirEmptyName) {
    Filesystem fs;
    EXPECT_EQ(fs.mkdir("").error(), E::ERR_INVALID_PATH);
}

TEST(Mkdir, MkdirNameTooLong) {
    Filesystem fs;
    EXPECT_EQ(fs.mkdir("/" + std::string(300, 'x')).error(), E::ERR_NAME_TOO_LONG);
}

TEST(Mkdir, MkdirUpdatesParentTimestamp) {
    Filesystem fs;
    auto before = fs.get_inode(INODE_ROOT)->metadata.modified_at;
    tick();
    fs.mkdir("/d");
    EXPECT_GT(fs.get_inode(INODE_ROOT)->metadata.modified_at, before);
}

TEST(Mkdir, MkdirCwdDeleted) {
    Filesystem fs;
    fs.mkdir("/a");
    auto a = fs.resolve_path("/a").value();
    fs.rm("/a");
    EXPECT_EQ(fs.mkdir("x", a).error(), E::ERR_CWD_DELETED);
}

// --- ls (MFS-016) ---

TEST(Ls, LsEmptyDir) {
    Filesystem fs;
    auto r = fs.ls("/");
    ASSERT_TRUE(r.is_ok());
    EXPECT_TRUE(r.value().empty());
}

TEST(Ls, LsPopulatedDir) {
    Filesystem fs;
    fs.touch("/c");
    fs.mkdir("/a");
    fs.touch("/b");
    EXPECT_EQ(names(fs.ls("/")), (std::vector<std::string>{"a", "b", "c"}));
}

TEST(Ls, LsNotADir) {
    Filesystem fs;
    fs.touch("/f");
    EXPECT_EQ(fs.ls("/f").error(), E::ERR_NOT_A_DIRECTORY);
}

TEST(Ls, LsNotFound) {
    Filesystem fs;
    EXPECT_EQ(fs.ls("/nope").error(), E::ERR_NOT_FOUND);
}

TEST(Ls, LsLongShowsMetadata) {
    Filesystem fs;
    fs.touch("/f");
    auto r = fs.ls_long("/");
    ASSERT_TRUE(r.is_ok());
    ASSERT_EQ(r.value().size(), 1u);
    const auto& e = r.value()[0];
    EXPECT_EQ(e.name, "f");
    EXPECT_EQ(e.type, InodeType::File);
    EXPECT_EQ(e.size, 0u);
    EXPECT_EQ(e.ino, fs.resolve_path("/f").value());
    EXPECT_EQ(e.created_at, fs.get_inode(e.ino)->metadata.created_at);
    EXPECT_EQ(e.modified_at, fs.get_inode(e.ino)->metadata.modified_at);
}

TEST(Ls, LsLongMixedTypes) {
    Filesystem fs;
    fs.mkdir("/d");
    fs.touch("/d/x");
    fs.touch("/d/y");
    fs.touch("/f");
    auto r = fs.ls_long("/");
    ASSERT_TRUE(r.is_ok());
    ASSERT_EQ(r.value().size(), 2u);
    EXPECT_EQ(r.value()[0].name, "d");
    EXPECT_EQ(r.value()[0].type, InodeType::Directory);
    EXPECT_EQ(r.value()[0].size, 2u);  // number of children
    EXPECT_EQ(r.value()[1].name, "f");
    EXPECT_EQ(r.value()[1].type, InodeType::File);
}

TEST(Ls, LsLongSorted) {
    Filesystem fs;
    fs.touch("/z");
    fs.touch("/m");
    fs.touch("/a");
    auto r = fs.ls_long("/");
    ASSERT_EQ(r.value().size(), 3u);
    EXPECT_EQ(r.value()[0].name, "a");
    EXPECT_EQ(r.value()[1].name, "m");
    EXPECT_EQ(r.value()[2].name, "z");
}

TEST(Ls, LsRelativePath) {
    Filesystem fs;
    fs.mkdir("/a");
    fs.touch("/a/f");
    auto a = fs.resolve_path("/a").value();
    EXPECT_EQ(names(fs.ls("", a)), (std::vector<std::string>{"f"}));
    EXPECT_EQ(names(fs.ls(".", a)), (std::vector<std::string>{"f"}));
    EXPECT_EQ(names(fs.ls("a", INODE_ROOT)), (std::vector<std::string>{"f"}));
}

TEST(Ls, LsRoot) {
    Filesystem fs;
    fs.mkdir("/a");
    EXPECT_EQ(names(fs.ls("/")), (std::vector<std::string>{"a"}));
}

TEST(Ls, LsEmptyPathCwdDeleted) {
    Filesystem fs;
    fs.mkdir("/a");
    auto a = fs.resolve_path("/a").value();
    fs.rm("/a");
    EXPECT_EQ(fs.ls("", a).error(), E::ERR_CWD_DELETED);
}

// --- touch (MFS-017) ---

TEST(Touch, TouchCreatesFile) {
    Filesystem fs;
    ASSERT_TRUE(fs.touch("/f").is_ok());
    auto ino = fs.resolve_path("/f");
    ASSERT_TRUE(ino.is_ok());
    const Inode* n = fs.get_inode(ino.value());
    EXPECT_EQ(n->metadata.type, InodeType::File);
    EXPECT_TRUE(n->content.empty());
}

TEST(Touch, TouchExistingFileUpdatesTimestamp) {
    Filesystem fs;
    fs.touch("/f");
    auto ino = fs.resolve_path("/f").value();
    auto before = fs.get_inode(ino)->metadata.modified_at;
    tick();
    ASSERT_TRUE(fs.touch("/f").is_ok());
    EXPECT_GT(fs.get_inode(ino)->metadata.modified_at, before);
    EXPECT_EQ(fs.get_inode(ino)->metadata.ino, ino);  // same inode
}

TEST(Touch, TouchExistingDirUpdatesTimestamp) {
    Filesystem fs;
    fs.mkdir("/d");
    auto ino = fs.resolve_path("/d").value();
    auto before = fs.get_inode(ino)->metadata.modified_at;
    tick();
    ASSERT_TRUE(fs.touch("/d").is_ok());
    EXPECT_GT(fs.get_inode(ino)->metadata.modified_at, before);
    EXPECT_EQ(fs.get_inode(ino)->metadata.type, InodeType::Directory);
}

TEST(Touch, TouchMissingParent) {
    Filesystem fs;
    EXPECT_EQ(fs.touch("/nope/f").error(), E::ERR_NOT_FOUND);
}

TEST(Touch, TouchParentIsFile) {
    Filesystem fs;
    fs.touch("/file");
    EXPECT_EQ(fs.touch("/file/f").error(), E::ERR_NOT_A_DIRECTORY);
}

TEST(Touch, TouchRelative) {
    Filesystem fs;
    fs.mkdir("/a");
    auto a = fs.resolve_path("/a").value();
    ASSERT_TRUE(fs.touch("f", a).is_ok());
    EXPECT_TRUE(fs.resolve_path("/a/f").is_ok());
}

TEST(Touch, TouchEmptyPath) {
    Filesystem fs;
    EXPECT_EQ(fs.touch("").error(), E::ERR_INVALID_PATH);
}

TEST(Touch, TouchRootSucceeds) {
    Filesystem fs;
    EXPECT_TRUE(fs.touch("/").is_ok());
}

// --- rm (MFS-018) ---

TEST(Rm, RmFile) {
    Filesystem fs;
    fs.touch("/f");
    ASSERT_TRUE(fs.rm("/f").is_ok());
    EXPECT_EQ(fs.resolve_path("/f").error(), E::ERR_NOT_FOUND);
}

TEST(Rm, RmEmptyDir) {
    Filesystem fs;
    fs.mkdir("/d");
    ASSERT_TRUE(fs.rm("/d").is_ok());
    EXPECT_EQ(fs.resolve_path("/d").error(), E::ERR_NOT_FOUND);
}

TEST(Rm, RmNonEmptyDir) {
    Filesystem fs;
    fs.mkdir("/d");
    fs.touch("/d/f");
    EXPECT_EQ(fs.rm("/d").error(), E::ERR_NOT_EMPTY);
    EXPECT_TRUE(fs.resolve_path("/d/f").is_ok());
}

TEST(Rm, RmRoot) {
    Filesystem fs;
    EXPECT_EQ(fs.rm("/").error(), E::ERR_ROOT_PROTECTED);
    fs.mkdir("/a");
    EXPECT_EQ(fs.rm("/a/..").error(), E::ERR_ROOT_PROTECTED);
    EXPECT_EQ(fs.rm("..", INODE_ROOT).error(), E::ERR_ROOT_PROTECTED);
}

TEST(Rm, RmNotFound) {
    Filesystem fs;
    EXPECT_EQ(fs.rm("/nope").error(), E::ERR_NOT_FOUND);
}

TEST(Rm, RmRelative) {
    Filesystem fs;
    fs.mkdir("/a");
    fs.touch("/a/f");
    auto a = fs.resolve_path("/a").value();
    ASSERT_TRUE(fs.rm("f", a).is_ok());
    EXPECT_EQ(fs.resolve_path("/a/f").error(), E::ERR_NOT_FOUND);
}

TEST(Rm, RmUpdatesParentTimestamp) {
    Filesystem fs;
    fs.touch("/f");
    auto before = fs.get_inode(INODE_ROOT)->metadata.modified_at;
    tick();
    fs.rm("/f");
    EXPECT_GT(fs.get_inode(INODE_ROOT)->metadata.modified_at, before);
}

TEST(Rm, RmCurrentDirViaDot) {
    Filesystem fs;
    fs.mkdir("/a");
    auto a = fs.resolve_path("/a").value();
    ASSERT_TRUE(fs.rm(".", a).is_ok());
    EXPECT_EQ(fs.get_inode(a), nullptr);
    EXPECT_EQ(fs.resolve_path("/a").error(), E::ERR_NOT_FOUND);
}

TEST(Rm, RmParentOfFileViaDotDot) {
    Filesystem fs;
    fs.mkdir("/a");
    fs.mkdir("/a/b");
    auto b = fs.resolve_path("/a/b").value();
    EXPECT_EQ(fs.rm("..", b).error(), E::ERR_NOT_EMPTY);
}

// --- rm -rf (MFS-019) ---

TEST(RmRf, RmRfFile) {
    Filesystem fs;
    fs.touch("/f");
    ASSERT_TRUE(fs.rm_rf("/f").is_ok());
    EXPECT_EQ(fs.resolve_path("/f").error(), E::ERR_NOT_FOUND);
}

TEST(RmRf, RmRfEmptyDir) {
    Filesystem fs;
    fs.mkdir("/d");
    ASSERT_TRUE(fs.rm_rf("/d").is_ok());
    EXPECT_EQ(fs.resolve_path("/d").error(), E::ERR_NOT_FOUND);
}

TEST(RmRf, RmRfDirWithFiles) {
    Filesystem fs;
    fs.mkdir("/d");
    fs.touch("/d/a");
    fs.touch("/d/b");
    auto a = fs.resolve_path("/d/a").value();
    ASSERT_TRUE(fs.rm_rf("/d").is_ok());
    EXPECT_EQ(fs.resolve_path("/d").error(), E::ERR_NOT_FOUND);
    EXPECT_EQ(fs.get_inode(a), nullptr);  // inodes actually freed
}

TEST(RmRf, RmRfNestedDirs) {
    Filesystem fs;
    fs.mkdir("/a");
    fs.mkdir("/a/b");
    fs.mkdir("/a/b/c");
    ASSERT_TRUE(fs.rm_rf("/a").is_ok());
    EXPECT_EQ(fs.resolve_path("/a").error(), E::ERR_NOT_FOUND);
}

TEST(RmRf, RmRfRoot) {
    Filesystem fs;
    fs.touch("/f");
    EXPECT_EQ(fs.rm_rf("/").error(), E::ERR_ROOT_PROTECTED);
    EXPECT_TRUE(fs.resolve_path("/f").is_ok());
}

TEST(RmRf, RmRfNotFound) {
    Filesystem fs;
    EXPECT_EQ(fs.rm_rf("/nope").error(), E::ERR_NOT_FOUND);
}

TEST(RmRf, RmRfDeepNesting) {
    Filesystem fs;
    InodeNumber cur = INODE_ROOT;
    // Top directory plus 256 nested levels below it: exactly at the limit.
    cur = fs.add_child(cur, "top", InodeType::Directory).value();
    for (int i = 0; i < MAX_RECURSION_DEPTH; ++i) {
        cur = fs.add_child(cur, "d", InodeType::Directory).value();
    }
    ASSERT_TRUE(fs.rm_rf("/top").is_ok());
    EXPECT_EQ(fs.resolve_path("/top").error(), E::ERR_NOT_FOUND);
}

TEST(RmRf, RmRfBeyondDepthLimitLeavesTreeIntact) {
    Filesystem fs;
    InodeNumber cur = fs.add_child(INODE_ROOT, "top", InodeType::Directory).value();
    for (int i = 0; i < MAX_RECURSION_DEPTH + 1; ++i) {
        cur = fs.add_child(cur, "d", InodeType::Directory).value();
    }
    EXPECT_EQ(fs.rm_rf("/top").error(), E::ERR_RESOURCE_LIMIT);
    EXPECT_TRUE(fs.resolve_path("/top").is_ok());
    EXPECT_NE(fs.get_inode(cur), nullptr);
}

TEST(RmRf, RmRfMixedTree) {
    Filesystem fs;
    fs.mkdir("/t");
    fs.touch("/t/f1");
    fs.mkdir("/t/d1");
    fs.touch("/t/d1/f2");
    fs.mkdir("/t/d1/d2");
    fs.touch("/t/d1/d2/f3");
    fs.mkdir("/t/d3");
    fs.touch("/keep");
    ASSERT_TRUE(fs.rm_rf("/t").is_ok());
    EXPECT_EQ(names(fs.ls("/")), (std::vector<std::string>{"keep"}));
    EXPECT_EQ(fs.get_inode(INODE_ROOT)->metadata.size, 1u);
}

TEST(RmRf, RmRfCurrentDirectory) {
    Filesystem fs;
    fs.mkdir("/a");
    fs.touch("/a/f");
    auto a = fs.resolve_path("/a").value();
    ASSERT_TRUE(fs.rm_rf(".", a).is_ok());
    EXPECT_EQ(fs.get_inode(a), nullptr);
}

TEST(RmRf, RmRfParentOfCwdViaDotDot) {
    Filesystem fs;
    fs.mkdir("/a");
    fs.mkdir("/a/b");
    auto b = fs.resolve_path("/a/b").value();
    ASSERT_TRUE(fs.rm_rf("..", b).is_ok());
    EXPECT_EQ(fs.resolve_path("/a").error(), E::ERR_NOT_FOUND);
    EXPECT_EQ(fs.resolve_path("x", b).error(), E::ERR_CWD_DELETED);
}

// --- stat (MFS-022) ---

TEST(Stat, StatFile) {
    Filesystem fs;
    fs.touch("/f");
    fs.write_file("/f", std::vector<uint8_t>(42, 1));
    auto r = fs.stat("/f");
    ASSERT_TRUE(r.is_ok());
    EXPECT_EQ(r.value().type, InodeType::File);
    EXPECT_EQ(r.value().size, 42u);
    EXPECT_EQ(r.value().name, "f");
    EXPECT_EQ(r.value().ino, fs.resolve_path("/f").value());
    EXPECT_EQ(r.value().parent_ino, INODE_ROOT);
}

TEST(Stat, StatDirectory) {
    Filesystem fs;
    fs.mkdir("/d");
    fs.touch("/d/a");
    fs.touch("/d/b");
    auto r = fs.stat("/d");
    ASSERT_TRUE(r.is_ok());
    EXPECT_EQ(r.value().type, InodeType::Directory);
    EXPECT_EQ(r.value().size, 2u);
}

TEST(Stat, StatRoot) {
    Filesystem fs;
    auto r = fs.stat("/");
    ASSERT_TRUE(r.is_ok());
    EXPECT_EQ(r.value().ino, INODE_ROOT);
    EXPECT_EQ(r.value().type, InodeType::Directory);
    EXPECT_EQ(r.value().name, "/");
}

TEST(Stat, StatNotFound) {
    Filesystem fs;
    EXPECT_EQ(fs.stat("/nope").error(), E::ERR_NOT_FOUND);
}

TEST(Stat, StatRelative) {
    Filesystem fs;
    fs.mkdir("/a");
    fs.touch("/a/f");
    auto a = fs.resolve_path("/a").value();
    auto r = fs.stat("f", a);
    ASSERT_TRUE(r.is_ok());
    EXPECT_EQ(r.value().name, "f");
    EXPECT_TRUE(fs.stat(".", a).is_ok());
    EXPECT_EQ(fs.stat("..", a).value().ino, INODE_ROOT);
}

TEST(Stat, StatAfterWrite) {
    Filesystem fs;
    fs.touch("/f");
    EXPECT_EQ(fs.stat("/f").value().size, 0u);
    fs.write_file("/f", {1, 2, 3});
    EXPECT_EQ(fs.stat("/f").value().size, 3u);
    fs.append_file("/f", {4});
    EXPECT_EQ(fs.stat("/f").value().size, 4u);
    fs.truncate_file("/f");
    EXPECT_EQ(fs.stat("/f").value().size, 0u);
}
