#include <gtest/gtest.h>

#include "minifs/filesystem.h"

using namespace minifs;
using E = ErrorCode;

namespace {
// Builds /a/b/c (dirs) and /file (file); returns inode numbers via members.
struct Tree {
    Filesystem fs;
    InodeNumber a, b, c, file;
    Tree() {
        a = fs.add_child(INODE_ROOT, "a", InodeType::Directory).value();
        b = fs.add_child(a, "b", InodeType::Directory).value();
        c = fs.add_child(b, "c", InodeType::Directory).value();
        file = fs.add_child(INODE_ROOT, "file", InodeType::File).value();
    }
};
}  // namespace

// --- Absolute (MFS-013) ---

TEST(PathResolution, ResolveRoot) {
    Tree t;
    EXPECT_EQ(t.fs.resolve_path("/").value(), INODE_ROOT);
}

TEST(PathResolution, ResolveSingleLevel) {
    Tree t;
    EXPECT_EQ(t.fs.resolve_path("/a").value(), t.a);
}

TEST(PathResolution, ResolveMultiLevel) {
    Tree t;
    EXPECT_EQ(t.fs.resolve_path("/a/b/c").value(), t.c);
}

TEST(PathResolution, ResolveNotFound) {
    Tree t;
    EXPECT_EQ(t.fs.resolve_path("/nonexistent").error(), E::ERR_NOT_FOUND);
}

TEST(PathResolution, ResolveIntermediateNotFound) {
    Tree t;
    EXPECT_EQ(t.fs.resolve_path("/a/nonexistent/c").error(), E::ERR_NOT_FOUND);
}

TEST(PathResolution, ResolveIntermediateIsFile) {
    Tree t;
    EXPECT_EQ(t.fs.resolve_path("/file/child").error(), E::ERR_NOT_A_DIRECTORY);
}

TEST(PathResolution, ResolveFinalFileOk) {
    Tree t;
    EXPECT_EQ(t.fs.resolve_path("/file").value(), t.file);
}

TEST(PathResolution, ResolveParentRoot) {
    Tree t;
    auto r = t.fs.resolve_parent("/foo");
    ASSERT_TRUE(r.is_ok());
    EXPECT_EQ(r.value().parent_ino, INODE_ROOT);
    EXPECT_EQ(r.value().child_name, "foo");
}

TEST(PathResolution, ResolveParentDeep) {
    Tree t;
    auto r = t.fs.resolve_parent("/a/b/c");
    ASSERT_TRUE(r.is_ok());
    EXPECT_EQ(r.value().parent_ino, t.b);
    EXPECT_EQ(r.value().child_name, "c");
}

TEST(PathResolution, ResolveParentMissingIntermediate) {
    Tree t;
    EXPECT_EQ(t.fs.resolve_parent("/x/y").error(), E::ERR_NOT_FOUND);
}

TEST(PathResolution, ResolveParentIntermediateIsFile) {
    Tree t;
    EXPECT_EQ(t.fs.resolve_parent("/file/y").error(), E::ERR_NOT_A_DIRECTORY);
}

TEST(PathResolution, ResolveParentOfRootIsInvalid) {
    Tree t;
    EXPECT_EQ(t.fs.resolve_parent("/").error(), E::ERR_INVALID_PATH);
}

TEST(PathResolution, ResolveRepeatedSlashes) {
    Tree t;
    EXPECT_EQ(t.fs.resolve_path("//a///b").value(), t.b);
}

TEST(PathResolution, ResolveTrailingSlash) {
    Tree t;
    EXPECT_EQ(t.fs.resolve_path("/a/b/").value(), t.b);
}

// --- Relative (MFS-014) ---

TEST(PathResolution, ResolveRelativeSimple) {
    Tree t;
    EXPECT_EQ(t.fs.resolve_path("b", t.a).value(), t.b);
}

TEST(PathResolution, ResolveRelativeDeep) {
    Tree t;
    EXPECT_EQ(t.fs.resolve_path("b/c", t.a).value(), t.c);
}

TEST(PathResolution, ResolveRelativeDotDot) {
    Tree t;
    auto other = t.fs.add_child(INODE_ROOT, "other", InodeType::Directory).value();
    EXPECT_EQ(t.fs.resolve_path("../other", t.a).value(), other);
}

TEST(PathResolution, ResolveRelativeDotDotAtRoot) {
    Tree t;
    EXPECT_EQ(t.fs.resolve_path("..", INODE_ROOT).value(), INODE_ROOT);
    EXPECT_EQ(t.fs.resolve_path("../../..", INODE_ROOT).value(), INODE_ROOT);
}

TEST(PathResolution, ResolveAbsoluteIgnoresCwd) {
    Tree t;
    EXPECT_EQ(t.fs.resolve_path("/a", t.c).value(), t.a);
}

TEST(PathResolution, ResolveRelativeDot) {
    Tree t;
    EXPECT_EQ(t.fs.resolve_path(".", t.a).value(), t.a);
}

TEST(PathResolution, ResolveCwdDeleted) {
    Tree t;
    ASSERT_TRUE(t.fs.rm_rf("/a").is_ok());
    EXPECT_EQ(t.fs.resolve_path("b", t.a).error(), E::ERR_CWD_DELETED);
    EXPECT_EQ(t.fs.resolve_path("/file", t.a).value(), t.file);  // absolute still fine
}

TEST(PathResolution, ResolveCwdIsFile) {
    Tree t;
    EXPECT_EQ(t.fs.resolve_path("x", t.file).error(), E::ERR_NOT_A_DIRECTORY);
}

TEST(PathResolution, ResolveRelativeMultipleDotDot) {
    Tree t;
    auto cc = t.fs.add_child(INODE_ROOT, "c", InodeType::Directory).value();
    EXPECT_EQ(t.fs.resolve_path("../../c", t.b).value(), cc);
}

TEST(PathResolution, ResolveRelativeDotDotThroughSubdir) {
    Tree t;
    EXPECT_EQ(t.fs.resolve_path("../b/c", t.b).value(), t.c);
}

TEST(PathResolution, ResolveParentRelative) {
    Tree t;
    auto r = t.fs.resolve_parent("new", t.b);
    ASSERT_TRUE(r.is_ok());
    EXPECT_EQ(r.value().parent_ino, t.b);
    EXPECT_EQ(r.value().child_name, "new");
}

TEST(PathResolution, ResolveParentRelativeDotDot) {
    Tree t;
    auto r = t.fs.resolve_parent("../new", t.b);
    ASSERT_TRUE(r.is_ok());
    EXPECT_EQ(r.value().parent_ino, t.a);
}

TEST(PathResolution, ResolveParentCwdDeleted) {
    Tree t;
    t.fs.rm_rf("/a");
    EXPECT_EQ(t.fs.resolve_parent("x", t.a).error(), E::ERR_CWD_DELETED);
}

TEST(PathResolution, ResolveEmptyPath) {
    Tree t;
    EXPECT_EQ(t.fs.resolve_path("").error(), E::ERR_INVALID_PATH);
}
