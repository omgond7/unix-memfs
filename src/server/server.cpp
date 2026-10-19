#include "minifs/server.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <chrono>
#include <cstring>
#include <type_traits>

#include "minifs/io_helpers.h"
#include "minifs/socket_transport.h"
#include "minifs/stream_connection.h"
#include "minifs/log.h"
#include "minifs/mutation.h"
#include "minifs/snapshot.h"

namespace minifs {

namespace {
using Err = ErrorCode;

// Write end of the wake pipe for the signal handler (async-signal-safe use only).
volatile int g_wake_fd = -1;

void signal_handler(int) {
    int fd = g_wake_fd;
    if (fd >= 0) {
        const char c = 1;
        ssize_t ignored = ::write(fd, &c, 1);
        (void)ignored;
    }
}

Response error_response(ErrorCode code) {
    return ErrorResponse{code, error_to_string(code)};
}

Response from_void(const Result<void>& r) {
    if (r.is_err()) return error_response(r.error());
    return OkResponse{};
}
}  // namespace

Server::Server(const ResourceLimits& limits) : limits_(limits), fs_(limits) {}

Result<void> Server::enable_persistence(const StorageConfig& config, IoEnv* io, SyncMode sync) {
    if (storage_ || listening_) return Result<void>::err(Err::ERR_INTERNAL);
    if (!io) {
        owned_io_ = std::make_unique<PosixIoEnv>(sync);
        io = owned_io_.get();
    }
    auto engine = std::make_unique<StorageEngine>(*io, config);
    auto recovered = engine->open(limits_);
    if (recovered.is_err()) {
        persistence_detail_ = engine->detail();
        return Result<void>::err(recovered.error());
    }
    std::unique_lock<std::shared_mutex> lock(fs_mutex_);
    fs_ = std::move(recovered.value().fs);
    recovery_report_ = std::move(recovered.value().report);
    storage_ = std::move(engine);
    storage_closed_ = false;
    const RecoveryReport& rep = recovery_report_;
    if (rep.fresh_start) {
        log_info("created a new filesystem", {{"data_dir", config.dir}});
    } else {
        log_info("recovered filesystem", {{"data_dir", config.dir},
                                          {"snapshot_seq", std::to_string(rep.snapshot_seq)},
                                          {"log_records_replayed", std::to_string(rep.records_replayed)},
                                          {"last_seq", std::to_string(rep.last_seq)}});
    }
    for (const std::string& w : rep.warnings) log_warn(w);
    return Result<void>::ok();
}

Result<std::vector<uint8_t>> Server::export_state() {
    std::shared_lock<std::shared_mutex> lock(fs_mutex_);
    return serialise_filesystem(fs_, storage_ ? storage_->last_seq() : 0);
}

// Final checkpoint so the next start is a quick snapshot load, then close the log.
// A failed checkpoint is harmless: the WAL already holds everything.
void Server::close_storage() {
    std::unique_lock<std::shared_mutex> lock(fs_mutex_);
    if (!storage_ || storage_closed_) return;
    storage_closed_ = true;
    storage_->checkpoint(fs_);
    storage_->close();
}

Server::~Server() {
    shutdown();
    finish();
    close_storage();
    if (transport_ && g_wake_fd == transport_->wake_fd()) g_wake_fd = -1;
}

Result<void> Server::listen(const std::string& socket_path) {
    return listen_on(std::make_unique<UdsTransport>(), socket_path);
}

Result<void> Server::listen_on(std::unique_ptr<Transport> transport, const std::string& address) {
    ignore_sigpipe();
    if (listening_ || transport_ || !transport) return Result<void>::err(Err::ERR_INTERNAL);
    auto r = transport->listen(address);
    if (r.is_err()) return r;
    transport_ = std::move(transport);
    address_ = transport_->local_address();
    g_wake_fd = transport_->wake_fd();
    listening_ = true;
    log_info("listening on " + address_, {{"transport", transport_->name()}});
    return Result<void>::ok();
}

void Server::install_signal_handlers() {
    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);
}

void Server::shutdown() {
    if (transport_) transport_->shutdown();
}

size_t Server::active_connections() const {
    std::lock_guard<std::mutex> lock(conn_mutex_);
    return active_.size();
}

size_t Server::connection_threads() const {
    std::lock_guard<std::mutex> lock(conn_mutex_);
    return conns_.size();
}

