// TLS transport (MFS-072): encryption, server authentication, protocol floor.
#include <gtest/gtest.h>

#include <atomic>
#include <thread>

#include "test_tls_util.h"

using namespace minifs;
using E = ErrorCode;
using minifs_test::Cli;
using minifs_test::CertAuthority;
using minifs_test::IssuedCert;
using minifs_test::TempDir;
using minifs_test::TestServer;
using minifs_test::TlsFixture;
using Bytes = std::vector<uint8_t>;

namespace {
// A TLS server that does not ask for client certificates (server authentication only).
std::unique_ptr<TestServer> anonymous_tls_server(const TlsFixture& f, const IssuedCert& server_cert,
                                                 const ServerOptions& o = ServerOptions()) {
    TlsServerConfig cfg;
    cfg.cert_path = server_cert.cert_path;
    cfg.key_path = server_cert.key_path;
    cfg.require_client_cert = false;
    auto t = minifs_test::make_tls_transport(cfg);
    if (!t) return nullptr;
    (void)f;
    return std::make_unique<TestServer>(std::move(t), "127.0.0.1:0", o);
}

TlsClientConfig server_auth_only(const TlsFixture& f) {
    TlsClientConfig c;
    c.ca_path = f.ca.cert_path();
    c.server_name = "localhost";
    return c;
}
}  // namespace

TEST(TlsTransport, TlsServerAcceptsClient) {
    TlsFixture f;
    auto ts = anonymous_tls_server(f, f.server);
    ASSERT_TRUE(ts && ts->listening());
    std::string detail;
    auto c = minifs_test::tls_cli(*ts, server_auth_only(f), &detail);
    ASSERT_TRUE(c->connected()) << detail;
    EXPECT_EQ(c->c.negotiated_version(), PROTOCOL_VERSION);
    EXPECT_EQ(c->pwd(), "/");
}

TEST(TlsTransport, TlsEncryptedCommunication) {
    TlsFixture f;
    auto ts = anonymous_tls_server(f, f.server);
    ASSERT_TRUE(ts && ts->listening());
    const std::string secret = "TOP-SECRET-MARKER-7f3a9c21";

    {   // Through a proxy that records the wire: with TLS the secret never appears.
        minifs_test::RecordingProxy proxy(ts->address());
        Cli c;
        std::string h, p;
        minifs::split_host_port(proxy.address(), &h, &p);
        TlsClientConfig cfg = server_auth_only(f);
        ASSERT_TRUE(c.c.connect_tls(h, p, cfg).is_ok());
        ASSERT_TRUE(c.c.handshake().is_ok());
        ASSERT_TRUE(c.ok(MkdirRequest{"/" + secret}));
        ASSERT_TRUE(c.ok(TouchRequest{"/" + secret + "/file"}));
        ASSERT_TRUE(c.ok(WriteRequest{"/" + secret + "/file", Bytes(secret.begin(), secret.end())}));
        auto back = c.call(ReadRequest{"/" + secret + "/file"});
        ASSERT_EQ(std::get<ReadResponse>(back).data, Bytes(secret.begin(), secret.end()));
        c.c.close();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const std::string up = proxy.to_server(), down = proxy.to_client();
        EXPECT_GT(up.size(), 200u);
        EXPECT_GT(down.size(), 200u);
        EXPECT_EQ(up.find(secret), std::string::npos) << "the request leaked in clear text";
        EXPECT_EQ(down.find(secret), std::string::npos) << "the response leaked in clear text";
        EXPECT_EQ(up.find("file"), std::string::npos);
    }
    {   // Control: the same exchange over plain TCP DOES show the secret, so the check above
        // really can see it.
        auto plain = std::make_unique<TestServer>(std::make_unique<TcpTransport>(), "127.0.0.1:0");
        minifs_test::RecordingProxy proxy(plain->address());
        Cli c;
        std::string h, p;
        minifs::split_host_port(proxy.address(), &h, &p);
        ASSERT_TRUE(c.c.connect_tcp(h, p).is_ok());
        ASSERT_TRUE(c.c.handshake().is_ok());
        ASSERT_TRUE(c.ok(MkdirRequest{"/" + secret}));
        c.c.close();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        EXPECT_NE(proxy.to_server().find(secret), std::string::npos);
    }
}

