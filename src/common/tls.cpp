#include "minifs/tls.h"

#include <arpa/inet.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <sys/stat.h>
#include <poll.h>

#include <algorithm>
#include <climits>
#include <mutex>

#include "minifs/log.h"
#include "minifs/stream_connection.h"

namespace minifs {

namespace {
using Err = ErrorCode;

void init_openssl() {
    static std::once_flag once;
    std::call_once(once, [] { OPENSSL_init_ssl(0, nullptr); });
}

// Drains OpenSSL's per-thread error queue into one readable line.
std::string drain_errors() {
    std::string out;
    unsigned long e;
    while ((e = ERR_get_error()) != 0) {
        const char* reason = ERR_reason_error_string(e);
        if (!out.empty()) out += "; ";
        if (reason) {
            out += reason;
        } else {
            char buf[160];
            ERR_error_string_n(e, buf, sizeof(buf));
            out += buf;
        }
    }
    return out;
}

std::string with_errors(const std::string& what) {
    const std::string e = drain_errors();
    return e.empty() ? what : what + ": " + e;
}

#if OPENSSL_VERSION_NUMBER >= 0x30000000L
X509* peer_certificate(SSL* ssl) { return SSL_get1_peer_certificate(ssl); }
#else
X509* peer_certificate(SSL* ssl) { return SSL_get_peer_certificate(ssl); }
#endif

std::string sanitize(const std::string& s) {
    std::string out;
    for (unsigned char c : s) {
        if (out.size() >= 128) break;
        out += (c < 0x20 || c == 0x7F) ? '?' : static_cast<char>(c);
    }
    return out;
}

// Certificate subject common name, falling back to the first subjectAltName entry.
std::string identity_of(X509* cert) {
    X509_NAME* subject = X509_get_subject_name(cert);
    const int idx = subject ? X509_NAME_get_index_by_NID(subject, NID_commonName, -1) : -1;
    if (idx >= 0) {
        ASN1_STRING* data = X509_NAME_ENTRY_get_data(X509_NAME_get_entry(subject, idx));
        unsigned char* utf8 = nullptr;
        const int len = data ? ASN1_STRING_to_UTF8(&utf8, data) : -1;
        if (len > 0 && utf8) {
            std::string cn(reinterpret_cast<char*>(utf8), static_cast<size_t>(len));
            OPENSSL_free(utf8);
            return sanitize(cn);
        }
        if (utf8) OPENSSL_free(utf8);
    }
    std::string result;
    GENERAL_NAMES* names = static_cast<GENERAL_NAMES*>(X509_get_ext_d2i(cert, NID_subject_alt_name, nullptr, nullptr));
    if (names) {
        for (int i = 0; i < sk_GENERAL_NAME_num(names) && result.empty(); ++i) {
            const GENERAL_NAME* n = sk_GENERAL_NAME_value(names, i);
            if (n->type == GEN_DNS || n->type == GEN_URI || n->type == GEN_EMAIL) {
                const ASN1_IA5STRING* ia5 = n->d.ia5;
                result.assign(reinterpret_cast<const char*>(ASN1_STRING_get0_data(ia5)),
                              static_cast<size_t>(ASN1_STRING_length(ia5)));
            }
        }
        GENERAL_NAMES_free(names);
    }
    return sanitize(result);
}

bool is_ip_literal(const std::string& s) {
    unsigned char buf[16];
    return s.find(':') != std::string::npos ? ::inet_pton(AF_INET6, s.c_str(), buf) == 1
                                            : ::inet_pton(AF_INET, s.c_str(), buf) == 1;
}

void warn_if_key_is_readable_by_others(const std::string& key_path) {
    struct stat st;
    if (::stat(key_path.c_str(), &st) == 0 && (st.st_mode & (S_IRGRP | S_IROTH)) != 0) {
        log_warn("private key file is readable by other users; restrict it with chmod 600",
                 {{"path", key_path}});
    }
}

// Options and limits common to servers and clients.
void apply_baseline(SSL_CTX* ctx) {
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    long opts = SSL_OP_NO_COMPRESSION | SSL_OP_NO_TICKET;
#ifdef SSL_OP_NO_RENEGOTIATION
    opts |= SSL_OP_NO_RENEGOTIATION;
#endif
#ifdef SSL_OP_IGNORE_UNEXPECTED_EOF
    opts |= SSL_OP_IGNORE_UNEXPECTED_EOF;   // our own framing detects truncation
#endif
    SSL_CTX_set_options(ctx, static_cast<uint64_t>(opts));
    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);   // no resumption
    SSL_CTX_set_mode(ctx, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    // TLS 1.2: forward-secret AEAD suites only. (TLS 1.3 suites are all AEAD already.)
    SSL_CTX_set_cipher_list(ctx, "ECDHE+AESGCM:ECDHE+CHACHA20");
}
}  // namespace

TlsContext::~TlsContext() { SSL_CTX_free(ctx_); }

Result<std::shared_ptr<TlsContext>> TlsContext::create_server(const TlsServerConfig& cfg, std::string* detail) {
    using R = Result<std::shared_ptr<TlsContext>>;
    init_openssl();
    auto fail = [&](const std::string& why) {
        if (detail) *detail = why;
        return R::err(Err::ERR_IO_ERROR);
    };
    if (cfg.cert_path.empty() || cfg.key_path.empty()) return fail("a server certificate and key are required");
    if (cfg.require_client_cert && cfg.client_ca_path.empty()) {
        return fail("client certificates are required but no client CA was given "
                    "(set client_ca_path, or explicitly allow anonymous clients)");
    }

    ERR_clear_error();
    SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) return fail(with_errors("cannot create TLS context"));
    auto bail = [&](const std::string& why) {
        const std::string msg = with_errors(why);
        SSL_CTX_free(ctx);
        return fail(msg);
    };
    apply_baseline(ctx);
    SSL_CTX_set_options(ctx, SSL_OP_CIPHER_SERVER_PREFERENCE);

