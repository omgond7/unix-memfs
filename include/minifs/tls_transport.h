#pragma once
// TLS over TCP (MFS-072): TcpTransport whose accepted sockets speak TLS. The handshake
// happens in the connection's own thread (Connection::handshake()), never in accept().
#include <memory>

#include "minifs/socket_transport.h"
#include "minifs/tls.h"

namespace minifs {

class TlsTransport : public TcpTransport {
public:
    // Loads and validates the certificates; `*detail` explains a failure.
    static Result<std::unique_ptr<TlsTransport>> create(const TlsServerConfig& cfg, std::string* detail = nullptr);

    std::string name() const override { return "tls"; }

protected:
    std::unique_ptr<Connection> make_connection(int fd) override;

private:
    explicit TlsTransport(std::shared_ptr<TlsContext> ctx) : ctx_(std::move(ctx)) {}
    std::shared_ptr<TlsContext> ctx_;
};

}  // namespace minifs
