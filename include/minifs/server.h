#pragma once
#include <atomic>
#include <list>
#include <mutex>
#include <set>
#include <string>
#include <thread>

#include "minifs/error_codes.h"
#include "minifs/filesystem.h"
#include "minifs/protocol.h"

namespace minifs {

// Per-connection state. Minimal for now (just the working directory); the
// session layer (MFS-040/041) will grow from this.
struct ClientState {
    InodeNumber cwd = INODE_ROOT;
};

// Unix-domain-socket server owning one Filesystem shared by all connections.
class Server {
public:
    explicit Server(const ResourceLimits& limits = ResourceLimits());
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    // Binds and listens, removing a stale socket file first.
    Result<void> listen(const std::string& socket_path);
    // Accepts clients (one thread each) until shutdown() is called, then
    // disconnects all clients, joins their threads and removes the socket file.
    void accept_loop();
    // Thread-safe and idempotent; also safe to call before accept_loop().
    void shutdown();

    // Serves one connection until it closes. Does not close `fd`.
    void handle_client(int fd);
    // Executes one decoded request against the filesystem (serialised by a mutex).
    Response dispatch(const Request& req, ClientState& state);

    // Routes SIGINT/SIGTERM to shutdown() of the most recently listen()ing server.
    static void install_signal_handlers();

    const std::string& socket_path() const { return socket_path_; }

private:
    struct Conn {
        std::thread thread;
        std::atomic<bool> done{false};
    };
    void reap_finished();
    void finish();

    Filesystem fs_;
    std::mutex fs_mutex_;  // one big lock for now; shared_mutex arrives with MFS-043

    std::string socket_path_;
    int listen_fd_ = -1;
    int wake_read_ = -1;
    int wake_write_ = -1;
    bool listening_ = false;

    std::mutex conn_mutex_;
    std::list<Conn> conns_;
    std::set<int> active_fds_;
};

}  // namespace minifs
