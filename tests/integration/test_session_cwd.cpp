#include <gtest/gtest.h>

#include "test_util.h"

using namespace minifs;
using E = ErrorCode;
using minifs_test::Cli;
using minifs_test::TestServer;

TEST(SessionCwd, CdAbsolute) {
    TestServer ts;
    Cli c(ts);
    c.call(MkdirRequest{"/a"});
    EXPECT_TRUE(c.ok(CdRequest{"/a"}));
    EXPECT_EQ(c.pwd(), "/a");
}

TEST(SessionCwd, CdRelative) {
    TestServer ts;
    Cli c(ts);
    c.call(MkdirRequest{"/a"});
    c.call(MkdirRequest{"/a/b"});
    c.call(CdRequest{"/a"});
    EXPECT_TRUE(c.ok(CdRequest{"b"}));
    EXPECT_EQ(c.pwd(), "/a/b");
}

TEST(SessionCwd, CdDotDot) {
    TestServer ts;
    Cli c(ts);
    c.call(MkdirRequest{"/a"});
    c.call(MkdirRequest{"/a/b"});
    c.call(CdRequest{"/a/b"});
    EXPECT_TRUE(c.ok(CdRequest{".."}));
    EXPECT_EQ(c.pwd(), "/a");
    EXPECT_TRUE(c.ok(CdRequest{"../.."}));
    EXPECT_EQ(c.pwd(), "/");
    EXPECT_TRUE(c.ok(CdRequest{".."}));  // above root stays at root
    EXPECT_EQ(c.pwd(), "/");
}

TEST(SessionCwd, PwdRoot) {
    TestServer ts;
    Cli c(ts);
    EXPECT_EQ(c.pwd(), "/");
}

TEST(SessionCwd, PwdNested) {
    TestServer ts;
    Cli c(ts);
    c.call(MkdirRequest{"/a"});
    c.call(MkdirRequest{"/a/b"});
    c.call(MkdirRequest{"/a/b/c"});
    c.call(CdRequest{"/a/b/c"});
    EXPECT_EQ(c.pwd(), "/a/b/c");
}

TEST(SessionCwd, IndependentSessions) {
    TestServer ts;
    Cli a(ts), b(ts);
    a.call(MkdirRequest{"/x"});
    a.call(MkdirRequest{"/y"});
    a.call(CdRequest{"/x"});
    b.call(CdRequest{"/y"});
    EXPECT_EQ(a.pwd(), "/x");
    EXPECT_EQ(b.pwd(), "/y");
    a.call(TouchRequest{"fa"});
    b.call(TouchRequest{"fb"});
    EXPECT_EQ(a.ls("/x"), std::vector<std::string>{"fa"});
    EXPECT_EQ(b.ls("/y"), std::vector<std::string>{"fb"});
    EXPECT_EQ(a.ls(), std::vector<std::string>{"fa"});  // ls with no path uses the session's cwd
    EXPECT_EQ(b.ls(), std::vector<std::string>{"fb"});
}

TEST(SessionCwd, CdNotFound) {
    TestServer ts;
    Cli c(ts);
    EXPECT_EQ(c.err(CdRequest{"/nope"}), E::ERR_NOT_FOUND);
    EXPECT_EQ(c.pwd(), "/");
}

TEST(SessionCwd, CdToFile) {
    TestServer ts;
    Cli c(ts);
    c.call(TouchRequest{"/f"});
    EXPECT_EQ(c.err(CdRequest{"/f"}), E::ERR_NOT_A_DIRECTORY);
    EXPECT_EQ(c.pwd(), "/");
}

TEST(SessionCwd, RelativePathsUseSessionCwdForEveryCommand) {
    TestServer ts;
    Cli c(ts);
    c.call(MkdirRequest{"/w"});
    c.call(CdRequest{"/w"});
    EXPECT_TRUE(c.ok(MkdirRequest{"d"}));
    EXPECT_TRUE(c.ok(TouchRequest{"f"}));
    EXPECT_TRUE(c.ok(WriteRequest{"f", {1, 2}}));
    EXPECT_TRUE(c.ok(AppendRequest{"f", {3}}));
    EXPECT_TRUE(c.ok(StatRequest{"f"}));
    EXPECT_TRUE(c.ok(MvRequest{"f", "d"}));
    EXPECT_TRUE(c.ok(ReadRequest{"d/f"}));
    EXPECT_TRUE(c.ok(TruncateRequest{"d/f"}));
    EXPECT_TRUE(c.ok(RmRequest{"d/f"}));
    EXPECT_TRUE(c.ok(RmRfRequest{"d"}));
    EXPECT_TRUE(c.ls().empty());
    EXPECT_TRUE(c.ls("/").size() == 1);  // only /w at the root
}

TEST(SessionCwd, CwdSurvivesRenameOfDirectory) {
    TestServer ts;
    Cli a(ts), b(ts);
    a.call(MkdirRequest{"/old"});
    a.call(CdRequest{"/old"});
    b.call(MvRequest{"/old", "/new"});
    EXPECT_EQ(a.pwd(), "/new");   // tracked by inode, not by path string
    EXPECT_TRUE(a.ok(TouchRequest{"here"}));
    EXPECT_TRUE(b.ok(StatRequest{"/new/here"}));
}

TEST(SessionCwd, FreshConnectionStartsAtRoot) {
    TestServer ts;
    {
        Cli a(ts);
        a.call(MkdirRequest{"/d"});
        a.call(CdRequest{"/d"});
    }
    Cli b(ts);
    EXPECT_EQ(b.pwd(), "/");
}