void Server::reap_finished() {
    std::lock_guard<std::mutex> lock(conn_mutex_);
    for (auto it = conns_.begin(); it != conns_.end();) {
        if (it->done.load()) {
            it->thread.join();
            it = conns_.erase(it);
        } else {
            ++it;
        }
    }
}

void Server::accept_loop() {
    if (!listening_ || !transport_) return;
    struct Done { ~Done() { log_info("shutdown complete"); } } done_logger;
    int64_t last_reject_log_ms = 0;
    uint64_t rejects_since_log = 0;

    while (true) {
        auto accepted = transport_->accept();
        if (accepted.is_err()) {
            if (accepted.error() == Err::ERR_INTERNAL) break;   // the listener is gone
            log_warn("accept failed", {{"error", error_to_string(accepted.error())}});
            std::this_thread::sleep_for(std::chrono::milliseconds(50));   // e.g. out of descriptors: do not spin
            continue;
        }
        if (!accepted.value()) {
            log_info("shutdown requested; disconnecting clients and writing a final checkpoint");
            break;
        }
        reap_finished();
        std::unique_ptr<Connection> conn = accepted.take_value();
        conn->set_timeouts(options_.timeouts);

        std::lock_guard<std::mutex> lock(conn_mutex_);
        const bool over_limit = options_.max_connections != 0 && active_.size() >= options_.max_connections;
        if (over_limit) {
            stats_.connection_rejected();
            ++rejects_since_log;
            const int64_t now = monotonic_ms();
            if (now - last_reject_log_ms >= 1000) {   // a flood must not also flood the log
                log_warn("connection limit reached; turning clients away",
                         {{"limit", std::to_string(options_.max_connections)},
                          {"rejected_since_last_report", std::to_string(rejects_since_log)}});
                last_reject_log_ms = now;
                rejects_since_log = 0;
            }
            if (rejecting_.size() >= options_.max_pending_rejections) continue;   // drop silently

            Connection* raw = conn.get();
            rejecting_.insert(raw);
            conns_.emplace_back();
            Conn& slot = conns_.back();
            slot.thread = std::thread([this, c = std::move(conn), &slot]() mutable { reject_connection(*c, slot); });
            continue;
        }
        Connection* raw = conn.get();
        active_.insert(raw);
        conns_.emplace_back();
        Conn& slot = conns_.back();
        slot.thread = std::thread([this, c = std::move(conn), &slot]() mutable { run_connection(*c, slot); });
        (void)raw;
    }
    finish();
}

void Server::run_connection(Connection& conn, Conn& slot) {
    serve_connection(conn);
    {
        std::lock_guard<std::mutex> lock(conn_mutex_);
        active_.erase(&conn);   // before close: finish() only interrupts connections still listed
    }
    conn.close();
    slot.done.store(true);
}

namespace {
bool send_response(Connection& conn, uint32_t request_id, uint16_t req_opcode, const Response& resp);

// After the last frame we send, wait briefly for the peer's side to drain. Closing a socket
// that still has unread incoming data makes TCP send a reset, which can destroy the frame
// we just wrote before the peer reads it.
void linger_for_peer(Connection& conn) {
    Timeouts t = Timeouts();
    t.idle_ms = 250;
    t.frame_ms = 250;
    conn.set_timeouts(t);
    ReadStatus st;
    conn.read_frame(&st);
}
}  // namespace

void Server::reject_connection(Connection& conn, Conn& slot) {
    // For TLS this costs a handshake, bounded by handshake_ms and by max_pending_rejections.
    if (conn.handshake().is_ok()) {
        send_response(conn, 0, OP_ERROR, error_response(Err::ERR_RESOURCE_LIMIT));
        linger_for_peer(conn);
    }
    {
        std::lock_guard<std::mutex> lock(conn_mutex_);
        rejecting_.erase(&conn);
    }
    conn.close();
    slot.done.store(true);
}

// Disconnects every client, joins their threads, closes the listener and
// removes the socket file.
void Server::finish() {
    {
        std::lock_guard<std::mutex> lock(conn_mutex_);
        for (Connection* c : active_) c->interrupt();     // unblocks their reads
        for (Connection* c : rejecting_) c->interrupt();
    }
    while (true) {
        std::thread t;
        {
            std::lock_guard<std::mutex> lock(conn_mutex_);
            if (conns_.empty()) break;
            t = std::move(conns_.front().thread);
        }
        if (t.joinable()) t.join();
        std::lock_guard<std::mutex> lock(conn_mutex_);
        conns_.pop_front();
    }
    if (transport_) transport_->close();   // the object stays: shutdown() must remain callable
    listening_ = false;
    close_storage();   // no client is running any more
}

