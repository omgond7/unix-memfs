// Connection limits and timeouts (MFS-074): a remote server must survive abandoned, stalled,
// slow and excessive clients.
#include <gtest/gtest.h>

#include <dirent.h>

#include <thread>

#include "test_tls_util.h"

using namespace minifs;
using namespace std::chrono_literals;
using E = ErrorCode;
using minifs_test::Cli;
using minifs_test::TestServer;
using minifs_test::TlsFixture;
using Bytes = std::vector<uint8_t>;

namespace {
template <typename Pred>
bool eventually(Pred p, int ms = 4000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        if (p()) return true;
        std::this_thread::sleep_for(5ms);
    }
    return p();
}

uint64_t stat_of(Cli& c, const std::string& name) {
    auto r = c.call(StatsRequest{});
    if (auto* s = std::get_if<StatsResponse>(&r)) {
        for (const auto& e : s->entries) if (e.name == name && e.value.find_first_not_of("0123456789") == std::string::npos) return std::stoull(e.value);
    }
    return UINT64_MAX;
}

std::unique_ptr<TestServer> tcp_server(const ServerOptions& o) {
    return std::make_unique<TestServer>(std::make_unique<TcpTransport>(), "127.0.0.1:0", o);
}

// Connects over plain TCP and returns what the HELLO handshake says.
Result<void> hello_over_tcp(TestServer& ts, Client& c) {
    std::string h, p;
    minifs::split_host_port(ts.address(), &h, &p);
    auto r = c.connect_tcp(h, p);
    if (r.is_err()) return r;
    return c.handshake();
}

size_t open_fds() {
    size_t n = 0;
    if (DIR* d = ::opendir("/dev/fd")) { while (::readdir(d)) ++n; ::closedir(d); }
    return n;
}

Bytes hello_frame() {
    auto body = encode_frame_body({PROTOCOL_VERSION, 1, OP_HELLO}, encode_request(HelloRequest{PROTOCOL_VERSION}).value()).value();
    Bytes out{static_cast<uint8_t>(body.size()), 0, 0, 0};
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

// Decodes the first protocol frame in `bytes` as an ErrorResponse code (OK if none).
ErrorCode error_code_in(const std::string& bytes) {
    if (bytes.size() < 4) return E::OK;
    const uint32_t len = static_cast<uint8_t>(bytes[0]) | (static_cast<uint8_t>(bytes[1]) << 8);
    if (bytes.size() < 4 + len) return E::OK;
    Bytes body(bytes.begin() + 4, bytes.begin() + 4 + len);
    auto f = decode_frame_body(body.data(), body.size());
    if (f.is_err() || f.value().header.opcode != OP_ERROR) return E::OK;
    auto r = decode_response(f.value().header.opcode, f.value().payload);
    return r.is_ok() ? std::get<ErrorResponse>(r.value()).code : E::OK;
}
}  // namespace

TEST(ConnectionLimits, DefaultsAreSane) {
    ServerOptions o;
    EXPECT_EQ(o.max_connections, 64u);
    EXPECT_EQ(o.timeouts.idle_ms, 0);          // no idle limit unless asked for (local use)
    EXPECT_EQ(o.timeouts.handshake_ms, 10000);
    EXPECT_EQ(o.timeouts.frame_ms, 30000);
    EXPECT_EQ(o.timeouts.write_ms, 30000);
}

TEST(ConnectionLimits, ConnectionLimitEnforced) {
    ServerOptions o;
    o.max_connections = 3;
    auto ts = tcp_server(o);
    ASSERT_TRUE(ts->listening());
    std::vector<std::unique_ptr<Cli>> held;
    for (int i = 0; i < 3; ++i) {
        held.push_back(minifs_test::tcp_cli(*ts));
        ASSERT_TRUE(held.back()->connected()) << i;
    }
    // Connection N+1 is turned away with an explicit reason.
    Client fourth;
    auto r = hello_over_tcp(*ts, fourth);
    ASSERT_TRUE(r.is_err());
    EXPECT_EQ(r.error(), E::ERR_RESOURCE_LIMIT);

    // Those inside are unaffected, and the refusal is counted.
    EXPECT_TRUE(held[0]->ok(MkdirRequest{"/still_works"}));
    EXPECT_GE(stat_of(*held[1], "connections_rejected"), 1u);
    EXPECT_EQ(stat_of(*held[1], "connections_active"), 3u);
}

