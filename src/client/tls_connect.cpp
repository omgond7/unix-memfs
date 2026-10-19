#include "minifs/connect.h"
#include "minifs/net_util.h"
#include "minifs/tls.h"

namespace minifs {

Result<std::unique_ptr<Connection>> connect_tls(const std::string& host, const std::string& port,
                                                const TlsClientConfig& cfg, int timeout_ms, std::string* detail) {
    using R = Result<std::unique_ptr<Connection>>;
    std::string why;
    auto ctx = TlsContext::create_client(cfg, &why);
    if (ctx.is_err()) {
        if (detail) *detail = why;
        return R::err(ctx.error());
    }
    auto fd = connect_tcp_fd(host, port, timeout_ms);
    if (fd.is_err()) {
        if (detail) *detail = "cannot reach " + host + ":" + port;
        return R::err(fd.error());
    }
    std::unique_ptr<Connection> conn = make_tls_client_connection(
        ctx.take_value(), fd.value(), peer_address_of(fd.value()), cfg.server_name.empty() ? host : cfg.server_name,
        cfg.verify_hostname);
    if (!conn) {
        if (detail) *detail = "cannot create TLS session";
        return R::err(ErrorCode::ERR_INTERNAL);
    }
    Timeouts t;
    t.handshake_ms = timeout_ms;
    conn->set_timeouts(t);
    auto hs = conn->handshake();
    if (hs.is_err()) {
        if (detail) *detail = conn->detail();
        return R::err(hs.error());
    }
    return R::ok(std::move(conn));
}

}  // namespace minifs
