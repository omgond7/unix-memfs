// End to end over mutual TLS (MFS-076): the multi-client scenarios of MFS-047, but with every
// byte travelling through TLS 1.2/1.3 to authenticated clients.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <iostream>
#include <thread>

#include "test_tls_util.h"

using namespace minifs;
using E = ErrorCode;
using minifs_test::Cli;
using minifs_test::LogCapture;
using minifs_test::TempDir;
using minifs_test::TestServer;
using minifs_test::TlsFixture;
using Bytes = std::vector<uint8_t>;

namespace {
struct Remote {
    TlsFixture f;
    std::unique_ptr<TestServer> ts;

    Remote() {
        ts = std::make_unique<TestServer>(minifs_test::make_tls_transport(f.server_config()), "127.0.0.1:0");
    }
    // A client with its own certificate (CN = name), issued by the test CA.
    std::unique_ptr<Cli> client(const std::string& name) {
        auto cert = f.ca.issue("cert_" + name + std::to_string(next_++), name, {}, {}, "client");
        return minifs_test::tls_cli(*ts, f.client_config(cert));
    }
    std::atomic<int> next_{0};
};
}  // namespace

TEST(Remote, RemoteThreeClientsSharedFS) {
    Remote r;
    ASSERT_TRUE(r.ts->listening());
    auto a = r.client("alice"), b = r.client("bob"), c = r.client("carol");
    ASSERT_TRUE(a->connected() && b->connected() && c->connected());

    EXPECT_TRUE(a->ok(MkdirRequest{"/projects"}));
    EXPECT_EQ(b->ls("/"), std::vector<std::string>{"projects"});
    EXPECT_TRUE(b->ok(TouchRequest{"/projects/notes"}));
    EXPECT_TRUE(b->ok(WriteRequest{"/projects/notes", {'h', 'i'}}));
    EXPECT_EQ(c->ls("/projects"), std::vector<std::string>{"notes"});
    EXPECT_EQ(std::get<ReadResponse>(c->call(ReadRequest{"/projects/notes"})).data, (Bytes{'h', 'i'}));
    EXPECT_TRUE(c->ok(MvRequest{"/projects/notes", "/projects/renamed"}));
    EXPECT_EQ(a->ls("/projects"), std::vector<std::string>{"renamed"});
    EXPECT_TRUE(a->ok(RmRfRequest{"/projects"}));
    EXPECT_TRUE(b->ls("/").empty());
    EXPECT_TRUE(c->ls("/").empty());
}

TEST(Remote, RemoteIndependentCWDs) {
    Remote r;
    auto a = r.client("alice"), b = r.client("bob"), c = r.client("carol");
    ASSERT_TRUE(a->connected() && b->connected() && c->connected());
    a->call(MkdirRequest{"/a"});
    a->call(MkdirRequest{"/b"});
    a->call(CdRequest{"/a"});
    b->call(CdRequest{"/b"});
    EXPECT_EQ(a->pwd(), "/a");
    EXPECT_EQ(b->pwd(), "/b");
    EXPECT_EQ(c->pwd(), "/");
    a->call(TouchRequest{"x"});
    b->call(TouchRequest{"x"});     // the same relative name lands in different directories
    EXPECT_EQ(c->ls("/a"), std::vector<std::string>{"x"});
    EXPECT_EQ(c->ls("/b"), std::vector<std::string>{"x"});
    c->call(CdRequest{"/a"});
    EXPECT_EQ(b->pwd(), "/b");      // one client's cd never moves another
}