TEST(ConnectionLimits, ConnectionLimitIsEnforcedOverTlsToo) {
    TlsFixture f;
    ServerOptions o;
    o.max_connections = 2;
    TestServer ts(minifs_test::make_tls_transport(f.server_config()), "127.0.0.1:0", o);
    ASSERT_TRUE(ts.listening());
    auto a = minifs_test::tls_cli(ts, f.client_config());
    auto b = minifs_test::tls_cli(ts, f.client_config());
    ASSERT_TRUE(a->connected() && b->connected());

    Client third;
    std::string h, p;
    minifs::split_host_port(ts.address(), &h, &p);
    ASSERT_TRUE(third.connect_tls(h, p, f.client_config()).is_ok());   // the handshake itself works...
    auto hs = third.handshake();
    ASSERT_TRUE(hs.is_err());
    EXPECT_EQ(hs.error(), E::ERR_RESOURCE_LIMIT);                      // ...the error is delivered over TLS
}

TEST(ConnectionLimits, ConnectionLimitConfigurable) {
    for (size_t limit : {size_t{1}, size_t{2}, size_t{5}}) {
        ServerOptions o;
        o.max_connections = limit;
        auto ts = tcp_server(o);
        std::vector<std::unique_ptr<Cli>> held;
        for (size_t i = 0; i < limit; ++i) {
            held.push_back(minifs_test::tcp_cli(*ts));
            ASSERT_TRUE(held.back()->connected()) << "limit " << limit << " client " << i;
        }
        Client extra;
        EXPECT_EQ(hello_over_tcp(*ts, extra).error(), E::ERR_RESOURCE_LIMIT) << "limit " << limit;
    }
    ServerOptions unlimited;
    unlimited.max_connections = 0;
    auto ts = tcp_server(unlimited);
    std::vector<std::unique_ptr<Cli>> many;
    for (int i = 0; i < 20; ++i) {
        many.push_back(minifs_test::tcp_cli(*ts));
        ASSERT_TRUE(many.back()->connected());
    }
}

TEST(ConnectionLimits, DisconnectedSlotFreed) {
    ServerOptions o;
    o.max_connections = 1;
    auto ts = tcp_server(o);
    auto first = minifs_test::tcp_cli(*ts);
    ASSERT_TRUE(first->connected());
    Client blocked;
    EXPECT_EQ(hello_over_tcp(*ts, blocked).error(), E::ERR_RESOURCE_LIMIT);

    first->c.close();
    ASSERT_TRUE(eventually([&] { return ts->server().active_connections() == 0; }));
    auto second = minifs_test::tcp_cli(*ts);
    EXPECT_TRUE(second->connected());       // the slot is reusable
    EXPECT_TRUE(second->ok(PwdRequest{}));
}

TEST(ConnectionLimits, ConnectionsStillHandshakingCountAgainstTheLimit) {
    TlsFixture f;
    ServerOptions o;
    o.max_connections = 2;
    o.timeouts.handshake_ms = 600;
    TestServer ts(minifs_test::make_tls_transport(f.server_config()), "127.0.0.1:0", o);
    ASSERT_TRUE(ts.listening());

    // Two sockets that connect and then say nothing hold both slots...
    std::string h, p;
    minifs::split_host_port(ts.address(), &h, &p);
    auto s1 = connect_tcp_fd(h, p, 2000), s2 = connect_tcp_fd(h, p, 2000);
    ASSERT_TRUE(s1.is_ok() && s2.is_ok());
    ASSERT_TRUE(eventually([&] { return ts.server().active_connections() == 2; }));

    Client legit;
    ASSERT_TRUE(legit.connect_tls(h, p, f.client_config()).is_ok());
    EXPECT_EQ(legit.handshake().error(), E::ERR_RESOURCE_LIMIT);

    // ...until the handshake deadline expires; then the slots come back.
    ASSERT_TRUE(eventually([&] { return ts.server().active_connections() == 0; }, 5000));
    auto ok = minifs_test::tls_cli(ts, f.client_config());
    EXPECT_TRUE(ok->connected());
    ::close(s1.value());
    ::close(s2.value());
}

