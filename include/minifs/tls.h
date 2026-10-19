#pragma once
// TLS for the remote transports (MFS-072/073), on OpenSSL.
//
// Policy, enforced here rather than left to callers:
//   * TLS 1.2 is the minimum; 1.3 is used when both sides support it. No compression,
//     no renegotiation, no session resumption.
//   * TLS 1.2 is limited to ECDHE key exchange with AEAD ciphers (forward secrecy).
//   * The client trusts ONLY the CA it is given (never the system trust store) and, by
//     default, checks that the certificate matches the name it connected to.
//   * With require_client_cert (the default) the server demands a client certificate
//     signed by its client CA: mutual TLS. The certificate's name becomes the
//     connection's identity.
#include <memory>
#include <string>

#include "minifs/transport.h"

struct ssl_ctx_st;   // OpenSSL's SSL_CTX, kept opaque so this header needs no OpenSSL include

namespace minifs {

struct TlsServerConfig {
    std::string cert_path;        // server certificate (PEM, chain allowed)
    std::string key_path;         // its private key (PEM)
    std::string client_ca_path;   // CA that must have signed client certificates (PEM)
    // false = any client may connect (encryption and server authentication only). Must be
    // chosen explicitly; leaving client_ca_path empty with this true is a configuration error.
    bool require_client_cert = true;
};

struct TlsClientConfig {
    std::string ca_path;          // CA that signed the server certificate (PEM) - required
    std::string cert_path;        // client certificate for mutual TLS (PEM, optional)
    std::string key_path;         // its private key
    std::string server_name;      // name to verify and send as SNI; empty = the host connected to
    bool verify_hostname = true;  // turning this off keeps chain verification but accepts any name
};

// A configured SSL_CTX, shared by all connections of a server (or one client).
class TlsContext {
public:
    // On failure `*detail` (if given) says why (missing file, key mismatch, ...).
    static Result<std::shared_ptr<TlsContext>> create_server(const TlsServerConfig& cfg, std::string* detail = nullptr);
    static Result<std::shared_ptr<TlsContext>> create_client(const TlsClientConfig& cfg, std::string* detail = nullptr);
    ~TlsContext();
    TlsContext(const TlsContext&) = delete;
    TlsContext& operator=(const TlsContext&) = delete;

    ssl_ctx_st* native() const { return ctx_; }

private:
    explicit TlsContext(ssl_ctx_st* ctx) : ctx_(ctx) {}
    ssl_ctx_st* ctx_;
};

// Wrap a connected, non-blocking socket (ownership of `fd` passes to the connection). The
// TLS handshake runs in Connection::handshake(), so slow peers stall only their own thread.
std::unique_ptr<Connection> make_tls_server_connection(std::shared_ptr<TlsContext> ctx, int fd, const std::string& peer);
std::unique_ptr<Connection> make_tls_client_connection(std::shared_ptr<TlsContext> ctx, int fd, const std::string& peer,
                                                       const std::string& server_name, bool verify_hostname);

// Connects to host:port over TCP and completes the TLS handshake. On failure `*detail`
// explains (certificate problems, protocol errors, timeouts).
Result<std::unique_ptr<Connection>> connect_tls(const std::string& host, const std::string& port,
                                                const TlsClientConfig& cfg, int timeout_ms = 10000,
                                                std::string* detail = nullptr);

}  // namespace minifs