TEST(TlsTransport, NegotiatesTls13WhenAvailableAndNeverBelow12) {
    TlsFixture f;
    auto ts = anonymous_tls_server(f, f.server);
    ASSERT_TRUE(ts && ts->listening());
    minifs_test::RawTlsOptions o;
    o.ca_path = f.ca.cert_path();
    auto best = minifs_test::raw_tls_connect(ts->address(), o);
    ASSERT_TRUE(best.handshake_ok) << best.error;
    EXPECT_EQ(best.version, "TLSv1.3");
    EXPECT_TRUE(best.data_ok);

    o.max_version = TLS1_2_VERSION;
    auto twelve = minifs_test::raw_tls_connect(ts->address(), o);
    ASSERT_TRUE(twelve.handshake_ok) << twelve.error;
    EXPECT_EQ(twelve.version, "TLSv1.2");
    EXPECT_TRUE(twelve.data_ok);
}

TEST(TlsTransport, TlsInvalidCert) {
    TlsFixture f;
    CertAuthority rogue(f.dir.path(), "rogue", "Rogue CA");
    struct Case { const char* what; IssuedCert cert; const char* expect; };
    const std::vector<Case> cases = {
        {"server cert signed by an unknown CA", rogue.issue("bad1", "evil", {"localhost"}, {"127.0.0.1"}, "server"), "verif"},
        {"expired server cert", f.ca.issue("bad2", "old", {"localhost"}, {"127.0.0.1"}, "server", -2 * minifs_test::kDay, -minifs_test::kHour), "expired"},
        {"not-yet-valid server cert", f.ca.issue("bad3", "future", {"localhost"}, {"127.0.0.1"}, "server", minifs_test::kDay, 2 * minifs_test::kDay), "not yet valid"},
        {"self-signed server cert", CertAuthority::self_signed(f.dir.path(), "bad4", "self", {"localhost"}, {"127.0.0.1"}), "self"},
        {"cert not meant for servers", f.ca.issue("bad5", "clientonly", {"localhost"}, {"127.0.0.1"}, "client"), "purpose"},
    };
    for (const auto& tc : cases) {
        auto ts = anonymous_tls_server(f, tc.cert);
        ASSERT_TRUE(ts && ts->listening()) << tc.what;
        std::string detail;
        auto c = minifs_test::tls_cli(*ts, server_auth_only(f), &detail);
        EXPECT_FALSE(c->connected()) << tc.what << ": the client must refuse this server";
        EXPECT_NE(detail.find(tc.expect), std::string::npos) << tc.what << ": reason was \"" << detail << "\"";
    }
}

TEST(TlsTransport, ServerNameMustMatchTheCertificate) {
    TlsFixture f;
    auto ts = anonymous_tls_server(f, f.server);
    ASSERT_TRUE(ts && ts->listening());
    TlsClientConfig cfg = server_auth_only(f);

    cfg.server_name = "other.example.org";
    std::string detail;
    auto wrong = minifs_test::tls_cli(*ts, cfg, &detail);
    EXPECT_FALSE(wrong->connected());
    EXPECT_NE(detail.find("host"), std::string::npos) << detail;     // "hostname mismatch"

    cfg.server_name = "localhost";
    EXPECT_TRUE(minifs_test::tls_cli(*ts, cfg)->connected());

    cfg.server_name = "";    // default: the address connected to, a literal 127.0.0.1, matched against the IP SAN
    EXPECT_TRUE(minifs_test::tls_cli(*ts, cfg)->connected());

    cfg.server_name = "127.0.0.2";    // an IP the certificate does not list
    EXPECT_FALSE(minifs_test::tls_cli(*ts, cfg)->connected());

    cfg.server_name = "other.example.org";
    cfg.verify_hostname = false;      // explicit opt-out still verifies the chain
    EXPECT_TRUE(minifs_test::tls_cli(*ts, cfg)->connected());
}