    if (SSL_CTX_use_certificate_chain_file(ctx, cfg.cert_path.c_str()) != 1) {
        return bail("cannot load server certificate " + cfg.cert_path);
    }
    if (SSL_CTX_use_PrivateKey_file(ctx, cfg.key_path.c_str(), SSL_FILETYPE_PEM) != 1) {
        return bail("cannot load server private key " + cfg.key_path);
    }
    if (SSL_CTX_check_private_key(ctx) != 1) return bail("server certificate and private key do not match");
    warn_if_key_is_readable_by_others(cfg.key_path);

    if (!cfg.client_ca_path.empty()) {
        if (SSL_CTX_load_verify_locations(ctx, cfg.client_ca_path.c_str(), nullptr) != 1) {
            return bail("cannot load client CA " + cfg.client_ca_path);
        }
        STACK_OF(X509_NAME)* names = SSL_load_client_CA_file(cfg.client_ca_path.c_str());
        if (names) SSL_CTX_set_client_CA_list(ctx, names);
        int mode = SSL_VERIFY_PEER;
        if (cfg.require_client_cert) mode |= SSL_VERIFY_FAIL_IF_NO_PEER_CERT;
        SSL_CTX_set_verify(ctx, mode, nullptr);
        SSL_CTX_set_verify_depth(ctx, 4);
    }
    return R::ok(std::shared_ptr<TlsContext>(new TlsContext(ctx)));
}

Result<std::shared_ptr<TlsContext>> TlsContext::create_client(const TlsClientConfig& cfg, std::string* detail) {
    using R = Result<std::shared_ptr<TlsContext>>;
    init_openssl();
    auto fail = [&](const std::string& why) {
        if (detail) *detail = why;
        return R::err(Err::ERR_IO_ERROR);
    };
    if (cfg.ca_path.empty()) return fail("a CA certificate is required to verify the server");
    if (cfg.cert_path.empty() != cfg.key_path.empty()) return fail("client certificate and key must be given together");

    ERR_clear_error();
    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) return fail(with_errors("cannot create TLS context"));
    auto bail = [&](const std::string& why) {
        const std::string msg = with_errors(why);
        SSL_CTX_free(ctx);
        return fail(msg);
    };
    apply_baseline(ctx);

    // Trust exactly the CA we were given: no SSL_CTX_set_default_verify_paths().
    if (SSL_CTX_load_verify_locations(ctx, cfg.ca_path.c_str(), nullptr) != 1) {
        return bail("cannot load CA certificate " + cfg.ca_path);
    }
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
    SSL_CTX_set_verify_depth(ctx, 4);

    if (!cfg.cert_path.empty()) {
        if (SSL_CTX_use_certificate_chain_file(ctx, cfg.cert_path.c_str()) != 1) {
            return bail("cannot load client certificate " + cfg.cert_path);
        }
        if (SSL_CTX_use_PrivateKey_file(ctx, cfg.key_path.c_str(), SSL_FILETYPE_PEM) != 1) {
            return bail("cannot load client private key " + cfg.key_path);
        }
        if (SSL_CTX_check_private_key(ctx) != 1) return bail("client certificate and private key do not match");
    }
    return R::ok(std::shared_ptr<TlsContext>(new TlsContext(ctx)));
}

// ---------------------------------------------------------------------------

namespace {
class TlsConnection final : public StreamConnection {
public:
    TlsConnection(std::shared_ptr<TlsContext> ctx, int fd, SSL* ssl, bool server, std::string peer)
        : StreamConnection(fd, true, std::move(peer)), ctx_(std::move(ctx)), ssl_(ssl), server_(server) {}
    ~TlsConnection() override { close(); }

    Result<void> handshake() override;
    std::string identity() const override { return identity_; }

protected:
    IoResult read_some(uint8_t* buf, size_t len, int64_t deadline_ms, size_t* n) override;
    IoResult write_bytes(const uint8_t* buf, size_t len, int64_t deadline_ms) override;
    void on_close() override {
        if (ssl_) {
            if (handshaken_) SSL_shutdown(ssl_);   // best effort close_notify; the socket is non-blocking
            SSL_free(ssl_);
            ssl_ = nullptr;
        }
    }

private:
    // Waits as an SSL_ERROR_WANT_* demands.
    IoResult wait_for(int ssl_error, int64_t deadline_ms) {
        return wait_fd(ssl_error == SSL_ERROR_WANT_WRITE ? POLLOUT : POLLIN, deadline_ms);
    }
    std::string handshake_failure_reason() {
        std::string why = drain_errors();
        const long v = SSL_get_verify_result(ssl_);
        if (v != X509_V_OK) {
            if (!why.empty()) why += "; ";
            why += std::string("certificate verification: ") + X509_verify_cert_error_string(v);
        }
        return why.empty() ? "TLS handshake failed" : why;
    }

