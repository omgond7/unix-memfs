#include <gtest/gtest.h>

#include "test_util.h"

using namespace minifs;
using E = ErrorCode;
using minifs_test::Cli;
using minifs_test::TestServer;

namespace {
// Client `a` sits in /gone/inner while client `b` deletes it.
struct TwoClients {
    TestServer ts;
    Cli a, b;
    TwoClients() : a(ts), b(ts) {
        a.call(MkdirRequest{"/gone"});
        a.call(MkdirRequest{"/gone/inner"});
        a.call(MkdirRequest{"/valid"});
        a.call(CdRequest{"/gone/inner"});
    }
};
}  // namespace

TEST(CwdDeletion, CwdDeletedReturnsError) {
    TwoClients s;
    ASSERT_TRUE(s.b.ok(RmRfRequest{"/gone/inner"}));
    EXPECT_EQ(s.a.err(LsRequest{""}), E::ERR_CWD_DELETED);
    EXPECT_EQ(s.a.err(LsLongRequest{""}), E::ERR_CWD_DELETED);
    EXPECT_EQ(s.a.err(MkdirRequest{"x"}), E::ERR_CWD_DELETED);
    EXPECT_EQ(s.a.err(TouchRequest{"x"}), E::ERR_CWD_DELETED);
    EXPECT_EQ(s.a.err(StatRequest{"x"}), E::ERR_CWD_DELETED);
    EXPECT_EQ(s.a.err(ReadRequest{"x"}), E::ERR_CWD_DELETED);
    EXPECT_EQ(s.a.err(WriteRequest{"x", {1}}), E::ERR_CWD_DELETED);
    EXPECT_EQ(s.a.err(RmRequest{"x"}), E::ERR_CWD_DELETED);
    EXPECT_EQ(s.a.err(MvRequest{"x", "y"}), E::ERR_CWD_DELETED);
}

TEST(CwdDeletion, SessionIsNotTerminated) {
    TwoClients s;
    s.b.call(RmRfRequest{"/gone"});
    EXPECT_EQ(s.a.err(LsRequest{""}), E::ERR_CWD_DELETED);
    EXPECT_TRUE(s.a.connected());
    EXPECT_TRUE(s.a.ok(LsRequest{"/"}));   // absolute paths do not need the cwd
    EXPECT_TRUE(s.a.ok(MkdirRequest{"/still_works"}));
}

TEST(CwdDeletion, CdToValidAfterDeletion) {
    TwoClients s;
    s.b.call(RmRfRequest{"/gone"});
    EXPECT_TRUE(s.a.ok(CdRequest{"/valid"}));
    EXPECT_EQ(s.a.pwd(), "/valid");
    EXPECT_TRUE(s.a.ok(TouchRequest{"f"}));
    EXPECT_EQ(s.a.ls(), std::vector<std::string>{"f"});
}

TEST(CwdDeletion, PwdAfterDeletion) {
    TwoClients s;
    EXPECT_EQ(s.a.pwd(), "/gone/inner");
    s.b.call(RmRfRequest{"/gone"});
    EXPECT_EQ(s.a.err(PwdRequest{}), E::ERR_CWD_DELETED);
}

TEST(CwdDeletion, CwdDeletedByRmRf) {
    TwoClients s;
    // Removing an ancestor of the cwd also deletes the cwd.
    ASSERT_TRUE(s.b.ok(RmRfRequest{"/gone"}));
    EXPECT_EQ(s.a.err(LsRequest{""}), E::ERR_CWD_DELETED);
    // The directory name being recreated does not resurrect the old inode.
    s.b.call(MkdirRequest{"/gone"});
    s.b.call(MkdirRequest{"/gone/inner"});
    EXPECT_EQ(s.a.err(LsRequest{""}), E::ERR_CWD_DELETED);
}

TEST(CwdDeletion, CdRelativeFromDeleted) {
    TwoClients s;
    s.b.call(RmRfRequest{"/gone"});
    EXPECT_EQ(s.a.err(CdRequest{"foo"}), E::ERR_CWD_DELETED);
    EXPECT_EQ(s.a.err(CdRequest{".."}), E::ERR_CWD_DELETED);
    EXPECT_EQ(s.a.err(CdRequest{"."}), E::ERR_CWD_DELETED);
    // ...but an absolute cd still recovers.
    EXPECT_TRUE(s.a.ok(CdRequest{"/"}));
    EXPECT_EQ(s.a.pwd(), "/");
}

TEST(CwdDeletion, DeletingOwnCwdWithDot) {
    TestServer ts;
    Cli a(ts);
    a.call(MkdirRequest{"/d"});
    a.call(CdRequest{"/d"});
    EXPECT_TRUE(a.ok(RmRequest{"."}));
    EXPECT_EQ(a.err(PwdRequest{}), E::ERR_CWD_DELETED);
    EXPECT_TRUE(a.ok(CdRequest{"/"}));
}

TEST(CwdDeletion, OtherSessionsAreUnaffected) {
    TwoClients s;
    Cli c(s.ts);
    c.call(CdRequest{"/valid"});
    s.b.call(RmRfRequest{"/gone"});
    EXPECT_EQ(c.pwd(), "/valid");
    EXPECT_TRUE(c.ok(TouchRequest{"f"}));
}
