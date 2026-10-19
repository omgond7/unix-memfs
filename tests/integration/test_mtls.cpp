// Mutual TLS (MFS-073): the server only talks to clients holding a certificate from its CA.
#include <gtest/gtest.h>

#include <thread>

#include "test_tls_util.h"

using namespace minifs;
using E = ErrorCode;
using minifs_test::Cli;
using minifs_test::CertAuthority;
using minifs_test::IssuedCert;
using minifs_test::LogCapture;
using minifs_test::TestServer;
using minifs_test::TlsFixture;
using Bytes = std::vector<uint8_t>;

namespace {
std::unique_ptr<TestServer> mtls_server(const TlsFixture& f) {
    auto t = minifs_test::make_tls_transport(f.server_config());
    return t ? std::make_unique<TestServer>(std::move(t), "127.0.0.1:0") : nullptr;
}

uint64_t stat_of(Cli& c, const std::string& name) {
    auto r = c.call(StatsRequest{});
    if (auto* s = std::get_if<StatsResponse>(&r)) {
        for (const auto& e : s->entries) if (e.name == name) return std::stoull(e.value);
    }
    return UINT64_MAX;
}

template <typename Pred>
bool eventually(Pred p, int ms = 3000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        if (p()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return p();
}
}  // namespace

TEST(Mtls, MtlsValidClientAccepted) {
    TlsFixture f;
    auto ts = mtls_server(f);
    ASSERT_TRUE(ts && ts->listening());
    std::string detail;
    auto c = minifs_test::tls_cli(*ts, f.client_config(), &detail);
    ASSERT_TRUE(c->connected()) << detail;
    EXPECT_TRUE(c->ok(MkdirRequest{"/authenticated"}));
    EXPECT_EQ(c->ls("/"), std::vector<std::string>{"authenticated"});
}

TEST(Mtls, MtlsNoCertRejected) {
    TlsFixture f;
    auto ts = mtls_server(f);
    ASSERT_TRUE(ts && ts->listening());
    TlsClientConfig no_cert = f.client_config();
    no_cert.cert_path.clear();
    no_cert.key_path.clear();
    std::string detail;
    auto c = minifs_test::tls_cli(*ts, no_cert, &detail);
    EXPECT_FALSE(c->connected()) << "a client without a certificate must not get a working session";

    auto good = minifs_test::tls_cli(*ts, f.client_config());
    ASSERT_TRUE(good->connected());
    EXPECT_TRUE(eventually([&] { return stat_of(*good, "handshake_failures") >= 1; }));
    EXPECT_EQ(stat_of(*good, "requests_mutation"), 0u) << "the rejected client never reached the protocol";
}

TEST(Mtls, MtlsInvalidClientCertRejected) {
    TlsFixture f;
    auto ts = mtls_server(f);
    ASSERT_TRUE(ts && ts->listening());
    CertAuthority rogue(f.dir.path(), "rogue", "MiniFS Test CA");        // same name as the real CA, different key
    IssuedCert forged = rogue.issue("forged", "alice", {}, {}, "client");  // even claims to be alice
    std::string detail;
    auto c = minifs_test::tls_cli(*ts, f.client_config(forged), &detail);
    EXPECT_FALSE(c->connected());

    // A certificate from the right CA but for the wrong purpose (server-only) is not accepted either.
    IssuedCert wrong_purpose = f.ca.issue("srvonly", "alice", {"localhost"}, {}, "server");
    EXPECT_FALSE(minifs_test::tls_cli(*ts, f.client_config(wrong_purpose))->connected());

    auto good = minifs_test::tls_cli(*ts, f.client_config());
    ASSERT_TRUE(good->connected());
    EXPECT_TRUE(eventually([&] { return stat_of(*good, "handshake_failures") >= 2; }));
}

TEST(Mtls, MtlsExpiredCertRejected) {
    TlsFixture f;
    auto ts = mtls_server(f);
    ASSERT_TRUE(ts && ts->listening());
    IssuedCert expired = f.ca.issue("expired", "alice", {}, {}, "client", -2 * minifs_test::kDay, -minifs_test::kHour);
    EXPECT_FALSE(minifs_test::tls_cli(*ts, f.client_config(expired))->connected());
    IssuedCert future = f.ca.issue("future", "alice", {}, {}, "client", minifs_test::kDay, 2 * minifs_test::kDay);
    EXPECT_FALSE(minifs_test::tls_cli(*ts, f.client_config(future))->connected());
    EXPECT_TRUE(minifs_test::tls_cli(*ts, f.client_config())->connected());
}

TEST(Mtls, MtlsClientIdentityLogged) {
    TlsFixture f;
    LogCapture cap(LogLevel::Info);
    auto ts = mtls_server(f);
    ASSERT_TRUE(ts && ts->listening());
    auto c = minifs_test::tls_cli(*ts, f.client_config());
    ASSERT_TRUE(c->connected());
    c->call(PwdRequest{});
    std::string log = cap.text();
    EXPECT_NE(log.find("INFO  client authenticated identity=alice "), std::string::npos) << log;
    EXPECT_NE(log.find("peer=127.0.0.1:"), std::string::npos) << log;

    // Each client is logged under its own certificate name; names needing quotes are quoted.
    IssuedCert bob = f.ca.issue("bob", "Bob the Builder", {}, {}, "client");
    auto c2 = minifs_test::tls_cli(*ts, f.client_config(bob));
    ASSERT_TRUE(c2->connected());
    log = cap.text();
    EXPECT_NE(log.find("identity=\"Bob the Builder\""), std::string::npos) << log;
}

TEST(Mtls, HostileCertificateNamesCannotForgeLogLines) {
    TlsFixture f;
    LogCapture cap(LogLevel::Info);
    auto ts = mtls_server(f);
    ASSERT_TRUE(ts && ts->listening());
    IssuedCert evil = f.ca.issue("evil", "mallory\n2099-01-01T00:00:00.000Z ERROR fake entry", {}, {}, "client");
    auto c = minifs_test::tls_cli(*ts, f.client_config(evil));
    ASSERT_TRUE(c->connected());
    c->call(PwdRequest{});
    const std::string log = cap.text();
    // The identity is neutralised, so the event is still exactly one line.
    std::istringstream in(log);
    std::string line;
    int auth_lines = 0;
    while (std::getline(in, line)) {
        EXPECT_NE(line.rfind("2099-", 0), 0u) << "a forged line appeared on its own: " << line;
        if (line.find("ERROR fake entry") != std::string::npos) {
            // The hostile text may only appear inside the quoted identity of the one INFO event.
            EXPECT_NE(line.find("INFO  client authenticated identity=\"mallory?"), std::string::npos) << line;
        }
        if (line.find("client authenticated") != std::string::npos) ++auth_lines;
    }
    EXPECT_EQ(auth_lines, 1);
    EXPECT_EQ(log.find("\n2099-"), std::string::npos);
}

TEST(Mtls, EachConnectionIsAnIndependentAuthenticatedSession) {
    TlsFixture f;
    auto ts = mtls_server(f);
    ASSERT_TRUE(ts && ts->listening());
    IssuedCert bob = f.ca.issue("bob", "bob", {}, {}, "client");
    auto a = minifs_test::tls_cli(*ts, f.client_config());
    auto b = minifs_test::tls_cli(*ts, f.client_config(bob));
    ASSERT_TRUE(a->connected() && b->connected());
    a->call(MkdirRequest{"/x"});
    a->call(CdRequest{"/x"});
    EXPECT_EQ(a->pwd(), "/x");
    EXPECT_EQ(b->pwd(), "/");
    EXPECT_EQ(b->ls("/"), std::vector<std::string>{"x"});     // same filesystem, separate working directories
}

TEST(Mtls, AnonymousClientsAreAnExplicitOptIn) {
    TlsFixture f;
    TlsServerConfig cfg = f.server_config();
    cfg.require_client_cert = false;               // still has a client CA: certificates are verified if offered
    auto ts = std::make_unique<TestServer>(minifs_test::make_tls_transport(cfg), "127.0.0.1:0");
    ASSERT_TRUE(ts->listening());

    TlsClientConfig anon = f.client_config();
    anon.cert_path.clear();
    anon.key_path.clear();
    LogCapture cap(LogLevel::Info);
    auto a = minifs_test::tls_cli(*ts, anon);
    ASSERT_TRUE(a->connected());
    EXPECT_TRUE(a->ok(MkdirRequest{"/anon"}));
    EXPECT_EQ(cap.text().find("client authenticated"), std::string::npos) << "an anonymous client has no identity";

    auto named = minifs_test::tls_cli(*ts, f.client_config());
    ASSERT_TRUE(named->connected());
    EXPECT_NE(cap.text().find("identity=alice"), std::string::npos);

    // An offered but INVALID certificate is still rejected: opting in to anonymity is not
    // opting out of verification.
    CertAuthority rogue(f.dir.path(), "rogue", "Rogue");
    IssuedCert forged = rogue.issue("forged", "alice", {}, {}, "client");
    EXPECT_FALSE(minifs_test::tls_cli(*ts, f.client_config(forged))->connected());
}

TEST(Mtls, TheServerRefusesAnInsecureConfigurationByDefault) {
    TlsFixture f;
    TlsServerConfig cfg = f.server_config();
    cfg.client_ca_path.clear();                    // "require client certs" with nothing to check them against
    std::string detail;
    EXPECT_FALSE(minifs_test::make_tls_transport(cfg, &detail));
    EXPECT_NE(detail.find("client CA"), std::string::npos) << detail;
}

TEST(Mtls, TheClientCertificateOnlyWorksWithItsOwnKey) {
    TlsFixture f;
    TlsClientConfig stolen_cert = f.client_config();
    stolen_cert.key_path = f.server.key_path;      // the public certificate without its private key
    std::string detail;
    EXPECT_TRUE(TlsContext::create_client(stolen_cert, &detail).is_err());
    EXPECT_NE(detail.find("match"), std::string::npos);
}