// ---------------------------------------------------------------------------
// Per-connection protocol loop
// ---------------------------------------------------------------------------

namespace {
bool send_response(Connection& conn, uint32_t request_id, uint16_t req_opcode, const Response& resp) {
    auto payload = encode_response(resp);
    Response actual = resp;
    if (payload.is_err()) {  // response too large to represent: report that instead
        actual = ErrorResponse{payload.error(), error_to_string(payload.error())};
        payload = encode_response(actual);
    }
    FrameHeader h{PROTOCOL_VERSION, request_id, response_opcode(req_opcode, actual)};
    auto body = encode_frame_body(h, payload.value());
    if (body.is_err()) {
        actual = error_response(body.error());
        h.opcode = OP_ERROR;
        body = encode_frame_body(h, encode_response(actual).value());
    }
    return conn.write_frame(body.value()).is_ok();
}

// Destroys the session however serve_connection() exits.
struct SessionGuard {
    SessionManager& manager;
    uint64_t id;
    ~SessionGuard() { manager.destroy_session(id); }
};
}  // namespace

void Server::handle_client(int fd) {
    FdConnection conn(fd, /*owns_fd=*/false, "fd");
    conn.set_timeouts(options_.timeouts);
    serve_connection(conn);
}

void Server::serve_connection(Connection& conn) {
    Session& session = sessions_.create_session();
    SessionGuard guard{sessions_, session.id()};   // declared first: destroyed last, after the log line below
    stats_.connection_opened();
    const std::string sid = std::to_string(session.id());
    log_debug("client connected", {{"session", sid}, {"peer", conn.peer_info()}});
    struct Closer {
        ServerStats& stats;
        std::string session;
        ~Closer() {
            log_debug("client disconnected", {{"session", session}});
            stats.connection_closed();
        }
    } closer{stats_, sid};

    // Transport-level handshake first (TLS, including client-certificate checks).
    auto hs = conn.handshake();
    if (hs.is_err()) {
        stats_.handshake_failed();
        log_warn("transport handshake failed", {{"peer", conn.peer_info()}, {"session", sid},
                                                {"reason", conn.detail().empty() ? error_to_string(hs.error()) : conn.detail()}});
        return;
    }
    if (!conn.identity().empty()) {
        session.set_identity(conn.identity());
        log_info("client authenticated", {{"identity", conn.identity()}, {"peer", conn.peer_info()}, {"session", sid}});
    }
    protocol_loop(conn, session);
}

