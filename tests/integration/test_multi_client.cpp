// Multi-client integration (MFS-047). The first test drives the real fsserver
// binary as a separate process; the rest use an in-process server.
#include <gtest/gtest.h>

#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <thread>

#include "test_util.h"

extern char** environ;

using namespace minifs;
using E = ErrorCode;
using Bytes = std::vector<uint8_t>;
using minifs_test::Cli;
using minifs_test::TestServer;

TEST(MultiClient, ThreeClientsSharedFS) {
    // Launch the real server binary (built by `make all`, which `make test` requires).
    char tmpl[] = "/tmp/mfsXXXXXX";
    std::string dir = ::mkdtemp(tmpl);
    const std::string sock = dir + "/s.sock";
    ASSERT_EQ(::access("./fsserver", X_OK), 0) << "run from the repo root after `make all`";

    pid_t pid = 0;
    char arg0[] = "fsserver";
    char arg1[] = "--memory-only";
    std::string arg2 = sock;
    char* argv[] = {arg0, arg1, const_cast<char*>(arg2.c_str()), nullptr};
    ASSERT_EQ(::posix_spawn(&pid, "./fsserver", nullptr, nullptr, argv, environ), 0);

    std::unique_ptr<Cli> c1;
    for (int i = 0; i < 300; ++i) {  // wait up to 3s for the socket to accept
        c1 = std::make_unique<Cli>(sock);
        if (c1->connected()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(c1 && c1->connected()) << "fsserver did not start listening";
    Cli c2(sock), c3(sock);
    ASSERT_TRUE(c2.connected());
    ASSERT_TRUE(c3.connected());

    // Every client sees every other client's changes.
    EXPECT_TRUE(c1->ok(MkdirRequest{"/projects"}));
    EXPECT_EQ(c2.ls("/"), std::vector<std::string>{"projects"});
    EXPECT_TRUE(c2.ok(TouchRequest{"/projects/notes"}));
    EXPECT_TRUE(c2.ok(WriteRequest{"/projects/notes", {'h', 'i'}}));
    EXPECT_EQ(c3.ls("/projects"), std::vector<std::string>{"notes"});
    auto r = c3.call(ReadRequest{"/projects/notes"});
    EXPECT_EQ(std::get<ReadResponse>(r).data, (Bytes{'h', 'i'}));
    EXPECT_TRUE(c3.ok(MvRequest{"/projects/notes", "/projects/renamed"}));
    EXPECT_EQ(c1->ls("/projects"), std::vector<std::string>{"renamed"});
    EXPECT_TRUE(c1->ok(RmRfRequest{"/projects"}));
    EXPECT_TRUE(c2.ls("/").empty());
    EXPECT_TRUE(c3.ls("/").empty());

    // Orderly shutdown on SIGTERM: exit code 0, socket file removed.
    ASSERT_EQ(::kill(pid, SIGTERM), 0);
    int status = 0;
    ASSERT_EQ(::waitpid(pid, &status, 0), pid);
    EXPECT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
    struct stat st;
    EXPECT_NE(::stat(sock.c_str(), &st), 0);
    ::rmdir(dir.c_str());
}

TEST(MultiClient, IndependentCWDs) {
    TestServer ts;
    Cli a(ts), b(ts), c(ts);
    a.call(MkdirRequest{"/a"});
    a.call(MkdirRequest{"/b"});
    a.call(MkdirRequest{"/c"});
    a.call(CdRequest{"/a"});
    b.call(CdRequest{"/b"});
    // c stays at /
    EXPECT_EQ(a.pwd(), "/a");
    EXPECT_EQ(b.pwd(), "/b");
    EXPECT_EQ(c.pwd(), "/");
    a.call(TouchRequest{"x"});
    b.call(TouchRequest{"x"});   // same relative name, different directories
    c.call(TouchRequest{"x"});
    EXPECT_EQ(a.ls("/a"), std::vector<std::string>{"x"});
    EXPECT_EQ(a.ls("/b"), std::vector<std::string>{"x"});
    EXPECT_EQ(c.ls("/"), (std::vector<std::string>{"a", "b", "c", "x"}));
    // A cd in one client never moves another.
    c.call(CdRequest{"/c"});
    EXPECT_EQ(a.pwd(), "/a");
    EXPECT_EQ(b.pwd(), "/b");
}

TEST(MultiClient, ConcurrentOperations) {
    TestServer ts;
    constexpr int N = 4, ROUNDS = 40;
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < N; ++t) {
        threads.emplace_back([&, t] {
            Cli c(ts);
            if (!c.connected()) { failures++; return; }
            const std::string home = "/home" + std::to_string(t);
            if (!c.ok(MkdirRequest{home}) || !c.ok(CdRequest{home})) { failures++; return; }
            for (int i = 0; i < ROUNDS; ++i) {
                const std::string f = "f" + std::to_string(i);
                if (!c.ok(TouchRequest{f})) failures++;
                if (!c.ok(WriteRequest{f, Bytes(10, static_cast<uint8_t>(i))})) failures++;
                if (!c.ok(MkdirRequest{"/shared_" + std::to_string(t) + "_" + std::to_string(i)})) failures++;
                if (i % 3 == 0 && !c.ok(RmRequest{f})) failures++;
            }
            // Operations on the shared root interleave with the others' but never disturb our home.
            auto l = c.ls();
            size_t expected = 0;
            for (int i = 0; i < ROUNDS; ++i) expected += (i % 3 != 0);
            if (l.size() != expected) failures++;
        });
    }
    for (auto& t : threads) t.join();
    EXPECT_EQ(failures.load(), 0);

    Cli check(ts);
    EXPECT_EQ(check.ls("/").size(), static_cast<size_t>(N + N * ROUNDS));  // homes + shared_* dirs
}

TEST(MultiClient, ClientDisconnectNoEffect) {
    TestServer ts;
    Cli stay1(ts), stay2(ts);
    stay1.call(MkdirRequest{"/keep"});
    stay2.call(CdRequest{"/keep"});
    {
        Cli leaver(ts);
        leaver.call(MkdirRequest{"/leaver_dir"});
        leaver.call(CdRequest{"/leaver_dir"});
    }  // disconnects abruptly
    {
        int fd = minifs_test::connect_raw(ts.path());  // another one dies mid-handshake
        ::close(fd);
    }
    EXPECT_TRUE(stay1.connected() && stay2.connected());
    EXPECT_EQ(stay2.pwd(), "/keep");               // cwd untouched
    EXPECT_TRUE(stay2.ok(TouchRequest{"after"}));
    EXPECT_EQ(stay1.ls("/keep"), std::vector<std::string>{"after"});
    EXPECT_EQ(stay1.ls("/"), (std::vector<std::string>{"keep", "leaver_dir"}));  // its work persists
}

TEST(MultiClient, ManyClientsComeAndGo) {
    TestServer ts;
    Cli anchor(ts);
    for (int i = 0; i < 30; ++i) {
        Cli c(ts);
        ASSERT_TRUE(c.connected()) << i;
        EXPECT_TRUE(c.ok(MkdirRequest{"/n" + std::to_string(i)}));
    }
    EXPECT_EQ(anchor.ls("/").size(), 30u);
    EXPECT_EQ(anchor.pwd(), "/");
}
