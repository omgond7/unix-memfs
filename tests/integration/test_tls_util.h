#pragma once
// Helpers for transport/TLS tests: servers on TCP/TLS, a raw OpenSSL client for protocol-level
// attacks, and a recording proxy.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <fcntl.h>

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
#include "test_support.h"
#include "test_util.h"

namespace minifs_test {

// Everything a TLS test normally needs: a CA, a server certificate valid for localhost and
// 127.0.0.1, and a valid client certificate "alice".
struct TlsFixture {
    TempDir dir;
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

// ---------------------------------------------------------------------------
// A bare OpenSSL client with full control over protocol versions and certificates.
struct RawTlsResult {
    bool connected = false;       // TCP connect worked
    bool handshake_ok = false;
    bool data_ok = false;         // after the handshake, the server still talks to us
    std::string error;            // OpenSSL's error text
    std::string version;          // negotiated protocol, if any
};

struct RawTlsOptions {
    int min_version = TLS1_2_VERSION;
    int max_version = 0;                    // 0 = library maximum
    std::string ca_path;                    // to verify the server; empty = do not verify
    std::string cert_path, key_path;        // client certificate, if any
    bool allow_legacy = false;              // security level 0 + all ciphers (so TLS 1.0/1.1 can even be attempted)
    std::string ciphers;                    // TLS 1.2 cipher list to offer, if non-empty
};

inline RawTlsResult raw_tls_connect(const std::string& host_port, const RawTlsOptions& o) {
    RawTlsResult res;
    std::string host, port;
    minifs::split_host_port(host_port, &host, &port);
    auto fd = minifs::connect_tcp_fd(host, port, 5000);
    if (fd.is_err()) return res;
    res.connected = true;

    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    if (o.allow_legacy) {
        SSL_CTX_set_security_level(ctx, 0);
        SSL_CTX_set_cipher_list(ctx, "ALL:@SECLEVEL=0");
    }
    if (!SSL_CTX_set_min_proto_version(ctx, o.min_version) ||
        (o.max_version != 0 && !SSL_CTX_set_max_proto_version(ctx, o.max_version))) {
        res.error = "this OpenSSL cannot be configured for that protocol version";
        SSL_CTX_free(ctx);
        ::close(fd.value());
        return res;
    }
    if (!o.ciphers.empty()) SSL_CTX_set_cipher_list(ctx, o.ciphers.c_str());
    if (!o.ca_path.empty()) {
        SSL_CTX_load_verify_locations(ctx, o.ca_path.c_str(), nullptr);
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
    } else {
        SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
    }
    if (!o.cert_path.empty()) {
        SSL_CTX_use_certificate_chain_file(ctx, o.cert_path.c_str());
        SSL_CTX_use_PrivateKey_file(ctx, o.key_path.c_str(), SSL_FILETYPE_PEM);
    }
    SSL* ssl = SSL_new(ctx);
    // Blocking socket with a receive timeout so a refusing server cannot hang the test.
    const int flags = ::fcntl(fd.value(), F_GETFL);
    ::fcntl(fd.value(), F_SETFL, flags & ~O_NONBLOCK);
    timeval tv{5, 0};
    ::setsockopt(fd.value(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    SSL_set_fd(ssl, fd.value());
    if (SSL_connect(ssl) == 1) {
        res.handshake_ok = true;
        res.version = SSL_get_version(ssl);
        // Is the session actually usable? Send a protocol HELLO and expect an answer (with TLS 1.3
        // a refused client certificate only becomes visible here).
        const uint8_t hello[] = {10, 0, 0, 0, 1, 0, 1, 0, 0, 0, 0, 0, 1, 0};
        SSL_write(ssl, hello, sizeof(hello));
        uint8_t buf[64];
        res.data_ok = SSL_read(ssl, buf, sizeof(buf)) > 0;
    } else {
        unsigned long e = ERR_peek_last_error();
        char text[200] = {};
        ERR_error_string_n(e, text, sizeof(text));
        res.error = text;
    }
    SSL_free(ssl);
    SSL_CTX_free(ctx);
    ::close(fd.value());
    ERR_clear_error();
    return res;
}

// ---------------------------------------------------------------------------
// Raw TCP: send bytes, then report whether the server closed on us and what it said.
struct RawTcpResult {
    bool connected = false;
    bool closed_by_server = false;   // EOF or reset within the wait
    std::string received;            // whatever came back before that
};

inline RawTcpResult raw_tcp_exchange(const std::string& host_port, const std::vector<uint8_t>& send_bytes,
                                     int wait_ms = 3000, bool half_close_after_send = false) {
    RawTcpResult res;
    std::string host, port;
    minifs::split_host_port(host_port, &host, &port);
    auto fd = minifs::connect_tcp_fd(host, port, 5000);
    if (fd.is_err()) return res;
    res.connected = true;
    const int flags = ::fcntl(fd.value(), F_GETFL);
    ::fcntl(fd.value(), F_SETFL, flags & ~O_NONBLOCK);
    if (!send_bytes.empty()) {
        size_t done = 0;
        while (done < send_bytes.size()) {
            ssize_t n = ::send(fd.value(), send_bytes.data() + done, send_bytes.size() - done, 0);
            if (n <= 0) break;
            done += static_cast<size_t>(n);
        }
    }
    if (half_close_after_send) ::shutdown(fd.value(), SHUT_WR);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        pollfd p{fd.value(), POLLIN, 0};
        const int left = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              deadline - std::chrono::steady_clock::now()).count());
        if (::poll(&p, 1, left > 0 ? left : 0) <= 0) break;
        uint8_t buf[4096];
        const ssize_t n = ::recv(fd.value(), buf, sizeof(buf), 0);
        if (n > 0) { res.received.append(reinterpret_cast<char*>(buf), static_cast<size_t>(n)); continue; }
        res.closed_by_server = true;   // 0 = FIN, <0 = reset
        break;
    }
    ::close(fd.value());
    return res;
}

// ---------------------------------------------------------------------------
// A TCP proxy that records every byte in both directions (one connection at a time, many
// over its life). Lets a test look at exactly what travels over the wire.
class RecordingProxy {
public:
    explicit RecordingProxy(const std::string& target_host_port) : target_(target_host_port) {
        minifs::TcpTransport listener;
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        ::bind(listen_fd_, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        ::listen(listen_fd_, 8);
        socklen_t len = sizeof(a);
        ::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&a), &len);
        port_ = ntohs(a.sin_port);
        thread_ = std::thread([this] { run(); });
    }
    ~RecordingProxy() {
        stop_ = true;
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        if (thread_.joinable()) thread_.join();
        for (auto& t : workers_) if (t.joinable()) t.join();
    }
    std::string address() const { return "127.0.0.1:" + std::to_string(port_); }
    std::string to_server() { std::lock_guard<std::mutex> l(m_); return to_server_; }
    std::string to_client() { std::lock_guard<std::mutex> l(m_); return to_client_; }

private:
    void run() {
        while (!stop_) {
            pollfd p{listen_fd_, POLLIN, 0};
            if (::poll(&p, 1, 100) <= 0) continue;
            int c = ::accept(listen_fd_, nullptr, nullptr);
            if (c < 0) continue;
            std::string h, pt;
            minifs::split_host_port(target_, &h, &pt);
            auto s = minifs::connect_tcp_fd(h, pt, 5000);
            if (s.is_err()) { ::close(c); continue; }
            workers_.emplace_back([this, c, s = s.value()] { pump(c, s); });
        }
    }
    void pump(int client, int server) {
        pollfd fds[2] = {{client, POLLIN, 0}, {server, POLLIN, 0}};
        uint8_t buf[8192];
        bool open = true;
        while (open && !stop_) {
            if (::poll(fds, 2, 100) <= 0) continue;
            for (int i = 0; i < 2 && open; ++i) {
                if (!(fds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
                ssize_t n = ::recv(fds[i].fd, buf, sizeof(buf), 0);
                if (n <= 0) { open = false; break; }
                {
                    std::lock_guard<std::mutex> l(m_);
                    (i == 0 ? to_server_ : to_client_).append(reinterpret_cast<char*>(buf), static_cast<size_t>(n));
                }
                const int dst = i == 0 ? server : client;
                ssize_t sent = 0;
                while (sent < n) {
                    ssize_t w = ::send(dst, buf + sent, static_cast<size_t>(n - sent), 0);
                    if (w <= 0) { open = false; break; }
                    sent += w;
                }
            }
        }
        ::close(client);
        ::close(server);
    }

    std::string target_;
    int listen_fd_ = -1;
    uint16_t port_ = 0;
    std::atomic<bool> stop_{false};
    std::thread thread_;
    std::vector<std::thread> workers_;
    std::mutex m_;
    std::string to_server_, to_client_;
};

}  // namespace minifs_test
