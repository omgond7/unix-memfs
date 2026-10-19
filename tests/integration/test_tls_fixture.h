#pragma once
// TLS test fixture (a throw-away PKI plus TCP/TLS client helpers). Free of gtest so the benchmarks
// can use it too.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <fcntl.h>
#include <ftw.h>
#include <cstdlib>
#include <string>

#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>

#include "minifs/connect.h"
#include "minifs/socket_transport.h"
#include "minifs/tls_transport.h"
#include "test_pki.h"
#include "test_util.h"

namespace minifs_test {

// A scratch directory removed (with its contents) on destruction. Independent of the gtest helpers.
class FixtureDir {
public:
    FixtureDir() {
        char tmpl[] = "/tmp/minifs_pkiXXXXXX";
        if (char* d = ::mkdtemp(tmpl)) path_ = d;
    }
    ~FixtureDir() {
        if (path_.empty()) return;
        ::nftw(path_.c_str(), [](const char* p, const struct stat*, int, struct FTW*) { return ::remove(p); }, 16,
               FTW_DEPTH | FTW_PHYS);
    }
    FixtureDir(const FixtureDir&) = delete;
    FixtureDir& operator=(const FixtureDir&) = delete;
    const std::string& path() const { return path_; }
    std::string file(const std::string& name) const { return path_ + "/" + name; }

private:
    std::string path_;
};

// Everything a TLS test normally needs: a CA, a server certificate valid for localhost and
// 127.0.0.1, and a valid client certificate "alice".
struct TlsFixture {
    FixtureDir dir;
    CertAuthority ca{dir.path(), "ca", "MiniFS Test CA"};
    IssuedCert server = ca.issue("server", "minifs-server", {"localhost"}, {"127.0.0.1"}, "server");
    IssuedCert alice = ca.issue("alice", "alice", {}, {}, "client");

    minifs::TlsServerConfig server_config() const {
        minifs::TlsServerConfig c;
        c.cert_path = server.cert_path;
        c.key_path = server.key_path;
        c.client_ca_path = ca.cert_path();
        c.require_client_cert = true;
        return c;
    }
    minifs::TlsClientConfig client_config(const IssuedCert& who) const {
        minifs::TlsClientConfig c;
        c.ca_path = ca.cert_path();
        c.cert_path = who.cert_path;
        c.key_path = who.key_path;
        c.server_name = "localhost";
        return c;
    }
    minifs::TlsClientConfig client_config() const { return client_config(alice); }
};

inline std::unique_ptr<minifs::Transport> make_tls_transport(const minifs::TlsServerConfig& cfg, std::string* detail = nullptr) {
    auto t = minifs::TlsTransport::create(cfg, detail);
    if (t.is_err()) return nullptr;
    return t.take_value();
}

inline void split_address(const std::string& addr, std::string* host, std::string* port) {
    minifs::split_host_port(addr, host, port);
}

// A client over plain TCP / TLS to a TestServer started with a tcp/tls transport.
inline std::unique_ptr<Cli> tcp_cli(TestServer& ts) {
    auto cli = std::make_unique<Cli>();
    std::string h, p;
    split_address(ts.address(), &h, &p);
    if (cli->c.connect_tcp(h, p).is_ok() && cli->c.handshake().is_err()) cli->c.close();
    return cli;
}

inline std::unique_ptr<Cli> tls_cli(TestServer& ts, const minifs::TlsClientConfig& cfg, std::string* detail = nullptr) {
    auto cli = std::make_unique<Cli>();
    std::string h, p;
    split_address(ts.address(), &h, &p);
    auto r = cli->c.connect_tls(h, p, cfg);
    if (r.is_ok() && cli->c.handshake().is_err()) cli->c.close();   // TLS 1.3 reports a rejected client cert here
    if (detail) *detail = cli->c.detail();
    return cli;
}

}  // namespace minifs_test