void Server::protocol_loop(Connection& conn, Session& session) {
    // A client that connects but never speaks must not hold a slot: until the protocol
    // HELLO arrives it gets handshake_ms, and only then the (usually longer) idle timeout.
    const Timeouts normal = options_.timeouts;
    Timeouts pre_hello = normal;
    pre_hello.idle_ms = normal.handshake_ms;
    conn.set_timeouts(pre_hello);

    auto note_timeout = [&](ReadStatus st) {
        stats_.idle_timed_out();
        log_info(st == ReadStatus::IdleTimeout ? "closing idle connection" : "closing connection that stalled mid-frame",
                 {{"session", std::to_string(session.id())}, {"peer", conn.peer_info()}});
        send_response(conn, 0, OP_ERROR, error_response(Err::ERR_TIMEOUT));
        linger_for_peer(conn);
    };

    // --- Handshake: the first frame must be a HELLO with a supported version ---
    {
        ReadStatus st;
        auto raw = conn.read_frame(&st);
        if (raw.is_err()) {
            if (st == ReadStatus::IdleTimeout || st == ReadStatus::FrameTimeout) note_timeout(st);
            else if (st == ReadStatus::TooLarge) { send_response(conn, 0, OP_HELLO, error_response(Err::ERR_FRAME_TOO_LARGE)); linger_for_peer(conn); }
            return;
        }
        auto frame = decode_frame_body(raw.value().data(), raw.value().size());
        if (frame.is_err()) {
            send_response(conn, 0, OP_HELLO, error_response(frame.error()));
            linger_for_peer(conn);
            return;
        }
        const FrameHeader& h = frame.value().header;
        if (h.version != PROTOCOL_VERSION) {
            send_response(conn, h.request_id, OP_HELLO, error_response(Err::ERR_VERSION_MISMATCH));
            linger_for_peer(conn);
            return;
        }
        if (h.opcode != OP_HELLO) {
            send_response(conn, h.request_id, h.opcode, error_response(Err::ERR_PROTOCOL_ERROR));
            linger_for_peer(conn);
            return;
        }
        auto hello = decode_request(h.opcode, frame.value().payload);
        if (hello.is_err()) {
            send_response(conn, h.request_id, OP_HELLO, error_response(hello.error()));
            linger_for_peer(conn);
            return;
        }
        const uint16_t client_version = std::get<HelloRequest>(hello.value()).client_version;
        if (client_version == 0) {
            send_response(conn, h.request_id, OP_HELLO, error_response(Err::ERR_VERSION_MISMATCH));
            linger_for_peer(conn);
            return;
        }
        const uint16_t negotiated = std::min(client_version, PROTOCOL_VERSION);
        if (!send_response(conn, h.request_id, OP_HELLO, HelloAckResponse{negotiated})) return;
    }
    conn.set_timeouts(normal);

    // --- Request loop ---
    while (true) {
        ReadStatus st;
        auto raw = conn.read_frame(&st);
        if (raw.is_err()) {
            // Clean EOF and I/O errors just end the session. An oversized frame leaves the
            // stream unsynchronised, so tell the client and hang up; a stalled client is told why.
            if (st == ReadStatus::TooLarge) {
                send_response(conn, 0, OP_ERROR, error_response(Err::ERR_FRAME_TOO_LARGE));
                linger_for_peer(conn);
            } else if (st == ReadStatus::IdleTimeout || st == ReadStatus::FrameTimeout) {
                note_timeout(st);
            }
            return;
        }
        auto frame = decode_frame_body(raw.value().data(), raw.value().size());
        if (frame.is_err()) {
            if (!send_response(conn, 0, OP_ERROR, error_response(frame.error()))) return;
            continue;  // length-prefixed framing is still in sync
        }
        const FrameHeader& h = frame.value().header;
        if (h.version != PROTOCOL_VERSION) {
            log_warn("rejecting frame with unsupported protocol version",
                     {{"session", std::to_string(session.id())}, {"version", std::to_string(h.version)}});
            send_response(conn, h.request_id, h.opcode, error_response(Err::ERR_VERSION_MISMATCH));
            linger_for_peer(conn);
            return;
        }
        auto req = decode_request(h.opcode, frame.value().payload);
        Response resp = req.is_err() ? error_response(req.error()) : dispatch(req.value(), session);
        if (!send_response(conn, h.request_id, h.opcode, resp)) return;
    }
}

// ---------------------------------------------------------------------------
// Dispatch
// ---------------------------------------------------------------------------

Response Server::dispatch(const Request& req, Session& session) {
    Response resp = dispatch_impl(req, session);
    stats_.record_request(is_mutation(req), std::holds_alternative<ErrorResponse>(resp));
    return resp;
}

StatList Server::collect_stats() {
    auto u = [](uint64_t v) { return std::to_string(v); };
    auto f = [](double v, int decimals) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.*f", decimals, v);
        return std::string(buf);
    };
    StatList out;
    out.push_back({"uptime_seconds", f(stats_.uptime_ms() / 1000.0, 3)});
    out.push_back({"requests_total", u(stats_.total_requests())});
    out.push_back({"requests_read", u(stats_.read_requests())});
    out.push_back({"requests_mutation", u(stats_.mutation_requests())});
    out.push_back({"responses_error", u(stats_.error_responses())});
    out.push_back({"requests_per_sec_recent", f(stats_.recent_rate(), 2)});
    out.push_back({"requests_per_sec_average", f(stats_.average_rate(), 2)});
    out.push_back({"connections_accepted", u(stats_.connections_accepted())});
    out.push_back({"connections_active", u(stats_.active_connections())});
    out.push_back({"connections_rejected", u(stats_.connections_rejected())});
    out.push_back({"handshake_failures", u(stats_.handshake_failures())});
    out.push_back({"idle_timeouts", u(stats_.idle_timeouts())});
    out.push_back({"transport", transport_ ? transport_->name() : "none"});
    out.push_back({"sessions_active", u(sessions_.active_count())});
    out.push_back({"inodes", u(fs_.inode_table().count())});
    out.push_back({"file_bytes", u(fs_.total_size())});
    out.push_back({"memory_peak_rss_bytes", u(peak_rss_bytes())});
    out.push_back({"persistence", storage_ ? "enabled" : "disabled"});
    if (storage_) {
        out.push_back({"wal_last_seq", u(storage_->last_seq())});
        out.push_back({"wal_segment_bytes", u(storage_->wal_size())});
        out.push_back({"wal_broken", storage_->wal_broken() ? "true" : "false"});
        out.push_back({"snapshot_last_seq", u(storage_->last_snapshot_seq())});
        out.push_back({"checkpoints_completed", u(storage_->checkpoints_completed())});
        out.push_back({"checkpoint_last_unix_ms", std::to_string(storage_->last_checkpoint_unix_ms())});
        out.push_back({"mutations_since_checkpoint", u(storage_->mutations_since_checkpoint())});
    }
    return out;
}