TEST(TlsTransport, TheClientTrustsOnlyTheCaItIsGiven) {
    TlsFixture f;
    CertAuthority other(f.dir.path(), "other", "Other CA");
    auto ts = anonymous_tls_server(f, f.server);
    ASSERT_TRUE(ts && ts->listening());
    TlsClientConfig cfg = server_auth_only(f);
    cfg.ca_path = other.cert_path();          // a perfectly valid CA - just not the one that signed this server
    EXPECT_FALSE(minifs_test::tls_cli(*ts, cfg)->connected());
}

TEST(TlsTransport, TlsMinVersion) {
    TlsFixture f;
    auto ts = anonymous_tls_server(f, f.server);
    ASSERT_TRUE(ts && ts->listening());
    for (auto [name, version] : {std::pair<const char*, int>{"TLS 1.0", TLS1_VERSION}, {"TLS 1.1", TLS1_1_VERSION}}) {
        minifs_test::RawTlsOptions o;
        o.min_version = version;
        o.max_version = version;
        o.allow_legacy = true;      // let the client even try the old protocol
        auto r = minifs_test::raw_tls_connect(ts->address(), o);
        if (!r.connected) FAIL() << "could not reach the server";
        if (r.error.find("cannot be configured") != std::string::npos) {
            GTEST_SKIP() << name << " is not available in this OpenSSL build, so the server's refusal cannot be shown";
        }
        EXPECT_FALSE(r.handshake_ok) << name << " must be refused";
    }
    // Control: the same legacy-enabled client succeeds at 1.2, so the refusals above were about the version.
    minifs_test::RawTlsOptions ok;
    ok.allow_legacy = true;
    ok.min_version = TLS1_2_VERSION;
    ok.max_version = TLS1_2_VERSION;
    EXPECT_TRUE(minifs_test::raw_tls_connect(ts->address(), ok).handshake_ok);
}

TEST(TlsTransport, OnlyForwardSecretAeadSuitesAtTls12) {
    TlsFixture f;
    auto ts = anonymous_tls_server(f, f.server);
    ASSERT_TRUE(ts && ts->listening());
    minifs_test::RawTlsOptions o;
    o.min_version = TLS1_2_VERSION;
    o.max_version = TLS1_2_VERSION;
    o.allow_legacy = true;
    o.ciphers = "AES128-SHA";                       // RSA key exchange, CBC: no forward secrecy
    EXPECT_FALSE(minifs_test::raw_tls_connect(ts->address(), o).handshake_ok);
    o.ciphers = "ECDHE-ECDSA-AES256-GCM-SHA384";    // what the server should accept
    EXPECT_TRUE(minifs_test::raw_tls_connect(ts->address(), o).handshake_ok);
}

TEST(TlsTransport, TlsMultipleClients) {
    TlsFixture f;
    auto ts = anonymous_tls_server(f, f.server);
    ASSERT_TRUE(ts && ts->listening());
    constexpr int N = 8;
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < N; ++i) {
        threads.emplace_back([&, i] {
            auto c = minifs_test::tls_cli(*ts, server_auth_only(f));
            if (!c->connected()) { failures++; return; }
            for (int k = 0; k < 20; ++k) {
                if (!c->ok(TouchRequest{"/t" + std::to_string(i) + "_" + std::to_string(k)})) failures++;
            }
        });
    }
    for (auto& t : threads) t.join();
    EXPECT_EQ(failures.load(), 0);
    auto check = minifs_test::tls_cli(*ts, server_auth_only(f));
    EXPECT_EQ(check->ls("/").size(), static_cast<size_t>(N * 20));
}