TEST(ConnectionLimits, IdleTimeoutClosesConnection) {
    ServerOptions o;
    o.timeouts.idle_ms = 300;
    auto ts = tcp_server(o);
    auto watcher = minifs_test::tcp_cli(*ts);        // keeps itself busy, so it is never idle
    auto idle = minifs_test::tcp_cli(*ts);
    ASSERT_TRUE(watcher->connected() && idle->connected());
    EXPECT_TRUE(idle->ok(PwdRequest{}));

    for (int i = 0; i < 8; ++i) {                      // 8 x 100 ms: well past the idle limit
        std::this_thread::sleep_for(100ms);
        ASSERT_TRUE(watcher->ok(PwdRequest{}));
    }
    EXPECT_TRUE(eventually([&] { return stat_of(*watcher, "idle_timeouts") >= 1; }));

    // The idle client is told why, and then it is gone.
    auto r = idle->call(PwdRequest{});
    auto* err = std::get_if<ErrorResponse>(&r);
    ASSERT_NE(err, nullptr);
    EXPECT_EQ(err->code, E::ERR_TIMEOUT);
    EXPECT_FALSE(idle->ok(PwdRequest{}));
    EXPECT_TRUE(eventually([&] { return ts->server().active_connections() == 1; }));    // only the watcher remains
}

TEST(ConnectionLimits, ActiveConnectionNotTimedOut) {
    ServerOptions o;
    o.timeouts.idle_ms = 400;
    auto ts = tcp_server(o);
    auto c = minifs_test::tcp_cli(*ts);
    ASSERT_TRUE(c->connected());
    for (int i = 0; i < 12; ++i) {                     // 12 x 150 ms = 1.8 s of use, 4x the idle limit
        ASSERT_TRUE(c->ok(TouchRequest{"/f" + std::to_string(i)})) << i;
        std::this_thread::sleep_for(150ms);
    }
    EXPECT_EQ(stat_of(*c, "idle_timeouts"), 0u);
}

TEST(ConnectionLimits, UnixSocketsHaveNoIdleLimitByDefault) {
    minifs_test::TestServer ts;
    Cli c(ts);
    ASSERT_TRUE(c.connected());
    std::this_thread::sleep_for(700ms);
    EXPECT_TRUE(c.ok(PwdRequest{}));
}

TEST(ConnectionLimits, ASilentClientIsDroppedAfterTheHandshakeTimeout) {
    ServerOptions o;
    o.timeouts.handshake_ms = 300;
    auto ts = tcp_server(o);
    const auto t0 = std::chrono::steady_clock::now();
    auto raw = minifs_test::raw_tcp_exchange(ts->address(), {}, 3000);      // connect, send nothing
    ASSERT_TRUE(raw.connected);
    EXPECT_TRUE(raw.closed_by_server);
    EXPECT_LT(std::chrono::steady_clock::now() - t0, 2500ms);
    EXPECT_EQ(error_code_in(raw.received), E::ERR_TIMEOUT) << "the client is told why";
    EXPECT_TRUE(eventually([&] { return ts->server().active_connections() == 0; }));
}

TEST(ConnectionLimits, ASlowLorisFrameIsDropped) {
    ServerOptions o;
    o.timeouts.frame_ms = 300;
    auto ts = tcp_server(o);
    // A valid HELLO, then half a length prefix, then silence.
    Bytes data = hello_frame();
    data.push_back(50);
    data.push_back(0);
    auto raw = minifs_test::raw_tcp_exchange(ts->address(), data, 3000);
    ASSERT_TRUE(raw.connected);
    EXPECT_TRUE(raw.closed_by_server);
    EXPECT_TRUE(eventually([&] { return ts->server().active_connections() == 0; }));
}

