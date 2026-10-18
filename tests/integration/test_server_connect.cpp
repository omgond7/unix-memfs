#include <gtest/gtest.h>

#include <sys/stat.h>

#include <atomic>
#include <thread>
#include <vector>

#include "test_util.h"

using namespace minifs;
using minifs_test::TestServer;

TEST(ServerConnect, ServerStartsAndListens) {
    TestServer ts;
    ASSERT_TRUE(ts.listening());
    struct stat st;
    ASSERT_EQ(::stat(ts.path().c_str(), &st), 0);
    EXPECT_TRUE(S_ISSOCK(st.st_mode));
}

TEST(ServerConnect, ClientConnects) {
    TestServer ts;
    ASSERT_TRUE(ts.listening());
    Client c;
    ASSERT_TRUE(c.connect(ts.path()).is_ok());
    ASSERT_TRUE(c.handshake().is_ok());
    EXPECT_EQ(c.negotiated_version(), PROTOCOL_VERSION);
}

TEST(ServerConnect, ConnectToMissingSocketFails) {
    Client c;
    EXPECT_TRUE(c.connect("/tmp/mfs_definitely_missing.sock").is_err());
}

TEST(ServerConnect, MultipleClients) {
    TestServer ts;
    ASSERT_TRUE(ts.listening());
    constexpr int N = 8;
    std::vector<std::unique_ptr<Client>> clients;
    for (int i = 0; i < N; ++i) {
        clients.push_back(std::make_unique<Client>());
        ASSERT_TRUE(clients.back()->connect(ts.path()).is_ok());
        ASSERT_TRUE(clients.back()->handshake().is_ok());
    }
    // All connections are live at the same time and see the shared filesystem.
    for (int i = 0; i < N; ++i) {
        auto r = clients[i]->call(MkdirRequest{"/d" + std::to_string(i)});
        ASSERT_TRUE(r.is_ok());
        EXPECT_TRUE(std::holds_alternative<OkResponse>(r.value()));
    }
    auto ls = clients[0]->call(LsRequest{"/"});
    EXPECT_EQ(std::get<LsResponse>(ls.value()).entries.size(), static_cast<size_t>(N));
}

TEST(ServerConnect, ConcurrentClientsDoNotCorruptState) {
    TestServer ts;
    ASSERT_TRUE(ts.listening());
    constexpr int T = 6, PER = 30;
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < T; ++t) {
        threads.emplace_back([&, t] {
            Client c;
            if (c.connect(ts.path()).is_err() || c.handshake().is_err()) { failures++; return; }
            for (int i = 0; i < PER; ++i) {
                auto r = c.call(TouchRequest{"/f" + std::to_string(t) + "_" + std::to_string(i)});
                if (r.is_err() || !std::holds_alternative<OkResponse>(r.value())) failures++;
            }
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(failures.load(), 0);

    Client c;
    ASSERT_TRUE(c.connect(ts.path()).is_ok());
    ASSERT_TRUE(c.handshake().is_ok());
    auto ls = c.call(LsRequest{"/"});
    EXPECT_EQ(std::get<LsResponse>(ls.value()).entries.size(), static_cast<size_t>(T * PER));
}

TEST(ServerConnect, ServerShutdown) {
    auto ts = std::make_unique<TestServer>();
    ASSERT_TRUE(ts->listening());
    const std::string path = ts->path();
    Client c;
    ASSERT_TRUE(c.connect(path).is_ok());
    ASSERT_TRUE(c.handshake().is_ok());

    ts->stop();  // must return even though a client is still connected

    struct stat st;
    EXPECT_NE(::stat(path.c_str(), &st), 0);  // socket file removed
    auto r = c.call(PwdRequest{});            // connected client was disconnected
    EXPECT_TRUE(r.is_err());
    Client late;
    EXPECT_TRUE(late.connect(path).is_err());
}

TEST(ServerConnect, ShutdownBeforeAcceptLoopStarts) {
    Server s;
    char tmpl[] = "/tmp/mfsXXXXXX";
    std::string dir = ::mkdtemp(tmpl);
    ASSERT_TRUE(s.listen(dir + "/s.sock").is_ok());
    s.shutdown();
    s.accept_loop();  // returns immediately instead of blocking
    ::rmdir(dir.c_str());
}

TEST(ServerConnect, StaleSocketRemoved) {
    char tmpl[] = "/tmp/mfsXXXXXX";
    std::string dir = ::mkdtemp(tmpl);
    std::string path = dir + "/s.sock";
    // Simulate an unclean exit: a bound socket file with nobody listening.
    {
        int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        sockaddr_un addr;
        std::memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
        ASSERT_EQ(::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
        ::close(fd);
    }
    struct stat st;
    ASSERT_EQ(::stat(path.c_str(), &st), 0);

    Server s;
    ASSERT_TRUE(s.listen(path).is_ok());
    std::thread t([&] { s.accept_loop(); });
    Client c;
    EXPECT_TRUE(c.connect(path).is_ok());
    EXPECT_TRUE(c.handshake().is_ok());
    c.close();
    s.shutdown();
    t.join();
    ::rmdir(dir.c_str());
}

TEST(ServerConnect, OverlongSocketPathRejected) {
    Server s;
    EXPECT_EQ(s.listen("/tmp/" + std::string(200, 'x')).error(), ErrorCode::ERR_PATH_TOO_LONG);
}