TEST(TlsTransport, LargeTransfersAndAllCommandsWorkOverTls) {
    TlsFixture f;
    auto ts = anonymous_tls_server(f, f.server);
    auto c = minifs_test::tls_cli(*ts, server_auth_only(f));
    ASSERT_TRUE(c->connected());
    Bytes big(4 * 1024 * 1024);
    for (size_t i = 0; i < big.size(); ++i) big[i] = static_cast<uint8_t>(i * 13);
    c->call(TouchRequest{"/big"});
    EXPECT_TRUE(c->ok(WriteRequest{"/big", big}));
    EXPECT_EQ(std::get<ReadResponse>(c->call(ReadRequest{"/big"})).data, big);
}

// --- Configuration is validated up front ---

TEST(TlsConfig, ServerConfigurationErrorsAreExplained) {
    TlsFixture f;
    std::string detail;
    TlsServerConfig base = f.server_config();

    TlsServerConfig c = base;
    c.cert_path = "/nonexistent/cert.pem";
    EXPECT_TRUE(TlsContext::create_server(c, &detail).is_err());
    EXPECT_NE(detail.find("/nonexistent/cert.pem"), std::string::npos) << detail;

    c = base;
    c.key_path = "/nonexistent/key.pem";
    EXPECT_TRUE(TlsContext::create_server(c, &detail).is_err());

    c = base;                       // a key that belongs to another certificate
    c.key_path = f.alice.key_path;
    EXPECT_TRUE(TlsContext::create_server(c, &detail).is_err());
    EXPECT_NE(detail.find("match"), std::string::npos) << detail;

    c = base;                       // mutual TLS demanded but nobody to verify clients against
    c.client_ca_path.clear();
    EXPECT_TRUE(TlsContext::create_server(c, &detail).is_err());
    EXPECT_NE(detail.find("client CA"), std::string::npos) << detail;

    c = base;
    c.cert_path.clear();
    EXPECT_TRUE(TlsContext::create_server(c, &detail).is_err());

    c = base;                       // a file that is not a certificate
    minifs_test::spit(f.dir.file("garbage.pem"), minifs_test::bytes_of("this is not PEM"));
    c.cert_path = f.dir.file("garbage.pem");
    EXPECT_TRUE(TlsContext::create_server(c, &detail).is_err());

    EXPECT_TRUE(TlsContext::create_server(base, &detail).is_ok()) << detail;
}

TEST(TlsConfig, ClientConfigurationErrorsAreExplained) {
    TlsFixture f;
    std::string detail;
    TlsClientConfig c = f.client_config();
    EXPECT_TRUE(TlsContext::create_client(c, &detail).is_ok()) << detail;

    TlsClientConfig no_ca = c;
    no_ca.ca_path.clear();
    EXPECT_TRUE(TlsContext::create_client(no_ca, &detail).is_err());
    EXPECT_NE(detail.find("CA"), std::string::npos);

    TlsClientConfig missing_ca = c;
    missing_ca.ca_path = "/nonexistent/ca.pem";
    EXPECT_TRUE(TlsContext::create_client(missing_ca, &detail).is_err());

    TlsClientConfig half = c;       // certificate without key
    half.key_path.clear();
    EXPECT_TRUE(TlsContext::create_client(half, &detail).is_err());

    TlsClientConfig mismatched = c; // key of a different certificate
    mismatched.key_path = f.server.key_path;
    EXPECT_TRUE(TlsContext::create_client(mismatched, &detail).is_err());
    EXPECT_NE(detail.find("match"), std::string::npos) << detail;
}

TEST(TlsConfig, ConnectingToANonTlsPortFailsCleanly) {
    TlsFixture f;
    TestServer plain(std::make_unique<TcpTransport>(), "127.0.0.1:0");
    std::string detail;
    auto c = minifs_test::tls_cli(plain, f.client_config(), &detail);
    EXPECT_FALSE(c->connected());
    EXPECT_FALSE(detail.empty());
}
