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
#include "minifs/transport.h"

namespace minifs {

// Tunables for client connections (MFS-074).
struct ServerOptions {
    // Clients served at once, counting those still handshaking. 0 = unlimited.
    size_t max_connections = 64;
    // Connections turned away over the limit get an error frame, which for TLS needs a
    // handshake; only this many such short-lived rejections run at once, the rest are
    // dropped silently so a flood cannot exhaust threads.
    size_t max_pending_rejections = 16;
    Timeouts timeouts;
};

// Server owning one Filesystem shared by all connections, reachable over any Transport.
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

    // Must be called before listen*().
    void set_options(const ServerOptions& options) { options_ = options; }
    const ServerOptions& options() const { return options_; }

    // Listens on a Unix domain socket, removing a stale socket file first.
    Result<void> listen(const std::string& socket_path);
    // Listens through any transport (TCP, TLS, ...). `address` is the transport's own
    // address syntax. The server takes ownership of the transport.
    Result<void> listen_on(std::unique_ptr<Transport> transport, const std::string& address);
    // Accepts clients (one thread each) until shutdown() is called, then
    // disconnects all clients, joins their threads and removes the socket file.
    void accept_loop();
    // Thread-safe and idempotent; also safe to call before accept_loop().
    void shutdown();

    // Serves one already-accepted descriptor until it closes (does not close it). Mainly
    // for tests that hand the server one end of a socketpair.
    void handle_client(int fd);
    // Full life of one connection: transport handshake (TLS), then the protocol loop.
    // Creates a Session and destroys it however the connection ends.
    void serve_connection(Connection& conn);
    // Executes one decoded request on behalf of `session`. Read-only requests
    // run under a shared lock, mutations under an exclusive one (DR-004).
    Response dispatch(const Request& req, Session& session);
    // dispatch() minus bookkeeping (statistics are recorded by dispatch()).

    // Routes SIGINT/SIGTERM to shutdown() of the most recently listen()ing server.
    static void install_signal_handlers();

    // Where the server listens (socket path, or the bound host:port).
    const std::string& socket_path() const { return address_; }
    const std::string& address() const { return address_; }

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
    void run_connection(Connection& conn, Conn& slot);
    void reject_connection(Connection& conn, Conn& slot);
    void protocol_loop(Connection& conn, Session& session);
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

    ServerOptions options_;
    std::unique_ptr<Transport> transport_;   // kept until destruction so shutdown() stays valid
    std::string address_;
    std::atomic<bool> listening_{false};

    mutable std::mutex conn_mutex_;
    std::list<Conn> conns_;
    std::set<Connection*> active_;     // serving or handshaking (counts toward the limit)
    std::set<Connection*> rejecting_;  // being turned away
};

}  // namespace minifs
