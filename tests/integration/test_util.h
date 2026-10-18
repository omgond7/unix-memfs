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

namespace minifs_test {

// Starts a Server on a fresh socket path (short, to fit sockaddr_un) and runs
// its accept loop on a background thread; tears everything down on destruction.
class TestServer {
public:
    explicit TestServer(const minifs::ResourceLimits& limits = minifs::ResourceLimits())
        : server_(limits) {
        char tmpl[] = "/tmp/mfsXXXXXX";
        const char* dir = ::mkdtemp(tmpl);
        dir_ = dir ? dir : "";
        path_ = dir_ + "/s.sock";
        auto r = server_.listen(path_);
        listening_ = r.is_ok();
        if (listening_) thread_ = std::thread([this] { server_.accept_loop(); });
    }
    ~TestServer() { stop(); }

    void stop() {
        if (stopped_) return;
        stopped_ = true;
        server_.shutdown();
        if (thread_.joinable()) thread_.join();
        ::unlink(path_.c_str());
        if (!dir_.empty()) ::rmdir(dir_.c_str());
    }

    bool listening() const { return listening_; }
    const std::string& path() const { return path_; }
    minifs::Server& server() { return server_; }

private:
    minifs::Server server_;
    std::string dir_, path_;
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

}  // namespace minifs_test
