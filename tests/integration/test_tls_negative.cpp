// Negative security tests for the TLS transport (MFS-075): everything that must NOT work,
// and proof that the server stays healthy while being abused.
#include <gtest/gtest.h>

#include <dirent.h>

#include <random>
#include <thread>

#include "test_tls_util.h"

using namespace minifs;
using namespace std::chrono_literals;
using minifs_test::Cli;
using minifs_test::CertAuthority;
using minifs_test::IssuedCert;
using minifs_test::TestServer;
using minifs_test::TlsFixture;
using Bytes = std::vector<uint8_t>;

namespace {
struct Env {
    TlsFixture f;
    ServerOptions options;
    std::unique_ptr<TestServer> ts;
    explicit Env(int handshake_ms = 800) {
        options.timeouts.handshake_ms = handshake_ms;
        ts = std::make_unique<TestServer>(minifs_test::make_tls_transport(f.server_config()), "127.0.0.1:0", options);
    }
    std::unique_ptr<Cli> good() { return minifs_test::tls_cli(*ts, f.client_config()); }
};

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

size_t open_fds() {
    size_t n = 0;
    if (DIR* d = ::opendir("/dev/fd")) { while (::readdir(d)) ++n; ::closedir(d); }
    return n;
}

Bytes plain_hello_frame() {
    auto body = encode_frame_body({PROTOCOL_VERSION, 1, OP_HELLO}, encode_request(HelloRequest{PROTOCOL_VERSION}).value()).value();
    Bytes out{static_cast<uint8_t>(body.size()), 0, 0, 0};
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

Bytes bytes(const std::string& s) { return Bytes(s.begin(), s.end()); }
}  // namespace

// --- Bad client certificates ---

TEST(TlsNegative, SelfSignedClientRejected) {
    Env e;
    ASSERT_TRUE(e.ts->listening());
    IssuedCert self = CertAuthority::self_signed(e.f.dir.path(), "selfie", "alice");   // claims to be alice
    EXPECT_FALSE(minifs_test::tls_cli(*e.ts, e.f.client_config(self))->connected());

    minifs_test::RawTlsOptions o;
    o.ca_path = e.f.ca.cert_path();
    o.cert_path = self.cert_path;
    o.key_path = self.key_path;
    auto raw = minifs_test::raw_tls_connect(e.ts->address(), o);
    EXPECT_FALSE(raw.handshake_ok && raw.data_ok) << "no usable session may result";
}

TEST(TlsNegative, ExpiredClientCertRejected) {
    Env e;
    IssuedCert expired = e.f.ca.issue("expired", "alice", {}, {}, "client", -3 * minifs_test::kDay, -2 * minifs_test::kDay);
    EXPECT_FALSE(minifs_test::tls_cli(*e.ts, e.f.client_config(expired))->connected());
    minifs_test::RawTlsOptions o;
    o.ca_path = e.f.ca.cert_path();
    o.cert_path = expired.cert_path;
    o.key_path = expired.key_path;
    auto raw = minifs_test::raw_tls_connect(e.ts->address(), o);
    EXPECT_FALSE(raw.handshake_ok && raw.data_ok);
}

TEST(TlsNegative, ClientCertificateFromAnotherCaRejected) {
    Env e;
    CertAuthority other(e.f.dir.path(), "other", "Other CA");
    IssuedCert alien = other.issue("alien", "alice", {}, {}, "client");
    EXPECT_FALSE(minifs_test::tls_cli(*e.ts, e.f.client_config(alien))->connected());
}

TEST(TlsNegative, NoClientCertificateAtAllRejected) {
    Env e;
    minifs_test::RawTlsOptions o;
    o.ca_path = e.f.ca.cert_path();
    auto raw = minifs_test::raw_tls_connect(e.ts->address(), o);
    EXPECT_FALSE(raw.handshake_ok && raw.data_ok);
}

// --- Not TLS at all ---

TEST(TlsNegative, PlaintextToTlsPortRejected) {
    Env e;
    auto good = e.good();
    ASSERT_TRUE(good->connected());
    auto raw = minifs_test::raw_tcp_exchange(e.ts->address(), plain_hello_frame(), 3000);
    ASSERT_TRUE(raw.connected);
    EXPECT_TRUE(raw.closed_by_server);
    // Whatever came back (at most a TLS alert) is certainly not a protocol HELLO_ACK.
    EXPECT_TRUE(raw.received.empty() || static_cast<uint8_t>(raw.received[0]) == 0x15)
        << "unexpected reply to plaintext: first byte " << int(static_cast<uint8_t>(raw.received[0]));
    EXPECT_TRUE(eventually([&] { return stat_of(*good, "handshake_failures") >= 1; }));
    EXPECT_EQ(stat_of(*good, "requests_mutation"), 0u);
}

TEST(TlsNegative, HttpToTlsPortRejected) {
    Env e;
    auto raw = minifs_test::raw_tcp_exchange(e.ts->address(), bytes("GET / HTTP/1.1\r\nHost: x\r\n\r\n"), 3000);
    ASSERT_TRUE(raw.connected);
    EXPECT_TRUE(raw.closed_by_server);
    EXPECT_EQ(raw.received.find("HTTP/"), std::string::npos) << "the server must not answer HTTP";
}

TEST(TlsNegative, ProtocolFramesSentBeforeAHandshakeNeverReachTheFilesystem) {
    Env e;
    auto good = e.good();
    ASSERT_TRUE(good->connected());
    Bytes attack;
    for (const Request& r : {Request(MkdirRequest{"/pwned"}), Request(TouchRequest{"/pwned2"}), Request(RmRfRequest{"/"})}) {
        auto body = encode_frame_body({PROTOCOL_VERSION, 5, request_opcode(r)}, encode_request(r).value()).value();
        attack.push_back(static_cast<uint8_t>(body.size()));
        attack.insert(attack.end(), {0, 0, 0});
        attack.insert(attack.end(), body.begin(), body.end());
    }
    auto raw = minifs_test::raw_tcp_exchange(e.ts->address(), attack, 2000);
    EXPECT_TRUE(raw.closed_by_server);
    std::this_thread::sleep_for(100ms);
    EXPECT_EQ(stat_of(*good, "requests_mutation"), 0u);
    EXPECT_EQ(good->ls("/").size(), 0u);
}

// --- Old protocol versions ---

TEST(TlsNegative, TLS10Rejected) {
    Env e;
    minifs_test::RawTlsOptions o;
    o.min_version = o.max_version = TLS1_VERSION;
    o.allow_legacy = true;
    o.cert_path = e.f.alice.cert_path;
    o.key_path = e.f.alice.key_path;
    auto r = minifs_test::raw_tls_connect(e.ts->address(), o);
    ASSERT_TRUE(r.connected);
    if (r.error.find("cannot be configured") != std::string::npos) GTEST_SKIP() << "TLS 1.0 unavailable in this OpenSSL build";
    EXPECT_FALSE(r.handshake_ok);
}

TEST(TlsNegative, TLS11Rejected) {
    Env e;
    minifs_test::RawTlsOptions o;
    o.min_version = o.max_version = TLS1_1_VERSION;
    o.allow_legacy = true;
    o.cert_path = e.f.alice.cert_path;
    o.key_path = e.f.alice.key_path;
    auto r = minifs_test::raw_tls_connect(e.ts->address(), o);
    ASSERT_TRUE(r.connected);
    if (r.error.find("cannot be configured") != std::string::npos) GTEST_SKIP() << "TLS 1.1 unavailable in this OpenSSL build";
    EXPECT_FALSE(r.handshake_ok);
}

TEST(TlsNegative, AValidTls12ClientStillWorksAsAControl) {
    Env e;
    minifs_test::RawTlsOptions o;
    o.min_version = o.max_version = TLS1_2_VERSION;
    o.ca_path = e.f.ca.cert_path();
    o.cert_path = e.f.alice.cert_path;
    o.key_path = e.f.alice.key_path;
    auto r = minifs_test::raw_tls_connect(e.ts->address(), o);
    EXPECT_TRUE(r.handshake_ok) << r.error;
    EXPECT_TRUE(r.data_ok);
}

// --- Malformed and hostile handshakes ---

TEST(TlsNegative, MalformedHandshake) {
    Env e;
    auto good = e.good();
    ASSERT_TRUE(good->connected());
    std::mt19937 rng(7);
    std::vector<Bytes> attacks;
    {   Bytes junk(600); for (auto& b : junk) b = static_cast<uint8_t>(rng()); attacks.push_back(junk); }
    attacks.push_back({0x16, 0x03, 0x01, 0x00, 0x05, 1, 2, 3, 4, 5});                // handshake record, nonsense body
    attacks.push_back({0x16, 0x03, 0x03, 0x00, 0x00});                               // empty handshake record
    attacks.push_back({0x16, 0x00, 0x00, 0x00, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});   // version 0.0
    attacks.push_back({0x17, 0x03, 0x03, 0x00, 0x04, 1, 2, 3, 4});                   // application data before any handshake
    attacks.push_back({0x15, 0x03, 0x03, 0x00, 0x02, 0x02, 0x28});                   // an alert out of the blue
    attacks.push_back({0xFF, 0xFF, 0xFF, 0xFF, 0xFF});                               // invalid record type
    attacks.push_back({0x16, 0x03, 0x01, 0x00, 0xC8, 0x01, 0x00, 0x00, 0xC4, 0x03, 0x03});   // a ClientHello cut short mid-record
    attacks.push_back(Bytes(2000, 0x16));
    for (size_t i = 0; i < attacks.size(); ++i) {
        auto raw = minifs_test::raw_tcp_exchange(e.ts->address(), attacks[i], 2500, /*half_close_after_send=*/true);
        ASSERT_TRUE(raw.connected) << i;
        EXPECT_TRUE(raw.closed_by_server) << "attack " << i << " kept the connection open";
    }
    EXPECT_TRUE(eventually([&] { return stat_of(*good, "handshake_failures") >= attacks.size(); }));
    EXPECT_TRUE(good->ok(MkdirRequest{"/server_survived"}));
}

TEST(TlsNegative, OversizedTlsRecord) {
    Env e;
    auto good = e.good();
    ASSERT_TRUE(good->connected());
    // A handshake record claiming (and carrying) 65535 bytes; TLS caps a record at 16 KiB + overhead.
    Bytes huge = {0x16, 0x03, 0x03, 0xFF, 0xFF};
    huge.insert(huge.end(), 65535, 'A');
    auto raw = minifs_test::raw_tcp_exchange(e.ts->address(), huge, 3000);
    ASSERT_TRUE(raw.connected);
    EXPECT_TRUE(raw.closed_by_server);
    // The server did not buffer unboundedly or hang: it is responsive right away.
    EXPECT_TRUE(good->ok(PwdRequest{}));
    // Same for a record header that merely announces the size and then goes quiet.
    auto lying = minifs_test::raw_tcp_exchange(e.ts->address(), {0x16, 0x03, 0x03, 0xFF, 0xFF, 'A'}, 3000);
    EXPECT_TRUE(lying.closed_by_server);
}

TEST(TlsNegative, AHandshakeThatStallsIsAbandoned) {
    Env e(/*handshake_ms=*/400);
    auto good = e.good();
    ASSERT_TRUE(good->connected());
    const auto t0 = std::chrono::steady_clock::now();
    // The first bytes of a plausible ClientHello, then nothing.
    auto raw = minifs_test::raw_tcp_exchange(e.ts->address(), {0x16, 0x03, 0x01, 0x02, 0x00, 0x01, 0x00}, 4000);
    ASSERT_TRUE(raw.connected);
    EXPECT_TRUE(raw.closed_by_server);
    EXPECT_LT(std::chrono::steady_clock::now() - t0, 3000ms);
    EXPECT_TRUE(eventually([&] { return stat_of(*good, "handshake_failures") >= 1; }));
}

TEST(TlsNegative, ManyFailedHandshakesLeakNothingAndCauseNoOutage) {
    Env e;
    auto good = e.good();
    ASSERT_TRUE(good->connected());
    // Warm up allocator/descriptor tables, then measure.
    minifs_test::raw_tcp_exchange(e.ts->address(), plain_hello_frame(), 500, true);
    std::this_thread::sleep_for(100ms);
    const size_t before = open_fds();
    for (int i = 0; i < 150; ++i) {
        minifs_test::raw_tcp_exchange(e.ts->address(), i % 2 ? plain_hello_frame() : bytes("GET / HTTP/1.0\r\n\r\n"), 1000, true);
    }
    EXPECT_TRUE(eventually([&] { return stat_of(*good, "connections_active") == 1; }));
    EXPECT_TRUE(eventually([&] { return open_fds() <= before + 3; })) << "descriptors leaked: " << before << " -> " << open_fds();
    EXPECT_GE(stat_of(*good, "handshake_failures"), 150u);
    EXPECT_TRUE(good->ok(MkdirRequest{"/still_serving"}));
    auto fresh = e.good();
    EXPECT_TRUE(fresh->connected());
}

TEST(TlsNegative, ARejectedClientDoesNotDisturbAuthenticatedOnes) {
    Env e;
    auto alice = e.good();
    ASSERT_TRUE(alice->connected());
    alice->call(MkdirRequest{"/mine"});
    CertAuthority rogue(e.f.dir.path(), "rogue", "Rogue");
    IssuedCert forged = rogue.issue("forged", "alice", {}, {}, "client");
    for (int i = 0; i < 10; ++i) EXPECT_FALSE(minifs_test::tls_cli(*e.ts, e.f.client_config(forged))->connected());
    EXPECT_EQ(alice->ls("/"), std::vector<std::string>{"mine"});
    EXPECT_TRUE(alice->ok(TouchRequest{"/mine/f"}));
}
