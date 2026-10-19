#include "minifs/socket_transport.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "minifs/io_helpers.h"
#include "minifs/log.h"

namespace minifs {

namespace {
using Err = ErrorCode;

void set_cloexec(int fd) {
    const int flags = ::fcntl(fd, F_GETFD);
    if (flags >= 0) ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

}  // namespace

// ---------------------------------------------------------------------------
// SocketTransport

SocketTransport::SocketTransport() {
    int fds[2];
    if (::pipe(fds) == 0) {
        set_cloexec(fds[0]);
        set_cloexec(fds[1]);
        ::fcntl(fds[1], F_SETFL, ::fcntl(fds[1], F_GETFL) | O_NONBLOCK);   // a signal handler must never block
        wake_read_ = fds[0];
        wake_write_ = fds[1];
    }
}

SocketTransport::~SocketTransport() {
    close();
    if (wake_read_ >= 0) ::close(wake_read_);
    if (wake_write_ >= 0) ::close(wake_write_);
}

void SocketTransport::set_listener(int fd) {
    set_cloexec(fd);
    listen_fd_ = fd;
}

void SocketTransport::shutdown() {
    if (wake_write_ >= 0) {
        const char c = 1;
        ssize_t ignored = ::write(wake_write_, &c, 1);
        (void)ignored;
    }
}

void SocketTransport::close() {
    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        on_close();
    }
}

Result<std::unique_ptr<Connection>> SocketTransport::accept() {
    using R = Result<std::unique_ptr<Connection>>;
    if (listen_fd_ < 0 || wake_read_ < 0) return R::err(Err::ERR_INTERNAL);
    while (true) {
        pollfd fds[2] = {{listen_fd_, POLLIN, 0}, {wake_read_, POLLIN, 0}};
        const int rc = ::poll(fds, 2, -1);
        if (rc < 0) {
            if (errno == EINTR) continue;
            return R::err(Err::ERR_IO_ERROR);
        }
        if (fds[1].revents & POLLIN) return R::ok(nullptr);   // shutdown requested
        if (!(fds[0].revents & POLLIN)) continue;

        const int client = ::accept(listen_fd_, nullptr, nullptr);
        if (client < 0) {
            if (errno == EINTR || errno == ECONNABORTED || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return R::err(Err::ERR_IO_ERROR);   // e.g. EMFILE: the caller backs off and retries
        }
        set_cloexec(client);
        ::fcntl(client, F_SETFL, ::fcntl(client, F_GETFL) | O_NONBLOCK);
        std::unique_ptr<Connection> conn = make_connection(client);
        if (!conn) {
            ::close(client);
            continue;
        }
        return R::ok(std::move(conn));
    }
}

// ---------------------------------------------------------------------------
// UdsTransport

Result<void> UdsTransport::listen(const std::string& path) {
    ignore_sigpipe();
    if (listen_fd_ >= 0) return Result<void>::err(Err::ERR_INTERNAL);
    if (wake_read_ < 0) return Result<void>::err(Err::ERR_IO_ERROR);

    sockaddr_un addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (path.empty() || path.size() >= sizeof(addr.sun_path)) return Result<void>::err(Err::ERR_PATH_TOO_LONG);
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);

    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return Result<void>::err(Err::ERR_IO_ERROR);
    set_cloexec(fd);
    ::unlink(path.c_str());   // remove a stale socket from an unclean exit
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(fd, SOMAXCONN) != 0) {
        ::close(fd);
        return Result<void>::err(Err::ERR_IO_ERROR);
    }
    path_ = path;
    set_listener(fd);
    return Result<void>::ok();
}

std::unique_ptr<Connection> UdsTransport::make_connection(int fd) {
    return std::make_unique<FdConnection>(fd, true, "unix");
}

void UdsTransport::on_close() {
    if (!path_.empty()) ::unlink(path_.c_str());
}

// ---------------------------------------------------------------------------
// TcpTransport

Result<void> TcpTransport::listen(const std::string& address) {
    ignore_sigpipe();
    if (listen_fd_ >= 0) return Result<void>::err(Err::ERR_INTERNAL);
    if (wake_read_ < 0) return Result<void>::err(Err::ERR_IO_ERROR);

    std::string host, port;
    if (!split_host_port(address, &host, &port)) return Result<void>::err(Err::ERR_INVALID_PATH);
    if (host.empty()) host = "127.0.0.1";   // never "all interfaces" by accident

    addrinfo hints;
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE | AI_NUMERICSERV;
    addrinfo* res = nullptr;
    if (::getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res) {
        return Result<void>::err(Err::ERR_INVALID_PATH);
    }

    int fd = -1;
    for (addrinfo* ai = res; ai; ai = ai->ai_next) {
        fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        const int on = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
        if (ai->ai_family == AF_INET6) {
            const int off = 0;
            ::setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off));   // "::" serves IPv4 too
        }
        if (::bind(fd, ai->ai_addr, ai->ai_addrlen) == 0 && ::listen(fd, SOMAXCONN) == 0) break;
        ::close(fd);
        fd = -1;
    }
    ::freeaddrinfo(res);
    if (fd < 0) return Result<void>::err(Err::ERR_IO_ERROR);

    sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    bound_ = ::getsockname(fd, reinterpret_cast<sockaddr*>(&ss), &len) == 0
                 ? format_address(&ss, len) : address;
    set_listener(fd);
    return Result<void>::ok();
}

std::unique_ptr<Connection> TcpTransport::make_connection(int fd) {
    tune_tcp_socket(fd);
    return std::make_unique<FdConnection>(fd, true, peer_address_of(fd));
}

}  // namespace minifs
