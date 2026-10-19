#include "minifs/connect.h"

#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "minifs/io_helpers.h"
#include "minifs/socket_transport.h"
#include "minifs/stream_connection.h"

namespace minifs {

namespace {
using Err = ErrorCode;

// Waits for a non-blocking connect() to finish.
bool finish_connect(int fd, int timeout_ms) {
    pollfd p{fd, POLLOUT, 0};
    while (true) {
        const int rc = ::poll(&p, 1, timeout_ms > 0 ? timeout_ms : -1);
        if (rc > 0) break;
        if (rc == 0) return false;   // timed out
        if (errno != EINTR) return false;
    }
    int err = 0;
    socklen_t len = sizeof(err);
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0) return false;
    return err == 0;
}
}  // namespace

Result<std::unique_ptr<Connection>> connect_unix(const std::string& path) {
    using R = Result<std::unique_ptr<Connection>>;
    ignore_sigpipe();
    sockaddr_un addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (path.empty() || path.size() >= sizeof(addr.sun_path)) return R::err(Err::ERR_PATH_TOO_LONG);
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);

    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return R::err(Err::ERR_IO_ERROR);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return R::err(Err::ERR_IO_ERROR);
    }
    return R::ok(std::make_unique<FdConnection>(fd, true, "unix"));
}

Result<int> connect_tcp_fd(const std::string& host, const std::string& port, int timeout_ms) {
    ignore_sigpipe();
    addrinfo hints;
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICSERV;
    addrinfo* res = nullptr;
    if (host.empty() || ::getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res) {
        return Result<int>::err(Err::ERR_IO_ERROR);
    }
    int fd = -1;
    for (addrinfo* ai = res; ai; ai = ai->ai_next) {
        fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
        const int rc = ::connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc == 0 || (errno == EINPROGRESS && finish_connect(fd, timeout_ms))) {
            tune_tcp_socket(fd);
            break;
        }
        ::close(fd);
        fd = -1;
    }
    ::freeaddrinfo(res);
    if (fd < 0) return Result<int>::err(Err::ERR_IO_ERROR);
    return Result<int>::ok(fd);
}

Result<std::unique_ptr<Connection>> connect_tcp(const std::string& host, const std::string& port, int timeout_ms) {
    using R = Result<std::unique_ptr<Connection>>;
    auto fd = connect_tcp_fd(host, port, timeout_ms);
    if (fd.is_err()) return R::err(fd.error());
    return R::ok(std::make_unique<FdConnection>(fd.value(), true, peer_address_of(fd.value())));
}

}  // namespace minifs
