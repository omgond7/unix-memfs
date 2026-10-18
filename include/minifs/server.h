#pragma once
#include <atomic>
#include <list>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string>
#include <thread>

#include "minifs/error_codes.h"
#include "minifs/filesystem.h"
#include "minifs/protocol.h"
#include "minifs/session.h"
#include "minifs/stats.h"
#include "minifs/storage.h"

namespace minifs {

// Unix-domain-socket server owning one Filesystem shared by all connections.
class Server {
public:
    explicit Server(const ResourceLimits& limits = ResourceLimits());
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    // Makes the filesystem durable: recovers whatever `config.dir` holds (snapshot +
    // WAL), then logs every mutation before applying it. Must be called before
    // listen(). `io` defaults to a PosixIoEnv with `sync` durability and must
    // outlive the server. If it fails the server must not be started: the stored
    // state is unreadable or inconsistent, and serving an empty filesystem over
    // it would silently discard data.
    Result<void> enable_persistence(const StorageConfig& config, IoEnv* io = nullptr,
                                    SyncMode sync = SyncMode::Full);
    bool persistent() const { return storage_ != nullptr; }
    const RecoveryReport& recovery_report() const { return recovery_report_; }
    // Why enable_persistence() failed.
    const std::string& persistence_detail() const { return persistence_detail_; }
    StorageEngine* storage() { return storage_.get(); }
    // The complete current state in snapshot encoding, taken under the read lock
    // (for tests and diagnostics).
    Result<std::vector<uint8_t>> export_state();

    // Binds and listens, removing a stale socket file first.
    Result<void> listen(const std::string& socket_path);
    // Accepts clients (one thread each) until shutdown() is called, then
    // disconnects all clients, joins their threads and removes the socket file.
    void accept_loop();
    // Thread-safe and idempotent; also safe to call before accept_loop().
    void shutdown();

    // Serves one connection until it closes: creates a Session for it and
    // destroys the Session when the connection ends, however it ends. Does not
    // close `fd`.
    void handle_client(int fd);
    // Executes one decoded request on behalf of `session`. Read-only requests
    // run under a shared lock, mutations under an exclusive one (DR-004).
    Response dispatch(const Request& req, Session& session);
    // dispatch() minus bookkeeping (statistics are recorded by dispatch()).

    // Routes SIGINT/SIGTERM to shutdown() of the most recently listen()ing server.
    static void install_signal_handlers();

    const std::string& socket_path() const { return socket_path_; }

    // Runtime statistics (what the `stats` request reports).
    ServerStats& stats() { return stats_; }
    // Must be called with the filesystem lock held (shared is enough).
    StatList collect_stats();

    // Introspection (thread-safe).
    size_t session_count() const { return sessions_.active_count(); }
    // Connections currently being served.
    size_t active_connections() const;
    // Handler threads not yet joined (finished ones are reaped on the next accept).
    size_t connection_threads() const;
    // The filesystem lock; exposed so tests can prove shared/exclusive behaviour.
    std::shared_mutex& fs_mutex() { return fs_mutex_; }

private:
    struct Conn {
        std::thread thread;
        std::atomic<bool> done{false};
    };
    void reap_finished();
    void finish();
    void close_storage();
    Response dispatch_impl(const Request& req, Session& session);

    ResourceLimits limits_;
    Filesystem fs_;
    // Declared in this order so storage_ is destroyed before the env it uses.
    std::unique_ptr<IoEnv> owned_io_;
    std::unique_ptr<StorageEngine> storage_;
    RecoveryReport recovery_report_;
    std::string persistence_detail_;
    bool storage_closed_ = false;
    std::shared_mutex fs_mutex_;  // single global reader-writer lock (DR-004)
    SessionManager sessions_;
    ServerStats stats_;

    std::string socket_path_;
    int listen_fd_ = -1;
    int wake_read_ = -1;
    int wake_write_ = -1;
    std::atomic<bool> listening_{false};

    mutable std::mutex conn_mutex_;
    std::list<Conn> conns_;
    std::set<int> active_fds_;
};

}  // namespace minifs
