// TCP transport (MFS-071).
#include <gtest/gtest.h>

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include <atomic>
#include <regex>
#include <thread>

#include "minifs/connect.h"
#include "minifs/socket_transport.h"
#include "minifs/stream_connection.h"
#include "test_tls_util.h"

using namespace minifs;
using E = ErrorCode;
using minifs_test::Cli;
using minifs_test::TestServer;
using Bytes = std::vector<uint8_t>;

namespace {
std::unique_ptr<TestServer> tcp_server(const ServerOptions& o = ServerOptions()) {
    return std::make_unique<TestServer>(std::make_unique<TcpTransport>(), "127.0.0.1:0", o);
}
}  // namespace

TEST(TcpTransport, TcpServerListens) {
    auto ts = tcp_server();
    ASSERT_TRUE(ts->listening());
    std::smatch m;
    const std::string addr = ts->address();
    ASSERT_TRUE(std::regex_match(addr, m, std::regex(R"(127\.0\.0\.1:(\d+))"))) << addr;
    EXPECT_NE(std::stoi(m[1]), 0) << "port 0 must be resolved to the real port";
    auto raw = minifs_test::raw_tcp_exchange(addr, {}, 200);
    EXPECT_TRUE(raw.connected);
}

TEST(TcpTransport, TcpClientConnects) {
    auto ts = tcp_server();
    auto c = minifs_test::tcp_cli(*ts);
    ASSERT_TRUE(c->connected());
    EXPECT_EQ(c->c.negotiated_version(), PROTOCOL_VERSION);
    EXPECT_EQ(c->pwd(), "/");
}

TEST(TcpTransport, TcpMkdirLs) {
    auto ts = tcp_server();
    auto c = minifs_test::tcp_cli(*ts);
    ASSERT_TRUE(c->connected());
    EXPECT_TRUE(c->ok(MkdirRequest{"/over_tcp"}));
    EXPECT_TRUE(c->ok(TouchRequest{"/over_tcp/f"}));
    EXPECT_TRUE(c->ok(WriteRequest{"/over_tcp/f", {0, 1, 2, 255}}));
    EXPECT_EQ(c->ls("/"), std::vector<std::string>{"over_tcp"});
    EXPECT_EQ(std::get<ReadResponse>(c->call(ReadRequest{"/over_tcp/f"})).data, (Bytes{0, 1, 2, 255}));
    EXPECT_EQ(c->err(MkdirRequest{"/over_tcp"}), E::ERR_ALREADY_EXISTS);
}

TEST(TcpTransport, TcpMultipleClients) {
    auto ts = tcp_server();
    constexpr int N = 8;
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < N; ++i) {
        threads.emplace_back([&, i] {
            auto c = minifs_test::tcp_cli(*ts);
            if (!c->connected()) { failures++; return; }
            for (int k = 0; k < 20; ++k) {
                if (!c->ok(TouchRequest{"/c" + std::to_string(i) + "_" + std::to_string(k)})) failures++;
            }
        });
    }
    for (auto& t : threads) t.join();
    EXPECT_EQ(failures.load(), 0);
    auto check = minifs_test::tcp_cli(*ts);
    EXPECT_EQ(check->ls("/").size(), static_cast<size_t>(N * 20));
}

TEST(TcpTransport, TcpPeerInfo) {
    TcpTransport t;
    ASSERT_TRUE(t.listen("127.0.0.1:0").is_ok());
    std::string host, port;
    ASSERT_TRUE(split_host_port(t.local_address(), &host, &port));
    auto client = connect_tcp(host, port);
    ASSERT_TRUE(client.is_ok());
    auto accepted = t.accept();
    ASSERT_TRUE(accepted.is_ok());
    ASSERT_NE(accepted.value(), nullptr);

    // The server sees the client's ephemeral address; the client sees the server's.
    EXPECT_TRUE(std::regex_match(accepted.value()->peer_info(), std::regex(R"(127\.0\.0\.1:\d+)")));
    EXPECT_EQ(client.value()->peer_info(), t.local_address());
    sockaddr_in local{};
    socklen_t len = sizeof(local);
    ::getsockname(dynamic_cast<StreamConnection&>(*client.value()).fd(), reinterpret_cast<sockaddr*>(&local), &len);
    EXPECT_EQ(accepted.value()->peer_info(), "127.0.0.1:" + std::to_string(ntohs(local.sin_port)));

    // TCP_NODELAY on the accepted socket (small request/response frames must not wait for Nagle).
    int nodelay = 0;
    socklen_t ol = sizeof(nodelay);
    ASSERT_EQ(::getsockopt(dynamic_cast<StreamConnection&>(*accepted.value()).fd(), IPPROTO_TCP, TCP_NODELAY, &nodelay, &ol), 0);
    EXPECT_NE(nodelay, 0);
    EXPECT_EQ(t.name(), "tcp");
}

