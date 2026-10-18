#include "minifs/server.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <type_traits>

#include "minifs/io_helpers.h"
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

void set_cloexec(int fd) {
    int flags = ::fcntl(fd, F_GETFD);
    if (flags >= 0) ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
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
    if (wake_read_ >= 0) ::close(wake_read_);
    if (wake_write_ >= 0) {
        if (g_wake_fd == wake_write_) g_wake_fd = -1;
        ::close(wake_write_);
    }
}

Result<void> Server::listen(const std::string& socket_path) {
    ignore_sigpipe();
    if (listening_) return Result<void>::err(Err::ERR_INTERNAL);

    sockaddr_un addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (socket_path.empty() || socket_path.size() >= sizeof(addr.sun_path)) {
        return Result<void>::err(Err::ERR_PATH_TOO_LONG);
    }
    std::memcpy(addr.sun_path, socket_path.c_str(), socket_path.size() + 1);

    int fds[2];
    if (::pipe(fds) != 0) return Result<void>::err(Err::ERR_IO_ERROR);
    set_cloexec(fds[0]);
    set_cloexec(fds[1]);
    ::fcntl(fds[1], F_SETFL, ::fcntl(fds[1], F_GETFL) | O_NONBLOCK);

    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        ::close(fds[0]);
        ::close(fds[1]);
        return Result<void>::err(Err::ERR_IO_ERROR);
    }
    set_cloexec(fd);

    ::unlink(socket_path.c_str());  // remove a stale socket from an unclean exit
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(fd, SOMAXCONN) != 0) {
        ::close(fd);
        ::close(fds[0]);
        ::close(fds[1]);
        return Result<void>::err(Err::ERR_IO_ERROR);
    }

    listen_fd_ = fd;
    wake_read_ = fds[0];
    wake_write_ = fds[1];
    g_wake_fd = wake_write_;
    socket_path_ = socket_path;
    listening_ = true;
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
    if (wake_write_ >= 0) {
        const char c = 1;
        ssize_t ignored = ::write(wake_write_, &c, 1);
        (void)ignored;
    }
}

size_t Server::active_connections() const {
    std::lock_guard<std::mutex> lock(conn_mutex_);
    return active_fds_.size();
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
    if (!listening_) return;
    while (true) {
        pollfd fds[2] = {{listen_fd_, POLLIN, 0}, {wake_read_, POLLIN, 0}};
        int rc = ::poll(fds, 2, -1);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (fds[1].revents & POLLIN) break;
        if (!(fds[0].revents & POLLIN)) continue;

        int client = ::accept(listen_fd_, nullptr, nullptr);
        if (client < 0) {
            if (errno == EINTR || errno == ECONNABORTED || errno == EAGAIN) continue;
            break;
        }
        set_cloexec(client);
        reap_finished();

        std::lock_guard<std::mutex> lock(conn_mutex_);
        active_fds_.insert(client);
        conns_.emplace_back();
        Conn& conn = conns_.back();
        conn.thread = std::thread([this, client, &conn]() {
            handle_client(client);
            {
                std::lock_guard<std::mutex> l(conn_mutex_);
                active_fds_.erase(client);
            }
            ::close(client);
            conn.done.store(true);
        });
    }
    finish();
}

// Disconnects every client, joins their threads, closes the listener and
// removes the socket file.
void Server::finish() {
    {
        std::lock_guard<std::mutex> lock(conn_mutex_);
        for (int fd : active_fds_) ::shutdown(fd, SHUT_RDWR);  // unblocks their reads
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
    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        ::unlink(socket_path_.c_str());
    }
    listening_ = false;
    close_storage();   // no client is running any more
}

// ---------------------------------------------------------------------------
// Per-connection protocol loop
// ---------------------------------------------------------------------------

namespace {
bool send_response(int fd, uint32_t request_id, uint16_t req_opcode, const Response& resp) {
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
    return write_frame(fd, body.value()).is_ok();
}
}  // namespace

namespace {
// Destroys the session however handle_client() exits.
struct SessionGuard {
    SessionManager& manager;
    uint64_t id;
    ~SessionGuard() { manager.destroy_session(id); }
};
}  // namespace

void Server::handle_client(int fd) {
    Session& session = sessions_.create_session();
    SessionGuard guard{sessions_, session.id()};

    // --- Handshake: the first frame must be a HELLO with a supported version ---
    {
        auto raw = read_frame(fd);
        if (raw.is_err()) {
            if (raw.error() == Err::ERR_FRAME_TOO_LARGE) {
                send_response(fd, 0, OP_HELLO, error_response(Err::ERR_FRAME_TOO_LARGE));
            }
            return;
        }
        auto frame = decode_frame_body(raw.value().data(), raw.value().size());
        if (frame.is_err()) {
            send_response(fd, 0, OP_HELLO, error_response(frame.error()));
            return;
        }
        const FrameHeader& h = frame.value().header;
        if (h.version != PROTOCOL_VERSION) {
            send_response(fd, h.request_id, OP_HELLO, error_response(Err::ERR_VERSION_MISMATCH));
            return;
        }
        if (h.opcode != OP_HELLO) {
            send_response(fd, h.request_id, h.opcode, error_response(Err::ERR_PROTOCOL_ERROR));
            return;
        }
        auto hello = decode_request(h.opcode, frame.value().payload);
        if (hello.is_err()) {
            send_response(fd, h.request_id, OP_HELLO, error_response(hello.error()));
            return;
        }
        const uint16_t client_version = std::get<HelloRequest>(hello.value()).client_version;
        if (client_version == 0) {
            send_response(fd, h.request_id, OP_HELLO, error_response(Err::ERR_VERSION_MISMATCH));
            return;
        }
        const uint16_t negotiated = std::min(client_version, PROTOCOL_VERSION);
        if (!send_response(fd, h.request_id, OP_HELLO, HelloAckResponse{negotiated})) return;
    }

    // --- Request loop ---
    while (true) {
        auto raw = read_frame(fd);
        if (raw.is_err()) {
            // Clean EOF and I/O errors just end the session. An oversized frame
            // leaves the stream unsynchronised, so tell the client and hang up.
            if (raw.error() == Err::ERR_FRAME_TOO_LARGE) {
                send_response(fd, 0, OP_ERROR, error_response(Err::ERR_FRAME_TOO_LARGE));
            }
            return;
        }
        auto frame = decode_frame_body(raw.value().data(), raw.value().size());
        if (frame.is_err()) {
            if (!send_response(fd, 0, OP_ERROR, error_response(frame.error()))) return;
            continue;  // length-prefixed framing is still in sync
        }
        const FrameHeader& h = frame.value().header;
        if (h.version != PROTOCOL_VERSION) {
            send_response(fd, h.request_id, h.opcode, error_response(Err::ERR_VERSION_MISMATCH));
            return;
        }
        auto req = decode_request(h.opcode, frame.value().payload);
        Response resp = req.is_err() ? error_response(req.error()) : dispatch(req.value(), session);
        if (!send_response(fd, h.request_id, h.opcode, resp)) return;
    }
}

// ---------------------------------------------------------------------------
// Dispatch
// ---------------------------------------------------------------------------

Response Server::dispatch(const Request& req, Session& session) {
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
            } else {
                // Mutations were handled above.
                return error_response(Err::ERR_INTERNAL);
            }
        },
        req);
}

}  // namespace minifs