TEST(ConnectionLimits, ASlowReaderDoesNotHoldAThreadForever) {
    ServerOptions o;
    o.timeouts.write_ms = 400;
    auto ts = tcp_server(o);
    auto admin = minifs_test::tcp_cli(*ts);
    ASSERT_TRUE(admin->connected());
    admin->call(TouchRequest{"/big"});
    ASSERT_TRUE(admin->ok(WriteRequest{"/big", Bytes(4 * 1024 * 1024, 7)}));

    // A client that asks for the 4 MiB file again and again and never reads a byte back.
    std::string h, p;
    minifs::split_host_port(ts->address(), &h, &p);
    auto fd = connect_tcp_fd(h, p, 2000);
    ASSERT_TRUE(fd.is_ok());
    int small = 4096;
    ::setsockopt(fd.value(), SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
    auto send_frame = [&](uint32_t id, uint16_t op, const Bytes& payload) {
        auto body = encode_frame_body({PROTOCOL_VERSION, id, op}, payload).value();
        Bytes out{static_cast<uint8_t>(body.size()), static_cast<uint8_t>(body.size() >> 8), 0, 0};
        out.insert(out.end(), body.begin(), body.end());
        ::send(fd.value(), out.data(), out.size(), 0);
    };
    send_frame(1, OP_HELLO, encode_request(HelloRequest{1}).value());
    for (uint32_t i = 0; i < 20; ++i) send_frame(2 + i, OP_READ, encode_request(ReadRequest{"/big"}).value());

    EXPECT_TRUE(eventually([&] { return stat_of(*admin, "connections_active") == 1; }, 6000))
        << "the stalled connection kept its thread";
    ::close(fd.value());
}

TEST(ConnectionLimits, AFloodOfRejectedConnectionsIsBounded) {
    ServerOptions o;
    o.max_connections = 1;
    o.max_pending_rejections = 4;
    o.timeouts.handshake_ms = 500;
    auto ts = tcp_server(o);
    auto holder = minifs_test::tcp_cli(*ts);
    ASSERT_TRUE(holder->connected());

    std::string h, p;
    minifs::split_host_port(ts->address(), &h, &p);
    std::vector<int> flood;
    for (int i = 0; i < 80; ++i) {
        auto fd = connect_tcp_fd(h, p, 2000);
        if (fd.is_ok()) flood.push_back(fd.value());
    }
    ASSERT_GE(flood.size(), 70u);
    EXPECT_TRUE(eventually([&] { return stat_of(*holder, "connections_rejected") >= flood.size() - 5; }));

    // Threads stay bounded by the limit plus the rejection allowance (a few finished ones may await reaping).
    EXPECT_LE(ts->server().connection_threads(), 1u + 4u + 8u);
    EXPECT_TRUE(holder->ok(MkdirRequest{"/unharmed"}));                 // service for the legitimate client never stopped
    for (int fd : flood) ::close(fd);
}

TEST(ConnectionLimits, RejectionsLeakNothing) {
    ServerOptions o;
    o.max_connections = 1;
    auto ts = tcp_server(o);
    auto holder = minifs_test::tcp_cli(*ts);
    ASSERT_TRUE(holder->connected());
    { Client warm; hello_over_tcp(*ts, warm); }
    std::this_thread::sleep_for(100ms);
    const size_t before = open_fds();
    for (int i = 0; i < 50; ++i) {
        Client c;
        EXPECT_EQ(hello_over_tcp(*ts, c).error(), E::ERR_RESOURCE_LIMIT);
    }
    EXPECT_TRUE(eventually([&] { return open_fds() <= before + 2; })) << "descriptors leaked: " << before << " -> " << open_fds();
}
