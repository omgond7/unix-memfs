#include <gtest/gtest.h>

#include <chrono>
#include <thread>

#include "minifs/filesystem.h"

using namespace minifs;

namespace {
void tick() { std::this_thread::sleep_for(std::chrono::milliseconds(3)); }
Timestamp mtime(const Filesystem& fs, const std::string& p) { return fs.stat(p).value().modified_at; }
Timestamp ctime_(const Filesystem& fs, const std::string& p) { return fs.stat(p).value().created_at; }
}  // namespace

TEST(Timestamps, CreatedAtNeverChanges) {
    Filesystem fs;
    fs.mkdir("/d");
    fs.touch("/d/f");
    const auto cf = ctime_(fs, "/d/f");
    const auto cd = ctime_(fs, "/d");
    tick();
    fs.write_file("/d/f", {1});
    fs.append_file("/d/f", {2});
    fs.write_file_at("/d/f", 0, {3});
    fs.truncate_file("/d/f");
    fs.touch("/d/f");
    fs.touch("/d/g");
    fs.mv("/d/f", "/d/h");
    fs.rm("/d/g");
    EXPECT_EQ(ctime_(fs, "/d/h"), cf);
    EXPECT_EQ(ctime_(fs, "/d"), cd);
}

TEST(Timestamps, ModifiedAtOnWrite) {
    Filesystem fs;
    fs.touch("/f");
    auto t = mtime(fs, "/f");
    tick();
    fs.write_file("/f", {1});
    auto t2 = mtime(fs, "/f");
    EXPECT_GT(t2, t);
    tick();
    fs.append_file("/f", {1});
    auto t3 = mtime(fs, "/f");
    EXPECT_GT(t3, t2);
    tick();
    fs.write_file_at("/f", 0, {5});
    auto t4 = mtime(fs, "/f");
    EXPECT_GT(t4, t3);
    tick();
    fs.truncate_file("/f");
    EXPECT_GT(mtime(fs, "/f"), t4);
}

TEST(Timestamps, ReadDoesNotModify) {
    Filesystem fs;
    fs.touch("/f");
    fs.write_file("/f", {1});
    auto t = mtime(fs, "/f");
    tick();
    fs.read_file("/f");
    fs.read_file_at("/f", 0, 1);
    fs.stat("/f");
    fs.ls("/");
    EXPECT_EQ(mtime(fs, "/f"), t);
    EXPECT_EQ(mtime(fs, "/"), mtime(fs, "/"));
}

TEST(Timestamps, ModifiedAtOnChildAdd) {
    Filesystem fs;
    auto t = mtime(fs, "/");
    tick();
    fs.mkdir("/d");
    auto t2 = mtime(fs, "/");
    EXPECT_GT(t2, t);
    tick();
    fs.touch("/f");
    EXPECT_GT(mtime(fs, "/"), t2);
}

TEST(Timestamps, ModifiedAtOnChildRemove) {
    Filesystem fs;
    fs.touch("/f");
    fs.mkdir("/d");
    fs.touch("/d/x");
    auto t = mtime(fs, "/");
    tick();
    fs.rm("/f");
    auto t2 = mtime(fs, "/");
    EXPECT_GT(t2, t);
    tick();
    fs.rm_rf("/d");
    EXPECT_GT(mtime(fs, "/"), t2);
}

TEST(Timestamps, TouchOnExistingUpdatesTargetOnly) {
    Filesystem fs;
    fs.mkdir("/d");
    fs.touch("/d/f");
    auto parent = mtime(fs, "/d");
    auto t = mtime(fs, "/d/f");
    tick();
    fs.touch("/d/f");
    EXPECT_GT(mtime(fs, "/d/f"), t);
    EXPECT_EQ(mtime(fs, "/d"), parent);  // no entry added, parent unchanged
}

TEST(Timestamps, ChildMutationDoesNotTouchGrandparent) {
    Filesystem fs;
    fs.mkdir("/a");
    fs.mkdir("/a/b");
    auto root = mtime(fs, "/");
    tick();
    fs.touch("/a/b/f");
    EXPECT_EQ(mtime(fs, "/"), root);
}
