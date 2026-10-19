#include "minifs/tls_transport.h"

namespace minifs {

Result<std::unique_ptr<TlsTransport>> TlsTransport::create(const TlsServerConfig& cfg, std::string* detail) {
    using R = Result<std::unique_ptr<TlsTransport>>;
    auto ctx = TlsContext::create_server(cfg, detail);
    if (ctx.is_err()) return R::err(ctx.error());
    return R::ok(std::unique_ptr<TlsTransport>(new TlsTransport(ctx.take_value())));
}

std::unique_ptr<Connection> TlsTransport::make_connection(int fd) {
    tune_tcp_socket(fd);
    return make_tls_server_connection(ctx_, fd, peer_address_of(fd));
}

}  // namespace minifs