    std::shared_ptr<TlsContext> ctx_;   // keeps the SSL_CTX alive as long as the SSL object
    SSL* ssl_;
    bool server_;
    bool handshaken_ = false;
    std::string identity_;
};

Result<void> TlsConnection::handshake() {
    if (handshaken_) return Result<void>::ok();
    const int64_t deadline = timeouts_.handshake_ms > 0 ? monotonic_ms() + timeouts_.handshake_ms : -1;
    while (true) {
        ERR_clear_error();
        const int rc = server_ ? SSL_accept(ssl_) : SSL_connect(ssl_);
        if (rc == 1) break;
        const int err = SSL_get_error(ssl_, rc);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
            const IoResult w = wait_for(err, deadline);
            if (w == IoResult::Ok) continue;
            detail_ = w == IoResult::Timeout ? "TLS handshake timed out" : "connection lost during TLS handshake";
            return Result<void>::err(w == IoResult::Timeout ? Err::ERR_TIMEOUT : Err::ERR_IO_ERROR);
        }
        detail_ = err == SSL_ERROR_SYSCALL && ERR_peek_error() == 0 ? "connection closed during TLS handshake"
                                                                      : handshake_failure_reason();
        return Result<void>::err(Err::ERR_IO_ERROR);
    }
    handshaken_ = true;
    if (X509* cert = peer_certificate(ssl_)) {
        identity_ = identity_of(cert);
        X509_free(cert);
    }
    return Result<void>::ok();
}

IoResult TlsConnection::read_some(uint8_t* buf, size_t len, int64_t deadline_ms, size_t* n) {
    while (true) {
        if (!ssl_) return IoResult::Error;
        ERR_clear_error();
        const int r = SSL_read(ssl_, buf, static_cast<int>(std::min<size_t>(len, INT_MAX)));
        if (r > 0) { *n = static_cast<size_t>(r); return IoResult::Ok; }
        const int err = SSL_get_error(ssl_, r);
        switch (err) {
            case SSL_ERROR_ZERO_RETURN: return IoResult::Eof;
            case SSL_ERROR_WANT_READ:
            case SSL_ERROR_WANT_WRITE: {
                const IoResult w = wait_for(err, deadline_ms);
                if (w != IoResult::Ok) return w;
                continue;
            }
            case SSL_ERROR_SYSCALL:
                if (ERR_peek_error() == 0 && r == 0) return IoResult::Eof;   // peer closed without close_notify
                detail_ = with_errors("TLS read failed");
                return IoResult::Error;
            default:
                detail_ = with_errors("TLS read failed");
                return IoResult::Error;
        }
    }
}

IoResult TlsConnection::write_bytes(const uint8_t* buf, size_t len, int64_t deadline_ms) {
    size_t done = 0;
    while (done < len) {
        if (!ssl_) return IoResult::Error;
        ERR_clear_error();
        const int r = SSL_write(ssl_, buf + done, static_cast<int>(std::min<size_t>(len - done, INT_MAX)));
        if (r > 0) { done += static_cast<size_t>(r); continue; }
        const int err = SSL_get_error(ssl_, r);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
            const IoResult w = wait_for(err, deadline_ms);
            if (w != IoResult::Ok) return w;
            continue;
        }
        detail_ = with_errors("TLS write failed");
        return IoResult::Error;
    }
    return IoResult::Ok;
}
}  // namespace

std::unique_ptr<Connection> make_tls_server_connection(std::shared_ptr<TlsContext> ctx, int fd, const std::string& peer) {
    SSL* ssl = SSL_new(ctx->native());
    if (!ssl) return nullptr;
    SSL_set_fd(ssl, fd);
    return std::make_unique<TlsConnection>(std::move(ctx), fd, ssl, true, peer);
}

std::unique_ptr<Connection> make_tls_client_connection(std::shared_ptr<TlsContext> ctx, int fd, const std::string& peer,
                                                       const std::string& server_name, bool verify_hostname) {
    SSL* ssl = SSL_new(ctx->native());
    if (!ssl) return nullptr;
    SSL_set_fd(ssl, fd);
    if (!server_name.empty()) {
        if (is_ip_literal(server_name)) {
            if (verify_hostname) X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), server_name.c_str());
        } else {
            SSL_set_tlsext_host_name(ssl, server_name.c_str());   // SNI
            if (verify_hostname) SSL_set1_host(ssl, server_name.c_str());
        }
    }
    return std::make_unique<TlsConnection>(std::move(ctx), fd, ssl, false, peer);
}

}  // namespace minifs