Response Server::dispatch_impl(const Request& req, Session& session) {
    // One global lock: exclusive for mutations, shared for everything else.
    // (cd only changes this session's own state, which no other thread touches.)
    std::unique_lock<std::shared_mutex> write_lock(fs_mutex_, std::defer_lock);
    std::shared_lock<std::shared_mutex> read_lock(fs_mutex_, std::defer_lock);
    if (is_mutation(req)) {
        write_lock.lock();
        // Log (and fsync) first, then apply: a mutation the client is told about is
        // always recoverable, and a failed log write changes nothing.
        return from_void(execute_mutation(fs_, storage_.get(), req, session.cwd()));
    } else {
        read_lock.lock();
    }
    // The working directory is checked by the filesystem on every use: if another
    // client deleted it, relative paths fail with ERR_CWD_DELETED (MFS-042).
    const InodeNumber cwd = session.cwd();

    return std::visit(
        [&](const auto& r) -> Response {
            using T = std::decay_t<decltype(r)>;
            if constexpr (std::is_same_v<T, HelloRequest>) {
                if (r.client_version == 0) return error_response(Err::ERR_VERSION_MISMATCH);
                return HelloAckResponse{std::min(r.client_version, PROTOCOL_VERSION)};
            } else if constexpr (std::is_same_v<T, PwdRequest>) {
                auto p = fs_.path_of(cwd);
                if (p.is_err()) return error_response(Err::ERR_CWD_DELETED);
                return PwdResponse{p.take_value()};
            } else if constexpr (std::is_same_v<T, LsRequest>) {
                auto l = fs_.ls(r.path, cwd);
                if (l.is_err()) return error_response(l.error());
                LsResponse out;
                for (const auto& e : l.value()) out.entries.push_back(e.name);
                return out;
            } else if constexpr (std::is_same_v<T, LsLongRequest>) {
                auto l = fs_.ls_long(r.path, cwd);
                if (l.is_err()) return error_response(l.error());
                LsLongResponse out;
                for (const auto& e : l.value()) {
                    out.entries.push_back({e.name, e.type, e.size, e.created_at, e.modified_at, e.ino});
                }
                return out;
            } else if constexpr (std::is_same_v<T, CdRequest>) {
                auto ino = fs_.resolve_path(r.path, cwd);
                if (ino.is_err()) return error_response(ino.error());
                if (fs_.get_inode(ino.value())->metadata.type != InodeType::Directory) {
                    return error_response(Err::ERR_NOT_A_DIRECTORY);
                }
                session.set_cwd(ino.value());
                return OkResponse{};
            } else if constexpr (std::is_same_v<T, StatRequest>) {
                auto s = fs_.stat(r.path, cwd);
                if (s.is_err()) return error_response(s.error());
                const InodeMetadata& m = s.value();
                return StatResponse{m.type, m.size, m.ino, m.created_at, m.modified_at};
            } else if constexpr (std::is_same_v<T, ReadRequest>) {
                auto d = fs_.read_file(r.path, cwd);
                if (d.is_err()) return error_response(d.error());
                return ReadResponse{d.take_value()};
            } else if constexpr (std::is_same_v<T, StatsRequest>) {
                // Reports the state before this request is itself counted.
                StatsResponse out;
                for (auto& kv : collect_stats()) out.entries.push_back({kv.first, kv.second});
                return out;
            } else {
                // Mutations were handled above.
                return error_response(Err::ERR_INTERNAL);
            }
        },
        req);
}

}  // namespace minifs