TEST(Remote, RemoteConcurrentOps) {
    Remote r;
    constexpr int N = 6, ROUNDS = 40;
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < N; ++t) {
        threads.emplace_back([&, t] {
            auto c = r.client("user" + std::to_string(t));
            if (!c->connected()) { failures++; return; }
            const std::string home = "/home" + std::to_string(t);
            if (!c->ok(MkdirRequest{home}) || !c->ok(CdRequest{home})) { failures++; return; }
            for (int i = 0; i < ROUNDS; ++i) {
                const std::string f = "f" + std::to_string(i);
                if (!c->ok(TouchRequest{f})) failures++;
                if (!c->ok(WriteRequest{f, Bytes(2000, static_cast<uint8_t>(i))})) failures++;
                auto rd = c->call(ReadRequest{f});
                auto* data = std::get_if<ReadResponse>(&rd);
                if (!data || data->data != Bytes(2000, static_cast<uint8_t>(i))) failures++;
                if (i % 3 == 0 && !c->ok(RmRequest{f})) failures++;
                if (!c->ok(MkdirRequest{"/shared_" + std::to_string(t) + "_" + std::to_string(i)})) failures++;
            }
        });
    }
    for (auto& t : threads) t.join();
    EXPECT_EQ(failures.load(), 0);
    auto check = r.client("auditor");
    EXPECT_EQ(check->ls("/").size(), static_cast<size_t>(N + N * ROUNDS));
    for (int t = 0; t < N; ++t) {
        size_t expected = 0;
        for (int i = 0; i < ROUNDS; ++i) expected += (i % 3 != 0);
        EXPECT_EQ(check->ls("/home" + std::to_string(t)).size(), expected) << t;
    }
}

TEST(Remote, RemoteClientDisconnect) {
    Remote r;
    auto stay1 = r.client("alice"), stay2 = r.client("bob");
    stay1->call(MkdirRequest{"/keep"});
    stay2->call(CdRequest{"/keep"});
    {
        auto leaver = r.client("leaver");
        leaver->call(MkdirRequest{"/leaver_dir"});
        leaver->call(CdRequest{"/leaver_dir"});
    }   // vanishes without a goodbye
    {
        // ...and another client dies in the middle of the TLS handshake.
        std::string h, p;
        minifs::split_host_port(r.ts->address(), &h, &p);
        auto fd = connect_tcp_fd(h, p, 2000);
        ASSERT_TRUE(fd.is_ok());
        const uint8_t partial_hello[] = {0x16, 0x03, 0x01, 0x00, 0x30, 0x01};
        ::send(fd.value(), partial_hello, sizeof(partial_hello), 0);
        ::close(fd.value());
    }
    EXPECT_TRUE(stay1->connected() && stay2->connected());
    EXPECT_EQ(stay2->pwd(), "/keep");
    EXPECT_TRUE(stay2->ok(TouchRequest{"after"}));
    EXPECT_EQ(stay1->ls("/keep"), std::vector<std::string>{"after"});
    EXPECT_EQ(stay1->ls("/"), (std::vector<std::string>{"keep", "leaver_dir"}));   // the leaver's work persists
}

TEST(Remote, RemoteAllCommandsWork) {
    Remote r;
    auto c = r.client("alice");
    ASSERT_TRUE(c->connected());
    std::ostringstream out, err;
    auto run = [&](const std::string& line) {
        out.str("");
        err.str("");
        c->c.run_line(line, out, err);
        return out.str();
    };
    EXPECT_EQ(run("pwd"), "/\n");
    EXPECT_EQ(run("mkdir /d"), "OK\n");
    EXPECT_EQ(run("cd /d"), "OK\n");
    EXPECT_EQ(run("pwd"), "/d\n");
    EXPECT_EQ(run("touch f"), "OK\n");
    EXPECT_EQ(run("write f 'hello over tls'"), "OK\n");
    EXPECT_EQ(run("append f '!'"), "OK\n");
    EXPECT_EQ(run("read f"), "hello over tls!\n");
    EXPECT_NE(run("stat f").find("size: 15"), std::string::npos);
    EXPECT_EQ(run("ls"), "f\n");
    EXPECT_NE(run("ls -l").find(" f\n"), std::string::npos);
    EXPECT_EQ(run("mv f g"), "OK\n");
    EXPECT_EQ(run("ls"), "g\n");
    EXPECT_EQ(run("truncate g"), "OK\n");
    EXPECT_EQ(run("read g"), "");
    EXPECT_EQ(run("rm g"), "OK\n");
    EXPECT_EQ(run("cd /"), "OK\n");
    EXPECT_EQ(run("mkdir /d/e"), "OK\n");
    EXPECT_EQ(run("rm -rf /d"), "OK\n");
    EXPECT_EQ(run("ls"), "");
    EXPECT_NE(run("stats").find("transport"), std::string::npos);
    EXPECT_NE(run("stats").find(": tls"), std::string::npos);
    EXPECT_NE(run("help").find("mkdir"), std::string::npos);
    EXPECT_EQ(err.str(), "");
}

