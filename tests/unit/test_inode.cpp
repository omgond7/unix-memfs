#include <gtest/gtest.h>

#include <chrono>

#include "minifs/inode.h"

using namespace minifs;

TEST(InodeTable, AllocateReturnsUniqueIds) {
    InodeTable t;
    EXPECT_EQ(t.allocate(InodeType::File, "a", INODE_ROOT), 2u);
    EXPECT_EQ(t.allocate(InodeType::File, "b", INODE_ROOT), 3u);
    EXPECT_EQ(t.allocate(InodeType::Directory, "c", INODE_ROOT), 4u);
}

TEST(InodeTable, AllocateFileInode) {
    InodeTable t;
    auto ino = t.allocate(InodeType::File, "f.txt", INODE_ROOT);
    const Inode* n = t.get(ino);
    ASSERT_NE(n, nullptr);
    EXPECT_EQ(n->metadata.type, InodeType::File);
    EXPECT_EQ(n->metadata.name, "f.txt");
    EXPECT_EQ(n->metadata.size, 0u);
    EXPECT_TRUE(n->content.empty());
    EXPECT_EQ(n->metadata.created_at, n->metadata.modified_at);
}

TEST(InodeTable, AllocateDirInode) {
    InodeTable t;
    auto ino = t.allocate(InodeType::Directory, "d", INODE_ROOT);
    const Inode* n = t.get(ino);
    ASSERT_NE(n, nullptr);
    EXPECT_EQ(n->metadata.type, InodeType::Directory);
    EXPECT_TRUE(n->children.empty());
}

TEST(InodeTable, GetExistingInode) {
    InodeTable t;
    auto ino = t.allocate(InodeType::File, "x", INODE_ROOT);
    ASSERT_NE(t.get(ino), nullptr);
    EXPECT_EQ(t.get(ino)->metadata.ino, ino);
    EXPECT_TRUE(t.exists(ino));
}

TEST(InodeTable, GetNonexistentInode) {
    InodeTable t;
    EXPECT_EQ(t.get(999), nullptr);
    EXPECT_FALSE(t.exists(999));
}

TEST(InodeTable, GetInvalidInode) {
    InodeTable t;
    EXPECT_EQ(t.get(INODE_INVALID), nullptr);
}

TEST(InodeTable, DeallocateInode) {
    InodeTable t;
    auto ino = t.allocate(InodeType::File, "x", INODE_ROOT);
    t.deallocate(ino);
    EXPECT_EQ(t.get(ino), nullptr);
}

TEST(InodeTable, DeallocatePreservesOthers) {
    InodeTable t;
    auto a = t.allocate(InodeType::File, "a", INODE_ROOT);
    auto b = t.allocate(InodeType::File, "b", INODE_ROOT);
    t.deallocate(a);
    ASSERT_NE(t.get(b), nullptr);
    EXPECT_EQ(t.get(b)->metadata.name, "b");
}

TEST(InodeTable, CountReflectsAllocations) {
    InodeTable t;
    EXPECT_EQ(t.count(), 0u);
    auto a = t.allocate(InodeType::File, "a", INODE_ROOT);
    t.allocate(InodeType::File, "b", INODE_ROOT);
    EXPECT_EQ(t.count(), 2u);
    t.deallocate(a);
    EXPECT_EQ(t.count(), 1u);
}

TEST(InodeTable, InodesNeverReused) {
    InodeTable t;
    auto a = t.allocate(InodeType::File, "a", INODE_ROOT);
    t.deallocate(a);
    auto b = t.allocate(InodeType::File, "a", INODE_ROOT);
    EXPECT_NE(a, b);
    EXPECT_GT(b, a);
    EXPECT_EQ(t.next_ino(), b + 1);
}

TEST(InodeTable, ParentInodeTracked) {
    InodeTable t;
    auto d = t.allocate(InodeType::Directory, "d", INODE_ROOT);
    auto f = t.allocate(InodeType::File, "f", d);
    EXPECT_EQ(t.get(f)->metadata.parent_ino, d);
}

TEST(InodeTable, TimestampsAreReasonable) {
    // Timestamps are floored to whole microseconds (the persisted resolution), so the
    // lower bound must be floored too: on Linux system_clock has nanosecond precision
    // and an unfloored `before` can exceed the stored value by a few hundred ns.
    const auto before = std::chrono::time_point_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now());
    InodeTable t;
    auto ino = t.allocate(InodeType::File, "x", INODE_ROOT);
    auto after = std::chrono::system_clock::now();
    const auto& m = t.get(ino)->metadata;
    EXPECT_GE(m.created_at, before);
    EXPECT_LE(m.created_at, after);
    EXPECT_GE(m.modified_at, before);
    EXPECT_LE(m.modified_at, after);
}

TEST(InodeTable, CreateRoot) {
    InodeTable t;
    EXPECT_TRUE(t.create_root());
    const Inode* r = t.get(INODE_ROOT);
    ASSERT_NE(r, nullptr);
    EXPECT_EQ(r->metadata.type, InodeType::Directory);
    EXPECT_EQ(r->metadata.name, "/");
    EXPECT_EQ(r->metadata.parent_ino, INODE_ROOT);
    EXPECT_FALSE(t.create_root());
    EXPECT_EQ(t.allocate(InodeType::File, "a", INODE_ROOT), 2u);
}
