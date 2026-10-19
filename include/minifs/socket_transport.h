#pragma once
// Listening-socket transports: Unix domain sockets (MFS-070) and TCP (MFS-071).
#include <memory>
#include <string>

#include "minifs/net_util.h"
#include "minifs/stream_connection.h"
#include "minifs/transport.h"

namespace minifs {

// Common listener machinery: a wake pipe so shutdown() (or a signal handler) can interrupt
// a blocked accept(), and the accept loop itself. Subclasses bind the socket and say what
// kind of Connection an accepted descriptor becomes.
class SocketTransport : public Transport {
public:
    ~SocketTransport() override;

    Result<std::unique_ptr<Connection>> accept() override;
    void shutdown() override;
    void close() override;
    int wake_fd() const override { return wake_write_; }

protected:
    SocketTransport();
    // Takes ownership of a bound, listening socket.
    void set_listener(int fd);
    // `fd` is accepted, close-on-exec and non-blocking. Returns nullptr to reject it
    // (the descriptor is then closed by the caller).
    virtual std::unique_ptr<Connection> make_connection(int fd) = 0;
    virtual void on_close() {}

    int listen_fd_ = -1;
    int wake_read_ = -1;
    int wake_write_ = -1;
};

// Unix domain stream socket at a filesystem path. A stale socket file from an unclean
// exit is removed before binding.
class UdsTransport : public SocketTransport {
public:
    Result<void> listen(const std::string& path) override;
    std::string name() const override { return "unix"; }
    std::string local_address() const override { return path_; }

protected:
    std::unique_ptr<Connection> make_connection(int fd) override;
    void on_close() override;

private:
    std::string path_;
};

// TCP on "host:port" ("127.0.0.1:9090", "[::1]:9090", "0.0.0.0:9090", port 0 = any free
// port). SO_REUSEADDR, TCP_NODELAY and keep-alive are enabled.
class TcpTransport : public SocketTransport {
public:
    Result<void> listen(const std::string& address) override;
    std::string name() const override { return "tcp"; }
    std::string local_address() const override { return bound_; }

protected:
    std::unique_ptr<Connection> make_connection(int fd) override;

    std::string bound_;
};

}  // namespace minifs
