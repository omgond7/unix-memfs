#include <gtest/gtest.h>

#include <sstream>

#include "test_util.h"

using namespace minifs;
using minifs_test::TestServer;

namespace {
struct Shell {
    TestServer ts;
    Client c;
    std::ostringstream out, err;
    Shell() {
        EXPECT_TRUE(ts.listening());
        EXPECT_TRUE(c.connect(ts.path()).is_ok());
        EXPECT_TRUE(c.handshake().is_ok());
    }
    Client::Outcome run(const std::string& line) {
        out.str("");
        err.str("");
        return c.run_line(line, out, err);
    }
};
}  // namespace

TEST(ClientServer, ClientConnects) {
    TestServer ts;
    Client c;
    ASSERT_TRUE(c.connect(ts.path()).is_ok());
    ASSERT_TRUE(c.handshake().is_ok());
    EXPECT_EQ(c.negotiated_version(), 1);
    EXPECT_TRUE(c.connected());
}

TEST(ClientServer, ClientMkdirLs) {
    Shell s;
    s.run("mkdir /test");
    EXPECT_EQ(s.out.str(), "OK\n");
    s.run("ls");
    EXPECT_EQ(s.out.str(), "test\n");
    s.run("mkdir /alpha");
    s.run("ls /");
    EXPECT_EQ(s.out.str(), "alpha\ntest\n");
    s.run("mkdir /test");
    EXPECT_EQ(s.err.str(), "Error: already exists\n");
    EXPECT_EQ(s.out.str(), "");
}

TEST(ClientServer, ClientTouchRm) {
    Shell s;
    s.run("touch /f");
    EXPECT_EQ(s.out.str(), "OK\n");
    s.run("ls");
    EXPECT_EQ(s.out.str(), "f\n");
    s.run("rm /f");
    EXPECT_EQ(s.out.str(), "OK\n");
    s.run("ls");
    EXPECT_EQ(s.out.str(), "");
    s.run("rm /f");
    EXPECT_EQ(s.err.str(), "Error: not found\n");
}

TEST(ClientServer, ClientServerDisconnect) {
    auto shell = std::make_unique<Shell>();
    shell->run("mkdir /a");
    shell->ts.stop();
    EXPECT_EQ(shell->run("ls"), Client::Outcome::Disconnected);
    EXPECT_EQ(shell->err.str(), "Error: server disconnected\n");
    EXPECT_FALSE(shell->c.connected());
    // Further commands fail cleanly rather than crash.
    EXPECT_EQ(shell->run("pwd"), Client::Outcome::Disconnected);
}

TEST(ClientServer, ClientInvalidCommand) {
    Shell s;
    EXPECT_EQ(s.run("frobnicate"), Client::Outcome::Continue);
    EXPECT_NE(s.err.str().find("unknown command"), std::string::npos);
    s.run("mkdir");
    EXPECT_EQ(s.err.str(), "usage: mkdir <path>\n");
    s.run("ls 'unterminated");
    EXPECT_NE(s.err.str().find("unclosed"), std::string::npos);
    EXPECT_EQ(s.out.str(), "");
    EXPECT_TRUE(s.c.connected());  // bad input never reaches the server or drops the connection
}

TEST(ClientServer, ExitAndHelpAreClientSide) {
    Shell s;
    EXPECT_EQ(s.run("exit"), Client::Outcome::Exit);
    EXPECT_EQ(s.run("help"), Client::Outcome::Continue);
    EXPECT_NE(s.out.str().find("mkdir"), std::string::npos);
    EXPECT_EQ(s.run(""), Client::Outcome::Continue);
    EXPECT_EQ(s.run("   "), Client::Outcome::Continue);
}

TEST(ClientServer, FileCommandsEndToEnd) {
    Shell s;
    s.run("touch /f");
    s.run("write /f 'hello world'");
    EXPECT_EQ(s.out.str(), "OK\n");
    s.run("read /f");
    EXPECT_EQ(s.out.str(), "hello world\n");
    s.run("append /f '!'");
    s.run("read /f");
    EXPECT_EQ(s.out.str(), "hello world!\n");
    s.run("stat /f");
    EXPECT_NE(s.out.str().find("type: file"), std::string::npos);
    EXPECT_NE(s.out.str().find("size: 12"), std::string::npos);
    s.run("truncate /f");
    s.run("read /f");
    EXPECT_EQ(s.out.str(), "");
    s.run("write /missing x");
    EXPECT_EQ(s.err.str(), "Error: not found\n");
}

TEST(ClientServer, NavigationAndMv) {
    Shell s;
    s.run("mkdir /a");
    s.run("cd /a");
    s.run("pwd");
    EXPECT_EQ(s.out.str(), "/a\n");
    s.run("touch f");
    s.run("mv f g");
    s.run("ls");
    EXPECT_EQ(s.out.str(), "g\n");
    s.run("cd ..");
    s.run("pwd");
    EXPECT_EQ(s.out.str(), "/\n");
    s.run("rm -rf /a");
    s.run("ls");
    EXPECT_EQ(s.out.str(), "");
}

TEST(ClientServer, LsLongFormat) {
    Shell s;
    s.run("mkdir /d");
    s.run("touch /f");
    s.run("write /f abc");
    s.run("ls -l");
    std::string o = s.out.str();
    EXPECT_NE(o.find("d "), std::string::npos);
    EXPECT_NE(o.find(" d\n"), std::string::npos);
    EXPECT_NE(o.find("- "), std::string::npos);
    EXPECT_NE(o.find("         3 "), std::string::npos);  // right-aligned size column
    EXPECT_NE(o.find(" f\n"), std::string::npos);
}

TEST(ClientServer, ReplLoopsUntilExit) {
    Shell s;
    std::istringstream in("mkdir /x\nls\nexit\nmkdir /never\n");
    std::ostringstream out, err;
    EXPECT_EQ(s.c.repl(in, out, err, true), 0);
    EXPECT_EQ(out.str(), "minifs> OK\nminifs> x\nminifs> ");
    EXPECT_EQ(err.str(), "");
    s.run("ls");
    EXPECT_EQ(s.out.str(), "x\n");  // "mkdir /never" was not executed
}

TEST(ClientServer, ReplEndsOnEofAndOnDisconnect) {
    {
        Shell s;
        std::istringstream in("pwd\n");
        std::ostringstream out, err;
        EXPECT_EQ(s.c.repl(in, out, err, false), 0);
        EXPECT_EQ(out.str(), "/\n");
    }
    {
        Shell s;
        s.ts.stop();
        std::istringstream in("pwd\npwd\n");
        std::ostringstream out, err;
        EXPECT_EQ(s.c.repl(in, out, err, false), 1);
        EXPECT_NE(err.str().find("server disconnected"), std::string::npos);
    }
}

TEST(ClientServer, TwoClientsShareFilesystemButNotCwd) {
    TestServer ts;
    Client a, b;
    ASSERT_TRUE(a.connect(ts.path()).is_ok() && a.handshake().is_ok());
    ASSERT_TRUE(b.connect(ts.path()).is_ok() && b.handshake().is_ok());
    std::ostringstream out, err;
    a.run_line("mkdir /shared", out, err);
    a.run_line("cd /shared", out, err);
    out.str("");
    b.run_line("ls", out, err);
    EXPECT_EQ(out.str(), "shared\n");   // b sees a's directory...
    out.str("");
    b.run_line("pwd", out, err);
    EXPECT_EQ(out.str(), "/\n");        // ...but is still in /
}
