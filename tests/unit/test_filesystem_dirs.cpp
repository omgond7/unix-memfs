#include <gtest/gtest.h>

#include <algorithm>
#include <string>

#include "minifs/filesystem.h"

using namespace minifs;
using E = ErrorCode;

TEST(FilesystemDirs, RootExistsOnConstruction) {
    Filesystem fs;
    const Inode* r = fs.get_inode(INODE_ROOT);
    ASSERT_NE(r, nullptr);
    EXPECT_EQ(r->metadata.type, InodeType::Directory);
    EXPECT_EQ(r->metadata.name, "/");
    EXPECT_EQ(fs.root_ino(), INODE_ROOT);
}

TEST(FilesystemDirs, AddChildFile) {
    Filesystem fs;
    auto r = fs.add_child(INODE_ROOT, "f", InodeType::File);
    ASSERT_TRUE(r.is_ok());
    auto l = fs.lookup_child(INODE_ROOT, "f");
    ASSERT_TRUE(l.is_ok());
    EXPECT_EQ(l.value(), r.value());
    EXPECT_EQ(fs.get_inode(r.value())->metadata.type, InodeType::File);
    EXPECT_EQ(fs.get_inode(INODE_ROOT)->metadata.size, 1u);
}

TEST(FilesystemDirs, AddChildDirectory) {
    Filesystem fs;
    auto r = fs.add_child(INODE_ROOT, "d", InodeType::Directory);
    ASSERT_TRUE(r.is_ok());
    EXPECT_EQ(fs.get_inode(r.value())->metadata.type, InodeType::Directory);
    EXPECT_EQ(fs.get_inode(r.value())->metadata.parent_ino, INODE_ROOT);
}

TEST(FilesystemDirs, AddChildDuplicateName) {
    Filesystem fs;
    ASSERT_TRUE(fs.add_child(INODE_ROOT, "x", InodeType::File).is_ok());
    EXPECT_EQ(fs.add_child(INODE_ROOT, "x", InodeType::Directory).error(), E::ERR_ALREADY_EXISTS);
}

TEST(FilesystemDirs, AddChildToFile) {
    Filesystem fs;
    auto f = fs.add_child(INODE_ROOT, "f", InodeType::File);
    EXPECT_EQ(fs.add_child(f.value(), "c", InodeType::File).error(), E::ERR_NOT_A_DIRECTORY);
}

TEST(FilesystemDirs, AddChildToNonexistent) {
    Filesystem fs;
    EXPECT_EQ(fs.add_child(999, "c", InodeType::File).error(), E::ERR_NOT_FOUND);
}

TEST(FilesystemDirs, AddChildEmptyName) {
    Filesystem fs;
    EXPECT_EQ(fs.add_child(INODE_ROOT, "", InodeType::File).error(), E::ERR_INVALID_PATH);
}

TEST(FilesystemDirs, AddChildNameWithSlash) {
    Filesystem fs;
    EXPECT_EQ(fs.add_child(INODE_ROOT, "a/b", InodeType::File).error(), E::ERR_INVALID_PATH);
}

TEST(FilesystemDirs, AddChildDotNamesRejected) {
    Filesystem fs;
    EXPECT_EQ(fs.add_child(INODE_ROOT, ".", InodeType::Directory).error(), E::ERR_INVALID_PATH);
    EXPECT_EQ(fs.add_child(INODE_ROOT, "..", InodeType::Directory).error(), E::ERR_INVALID_PATH);
}

TEST(FilesystemDirs, AddChildNameTooLong) {
    Filesystem fs;
    EXPECT_EQ(fs.add_child(INODE_ROOT, std::string(256, 'a'), InodeType::File).error(),
              E::ERR_NAME_TOO_LONG);
    EXPECT_TRUE(fs.add_child(INODE_ROOT, std::string(255, 'a'), InodeType::File).is_ok());
}

TEST(FilesystemDirs, RemoveChildFile) {
    Filesystem fs;
    auto f = fs.add_child(INODE_ROOT, "f", InodeType::File);
    ASSERT_TRUE(fs.remove_child(INODE_ROOT, "f").is_ok());
    EXPECT_EQ(fs.lookup_child(INODE_ROOT, "f").error(), E::ERR_NOT_FOUND);
    EXPECT_EQ(fs.get_inode(f.value()), nullptr);
    EXPECT_EQ(fs.get_inode(INODE_ROOT)->metadata.size, 0u);
}

TEST(FilesystemDirs, RemoveChildEmptyDir) {
    Filesystem fs;
    fs.add_child(INODE_ROOT, "d", InodeType::Directory);
    EXPECT_TRUE(fs.remove_child(INODE_ROOT, "d").is_ok());
}

TEST(FilesystemDirs, RemoveChildNonEmptyDir) {
    Filesystem fs;
    auto d = fs.add_child(INODE_ROOT, "d", InodeType::Directory);
    fs.add_child(d.value(), "f", InodeType::File);
    EXPECT_EQ(fs.remove_child(INODE_ROOT, "d").error(), E::ERR_NOT_EMPTY);
    EXPECT_TRUE(fs.lookup_child(INODE_ROOT, "d").is_ok());
}

TEST(FilesystemDirs, RemoveChildNotFound) {
    Filesystem fs;
    EXPECT_EQ(fs.remove_child(INODE_ROOT, "nope").error(), E::ERR_NOT_FOUND);
}

TEST(FilesystemDirs, ListChildrenEmpty) {
    Filesystem fs;
    auto l = fs.list_children(INODE_ROOT);
    ASSERT_TRUE(l.is_ok());
    EXPECT_TRUE(l.value().empty());
}

TEST(FilesystemDirs, ListChildrenPopulated) {
    Filesystem fs;
    fs.add_child(INODE_ROOT, "f", InodeType::File);
    fs.add_child(INODE_ROOT, "d", InodeType::Directory);
    auto l = fs.list_children(INODE_ROOT);
    ASSERT_TRUE(l.is_ok());
    ASSERT_EQ(l.value().size(), 2u);
    for (const auto& e : l.value()) {
        if (e.name == "f") {
            EXPECT_EQ(e.type, InodeType::File);
        } else if (e.name == "d") {
            EXPECT_EQ(e.type, InodeType::Directory);
        } else {
            ADD_FAILURE() << "unexpected entry " << e.name;
        }
    }
}

TEST(FilesystemDirs, ListChildrenNotADir) {
    Filesystem fs;
    auto f = fs.add_child(INODE_ROOT, "f", InodeType::File);
    EXPECT_EQ(fs.list_children(f.value()).error(), E::ERR_NOT_A_DIRECTORY);
}

TEST(FilesystemDirs, ListChildrenNotFound) {
    Filesystem fs;
    EXPECT_EQ(fs.list_children(999).error(), E::ERR_NOT_FOUND);
}

TEST(FilesystemDirs, PathOf) {
    Filesystem fs;
    EXPECT_EQ(fs.path_of(INODE_ROOT).value(), "/");
    fs.mkdir("/a");
    fs.mkdir("/a/b");
    EXPECT_EQ(fs.path_of(fs.resolve_path("/a/b").value()).value(), "/a/b");
    auto b = fs.resolve_path("/a/b").value();
    fs.mv("/a", "/z");  // path follows renames
    EXPECT_EQ(fs.path_of(b).value(), "/z/b");
    fs.rm_rf("/z");
    EXPECT_EQ(fs.path_of(b).error(), E::ERR_NOT_FOUND);
}