TEST(TcpTransport, TcpShutdown) {
    auto ts = tcp_server();
    const std::string addr = ts->address();
    std::vector<std::unique_ptr<Cli>> clients;
    for (int i = 0; i < 4; ++i) clients.push_back(minifs_test::tcp_cli(*ts));
    for (auto& c : clients) ASSERT_TRUE(c->connected());

    const auto t0 = std::chrono::steady_clock::now();
    ts->stop();    // returns although four clients are connected and idle
    EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(3));
    for (auto& c : clients) EXPECT_FALSE(c->ok(PwdRequest{}));
    EXPECT_EQ(ts->server().session_count(), 0u);

    // The port is free again immediately (SO_REUSEADDR despite TIME_WAIT sockets).
    TcpTransport again;
    EXPECT_TRUE(again.listen(addr).is_ok());
}

TEST(TcpTransport, AddressParsing) {
    std::string h, p;
    EXPECT_TRUE(split_host_port("127.0.0.1:9090", &h, &p)); EXPECT_EQ(h, "127.0.0.1"); EXPECT_EQ(p, "9090");
    EXPECT_TRUE(split_host_port("[::1]:80", &h, &p)); EXPECT_EQ(h, "::1"); EXPECT_EQ(p, "80");
    EXPECT_TRUE(split_host_port(":1234", &h, &p)); EXPECT_EQ(h, "");
    EXPECT_TRUE(split_host_port("example.com:0", &h, &p));
    for (const char* bad : {"", "nohost", "1.2.3.4:", "1.2.3.4:99999", "1.2.3.4:12x", "[::1]", "[::1]80", "[::1:80", "a:b:c:"}) {
        EXPECT_FALSE(split_host_port(bad, &h, &p)) << bad;
    }
}

TEST(TcpTransport, ListenErrors) {
    TcpTransport a;
    EXPECT_TRUE(a.listen("not an address").is_err());
    EXPECT_TRUE(a.listen("127.0.0.1:99999").is_err());
    EXPECT_TRUE(a.listen("256.0.0.1:80").is_err());
    ASSERT_TRUE(a.listen("127.0.0.1:0").is_ok());
    EXPECT_EQ(a.listen("127.0.0.1:0").error(), E::ERR_INTERNAL);    // already listening
    TcpTransport b;
    EXPECT_TRUE(b.listen(a.local_address()).is_err()) << "the port is taken";
}

TEST(TcpTransport, EmptyHostMeansLoopbackNotEveryInterface) {
    TcpTransport t;
    ASSERT_TRUE(t.listen(":0").is_ok());
    EXPECT_EQ(t.local_address().rfind("127.0.0.1:", 0), 0u) << t.local_address();
}

TEST(TcpTransport, Ipv6Loopback) {
    TcpTransport t;
    if (t.listen("[::1]:0").is_err()) GTEST_SKIP() << "no IPv6 loopback on this machine";
    EXPECT_EQ(t.local_address().rfind("[::1]:", 0), 0u);
    std::string h, p;
    ASSERT_TRUE(split_host_port(t.local_address(), &h, &p));
    auto client = connect_tcp(h, p);
    ASSERT_TRUE(client.is_ok());
    auto accepted = t.accept();
    ASSERT_TRUE(accepted.is_ok() && accepted.value());
    ASSERT_TRUE(client.value()->write_frame({7}).is_ok());
    EXPECT_EQ(accepted.value()->read_frame().value(), Bytes{7});
}

TEST(TcpTransport, LargeFilesAndStatsOverTcp) {
    auto ts = tcp_server();
    auto c = minifs_test::tcp_cli(*ts);
    ASSERT_TRUE(c->connected());
    Bytes big(3 * 1024 * 1024);
    for (size_t i = 0; i < big.size(); ++i) big[i] = static_cast<uint8_t>(i * 31);
    c->call(TouchRequest{"/big"});
    EXPECT_TRUE(c->ok(WriteRequest{"/big", big}));
    EXPECT_EQ(std::get<ReadResponse>(c->call(ReadRequest{"/big"})).data, big);
    auto stats = std::get<StatsResponse>(c->call(StatsRequest{}));
    for (const auto& e : stats.entries) {
        if (e.name == "transport") {
            EXPECT_EQ(e.value, "tcp");
        }
    }
}

TEST(TcpTransport, ConnectingToNothingFailsFast) {
    Client c;
    const auto t0 = std::chrono::steady_clock::now();
    EXPECT_TRUE(c.connect_tcp("127.0.0.1", "1").is_err());     // nothing listens on port 1
    EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(5));
    EXPECT_FALSE(c.detail().empty());
    EXPECT_TRUE(c.connect_tcp("", "80").is_err());
}
