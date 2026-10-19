#pragma once
// Helpers for integration tests: an in-process Server on a private Unix socket.
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "minifs/server.h"
#include "minifs/shell.h"
#include "minifs/transport.h"

namespace minifs_test {

// Starts a Server on a fresh socket path (short, to fit sockaddr_un) and runs
// its accept loop on a background thread; tears everything down on destruction.
class TestServer {
public:
    explicit TestServer(const minifs::ResourceLimits& limits = minifs::ResourceLimits())
        : server_(limits) {
        start();
    }
    // A server on any transport (tcp, tls, ...). `address` is the transport's own syntax,
    // e.g. "127.0.0.1:0" for TCP on a free port; address() returns the bound one.
    TestServer(std::unique_ptr<minifs::Transport> transport, const std::string& address,
               const minifs::ServerOptions& options = minifs::ServerOptions(),
               const minifs::ResourceLimits& limits = minifs::ResourceLimits())
        : server_(limits) {
        server_.set_options(options);
        auto r = server_.listen_on(std::move(transport), address);
        listening_ = r.is_ok();
        if (listening_) thread_ = std::thread([this] { server_.accept_loop(); });
        transport_address_ = "set";
    }
    // A persistent server. `io` (optional, e.g. a FaultIoEnv) must outlive it.
    // If recovery fails the server is not started: check persistence_error().
    explicit TestServer(const minifs::StorageConfig& storage, minifs::IoEnv* io = nullptr,
                        const minifs::ResourceLimits& limits = minifs::ResourceLimits())
        : server_(limits) {
        auto p = server_.enable_persistence(storage, io, minifs::SyncMode::None);
        persistence_error_ = p.is_ok() ? minifs::ErrorCode::OK : p.error();
        if (p.is_ok()) start();
    }
    ~TestServer() { stop(); }

    // Orderly shutdown (final checkpoint included). Idempotent.
    void stop() {
        if (stopped_) return;
        stopped_ = true;
        server_.shutdown();
        if (thread_.joinable()) thread_.join();
        ::unlink(path_.c_str());
        if (!dir_.empty()) ::rmdir(dir_.c_str());
    }

    bool listening() const { return listening_; }
    // UDS: the socket path; tcp/tls: the bound host:port.
    std::string address() const { return transport_address_.empty() ? path_ : server_.address(); }
    minifs::ErrorCode persistence_error() const { return persistence_error_; }
    const std::string& path() const { return path_; }
    minifs::Server& server() { return server_; }

private:
    void start() {
        char tmpl[] = "/tmp/mfsXXXXXX";
        const char* dir = ::mkdtemp(tmpl);
        dir_ = dir ? dir : "";
        path_ = dir_ + "/s.sock";
        auto r = server_.listen(path_);
        listening_ = r.is_ok();
        if (listening_) thread_ = std::thread([this] { server_.accept_loop(); });
    }

    minifs::ErrorCode persistence_error_ = minifs::ErrorCode::OK;
    minifs::Server server_;
    std::string dir_, path_;
    std::string transport_address_;
    std::thread thread_;
    bool listening_ = false;
    bool stopped_ = false;
};

// Raw connected socket for protocol-level tests.
inline int connect_raw(const std::string& path) {
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

// A connected, handshaken client with terse helpers.
struct Cli {
    minifs::Client c;
    Cli() = default;
    explicit Cli(const std::string& path) {
        if (c.connect(path).is_err() || c.handshake().is_err()) c.close();
    }
    explicit Cli(TestServer& ts) : Cli(ts.path()) {}
    bool connected() const { return c.connected(); }

    minifs::Response call(const minifs::Request& r) {
        auto res = c.call(r);
        if (res.is_err()) {
            return minifs::ErrorResponse{res.error(), "transport: " + std::string(minifs::error_to_string(res.error()))};
        }
        return res.take_value();
    }
    // True if the request succeeded (any non-error response).
    bool ok(const minifs::Request& r) { return !std::holds_alternative<minifs::ErrorResponse>(call(r)); }
    // ErrorCode::OK on success, otherwise the error code.
    minifs::ErrorCode err(const minifs::Request& r) {
        auto resp = call(r);
        if (auto* e = std::get_if<minifs::ErrorResponse>(&resp)) return e->code;
        return minifs::ErrorCode::OK;
    }
    std::string pwd() {
        auto r = call(minifs::PwdRequest{});
        if (auto* p = std::get_if<minifs::PwdResponse>(&r)) return p->path;
        return "<error>";
    }
    std::vector<std::string> ls(const std::string& path = "") {
        auto r = call(minifs::LsRequest{path});
        if (auto* l = std::get_if<minifs::LsResponse>(&r)) return l->entries;
        return {"<error>"};
    }
};

}  // namespace minifs_test