TEST(Remote, ServerStatsAndLogsSeeTheAuthenticatedClients) {
    LogCapture cap(LogLevel::Info);
    Remote r;
    auto a = r.client("alice"), b = r.client("bob");
    a->call(PwdRequest{});
    b->call(PwdRequest{});
    const std::string log = cap.text();
    EXPECT_NE(log.find("identity=alice"), std::string::npos) << log;
    EXPECT_NE(log.find("identity=bob"), std::string::npos) << log;
    EXPECT_NE(log.find("transport=tls"), std::string::npos) << log;
}

TEST(Remote, PersistenceWorksThroughTls) {
    TlsFixture f;
    TempDir data;
    StorageConfig sc;
    sc.dir = data.path();
    {
        Server server;
        ASSERT_TRUE(server.enable_persistence(sc, nullptr, SyncMode::None).is_ok());
        ASSERT_TRUE(server.listen_on(minifs_test::make_tls_transport(f.server_config()), "127.0.0.1:0").is_ok());
        std::thread loop([&] { server.accept_loop(); });
        Client c;
        std::string h, p;
        minifs::split_host_port(server.address(), &h, &p);
        ASSERT_TRUE(c.connect_tls(h, p, f.client_config()).is_ok());
        ASSERT_TRUE(c.handshake().is_ok());
        ASSERT_TRUE(std::holds_alternative<OkResponse>(c.call(MkdirRequest{"/durable"}).value()));
        ASSERT_TRUE(std::holds_alternative<OkResponse>(c.call(TouchRequest{"/durable/f"}).value()));
        c.close();
        server.shutdown();
        loop.join();
    }
    Server again;
    ASSERT_TRUE(again.enable_persistence(sc, nullptr, SyncMode::None).is_ok());
    ASSERT_TRUE(again.listen_on(minifs_test::make_tls_transport(f.server_config()), "127.0.0.1:0").is_ok());
    std::thread loop([&] { again.accept_loop(); });
    Client c;
    std::string h, p;
    minifs::split_host_port(again.address(), &h, &p);
    ASSERT_TRUE(c.connect_tls(h, p, f.client_config()).is_ok());
    ASSERT_TRUE(c.handshake().is_ok());
    auto ls = c.call(LsRequest{"/durable"});
    ASSERT_TRUE(ls.is_ok());
    EXPECT_EQ(std::get<LsResponse>(ls.value()).entries, std::vector<std::string>{"f"});
    c.close();
    again.shutdown();
    loop.join();
}

// --- Baseline latency: unix socket vs TCP vs TLS (measured, not asserted tightly) ---

namespace {
double median_round_trip_us(Cli& c, int n) {
    for (int i = 0; i < 200; ++i) c.call(PwdRequest{});     // warm up
    std::vector<double> us;
    us.reserve(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
        const auto a = std::chrono::steady_clock::now();
        c.call(PwdRequest{});
        const auto b = std::chrono::steady_clock::now();
        us.push_back(std::chrono::duration<double, std::micro>(b - a).count());
    }
    std::sort(us.begin(), us.end());
    return us[us.size() / 2];
}
}  // namespace

TEST(Remote, TransportLatencyBaseline) {
    TlsFixture f;
    TestServer uds;
    TestServer tcp(std::make_unique<TcpTransport>(), "127.0.0.1:0");
    TestServer tls(minifs_test::make_tls_transport(f.server_config()), "127.0.0.1:0");
    Cli cu(uds);
    auto ct = minifs_test::tcp_cli(tcp);
    auto cs = minifs_test::tls_cli(tls, f.client_config());
    ASSERT_TRUE(cu.connected() && ct->connected() && cs->connected());

    const double u = median_round_trip_us(cu, 3000);
    const double t = median_round_trip_us(*ct, 3000);
    const double s = median_round_trip_us(*cs, 3000);
    RecordProperty("median_us_unix", std::to_string(u));
    RecordProperty("median_us_tcp", std::to_string(t));
    RecordProperty("median_us_tls", std::to_string(s));
    std::cout << "[latency] median round trip of a 'pwd' request: unix " << u << " us, tcp " << t << " us, tls " << s
              << " us (tls/unix = " << s / u << "x)\n";
    // No hard performance claim - only that nothing is pathologically slow (e.g. Nagle's 40 ms stalls).
    EXPECT_LT(u, 5000.0);
    EXPECT_LT(t, 5000.0);
    EXPECT_LT(s, 5000.0);
}
