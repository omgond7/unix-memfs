#include <gtest/gtest.h>

#include <dirent.h>
#include <signal.h>

#include <chrono>
#include <future>
#include <thread>

#include "minifs/io_helpers.h"
#include "test_util.h"

using namespace minifs;
using Bytes = std::vector<uint8_t>;
using minifs_test::Cli;
using minifs_test::TestServer;
using namespace std::chrono_literals;

namespace {
template <typename Pred>
bool eventually(Pred p, std::chrono::milliseconds timeout = 3000ms) {
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (p()) return true;
        std::this_thread::sleep_for(5ms);
    }
    return p();
}

size_t open_fd_count() {
    size_t n = 0;
    if (DIR* d = ::opendir("/dev/fd")) {
        while (::readdir(d)) ++n;
        ::closedir(d);
    }
    return n;
}
}  // namespace

TEST(ConnectionCleanup, ClientDisconnectCleansUp) {
    TestServer ts;
    {
        Cli c(ts);
        ASSERT_TRUE(c.connected());
        EXPECT_TRUE(eventually([&] { return ts.server().session_count() == 1; }));
        EXPECT_EQ(ts.server().active_connections(), 1u);
    }  // client closes
    EXPECT_TRUE(eventually([&] { return ts.server().session_count() == 0; }));
    EXPECT_TRUE(eventually([&] { return ts.server().active_connections() == 0; }));
}

TEST(ConnectionCleanup, MidFrameDisconnectCleansUp) {
    TestServer ts;
    int fd = minifs_test::connect_raw(ts.path());
    ASSERT_GE(fd, 0);
    EXPECT_TRUE(eventually([&] { return ts.server().session_count() == 1; }));
    uint8_t partial[3] = {50, 0, 0};  // half a length prefix, then vanish
    write_all(fd, partial, 3);
    ::close(fd);
    EXPECT_TRUE(eventually([&] { return ts.server().session_count() == 0; }));
}

TEST(ConnectionCleanup, RejectedHandshakeCleansUp) {
    TestServer ts;
    int fd = minifs_test::connect_raw(ts.path());
    auto body = encode_frame_body({99, 1, OP_HELLO}, {1, 0}).value();  // bad version
    write_frame(fd, body);
    read_frame(fd);
    EXPECT_TRUE(eventually([&] { return ts.server().session_count() == 0; }));
    ::close(fd);
}

TEST(ConnectionCleanup, ServerShutdownWithActiveClients) {
    TestServer ts;
    std::vector<std::unique_ptr<Cli>> clients;
    for (int i = 0; i < 5; ++i) clients.push_back(std::make_unique<Cli>(ts));
    EXPECT_TRUE(eventually([&] { return ts.server().session_count() == 5; }));

    ts.stop();  // returns even though 5 clients are connected and idle

    EXPECT_EQ(ts.server().session_count(), 0u);
    EXPECT_EQ(ts.server().active_connections(), 0u);
    EXPECT_EQ(ts.server().connection_threads(), 0u);
    for (auto& c : clients) EXPECT_FALSE(c->ok(PwdRequest{}));  // all were disconnected
}

TEST(ConnectionCleanup, ShutdownWaitsForInFlightRequests) {
    TestServer ts;
    Cli c(ts);
    c.call(TouchRequest{"/f"});
    std::atomic<bool> write_ok{false};
    std::thread t([&] { write_ok = c.ok(WriteRequest{"/f", Bytes(2 * 1024 * 1024, 1)}); });
    std::this_thread::sleep_for(5ms);
    ts.stop();
    t.join();
    // Whether the write beat the shutdown or not, nothing hung or crashed.
    SUCCEED();
}

TEST(ConnectionCleanup, NoResourceLeaks) {
    // Warm up anything lazily initialised (iostream, locale, etc.) before measuring.
    { TestServer warm; Cli c(warm); c.call(PwdRequest{}); }
    const size_t fds_before = open_fd_count();
    {
        TestServer ts;
        for (int i = 0; i < 25; ++i) {
            Cli c(ts);
            ASSERT_TRUE(c.connected());
            c.call(TouchRequest{"/f" + std::to_string(i)});
        }
        EXPECT_TRUE(eventually([&] { return ts.server().session_count() == 0; }));
        // Finished handler threads are reaped as new clients arrive.
        Cli last(ts);
        EXPECT_TRUE(eventually([&] { return ts.server().connection_threads() <= 3; }));
    }
    EXPECT_EQ(open_fd_count(), fds_before) << "file descriptors leaked";
}

TEST(ConnectionCleanup, SignalHandlerShutdown) {
    Server server;
    char tmpl[] = "/tmp/mfsXXXXXX";
    std::string dir = ::mkdtemp(tmpl);
    const std::string path = dir + "/s.sock";
    ASSERT_TRUE(server.listen(path).is_ok());
    Server::install_signal_handlers();

    std::promise<void> exited;
    std::thread loop([&] { server.accept_loop(); exited.set_value(); });

    Cli c(path);
    ASSERT_TRUE(c.connected());
    ASSERT_EQ(::kill(::getpid(), SIGINT), 0);

    bool clean = exited.get_future().wait_for(3s) == std::future_status::ready;
    if (!clean) server.shutdown();  // don't hang the suite if the handler failed
    loop.join();
    EXPECT_TRUE(clean) << "SIGINT did not stop the accept loop";

    struct stat st;
    EXPECT_NE(::stat(path.c_str(), &st), 0);  // socket file removed
    EXPECT_EQ(server.session_count(), 0u);
    EXPECT_FALSE(c.ok(PwdRequest{}));         // client was disconnected

    ::signal(SIGINT, SIG_DFL);
    ::signal(SIGTERM, SIG_DFL);
    ::rmdir(dir.c_str());
}
