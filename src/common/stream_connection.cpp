#include "minifs/stream_connection.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>

#include "minifs/protocol.h"

namespace minifs {

int64_t monotonic_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

namespace {
using Err = ErrorCode;

int64_t deadline_from(int ms) { return ms > 0 ? monotonic_ms() + ms : -1; }

int poll_timeout(int64_t deadline_ms) {
    if (deadline_ms < 0) return -1;
    const int64_t left = deadline_ms - monotonic_ms();
    if (left <= 0) return 0;
    return static_cast<int>(std::min<int64_t>(left, INT_MAX));
}
}  // namespace

StreamConnection::StreamConnection(int fd, bool owns_fd, std::string peer)
    : fd_(fd), owns_fd_(owns_fd), peer_(std::move(peer)) {
    if (fd_ >= 0) {
        const int flags = ::fcntl(fd_, F_GETFL);
        if (flags >= 0) ::fcntl(fd_, F_SETFL, flags | O_NONBLOCK);
    }
}

StreamConnection::~StreamConnection() { close(); }

void StreamConnection::interrupt() {
    if (fd_ >= 0) ::shutdown(fd_, SHUT_RDWR);
}

void StreamConnection::close() {
    if (closed_.exchange(true)) return;
    on_close();
    if (owns_fd_ && fd_ >= 0) ::close(fd_);
    fd_ = -1;
}

IoResult StreamConnection::wait_fd(short events, int64_t deadline_ms) {
    while (true) {
        if (fd_ < 0) return IoResult::Error;
        pollfd p{fd_, events, 0};
        const int rc = ::poll(&p, 1, poll_timeout(deadline_ms));
        if (rc > 0) return IoResult::Ok;   // ready, or an error/hangup the next read/write reports
        if (rc == 0) return IoResult::Timeout;
        if (errno != EINTR) return IoResult::Error;
    }
}

Result<std::vector<uint8_t>> StreamConnection::read_frame(ReadStatus* status) {
    using R = Result<std::vector<uint8_t>>;
    auto done = [&](ReadStatus s, ErrorCode e) {
        if (status) *status = s;
        return R::err(e);
    };
    if (status) *status = ReadStatus::Ok;

    // Prefix. The idle deadline covers the wait for the first byte; once a frame has
    // started it must finish within frame_ms, so a trickling peer cannot hold the thread.
    uint8_t prefix[FRAME_PREFIX_SIZE];
    size_t got = 0;
    const int64_t idle_deadline = deadline_from(timeouts_.idle_ms);
    int64_t frame_deadline = -1;
    while (got < sizeof(prefix)) {
        size_t n = 0;
        const IoResult r = read_some(prefix + got, sizeof(prefix) - got, got == 0 ? idle_deadline : frame_deadline, &n);
        if (r == IoResult::Ok) {
            if (got == 0) frame_deadline = deadline_from(timeouts_.frame_ms);
            got += n;
            data_likely_ready_ = true;
        } else if (r == IoResult::Eof) {
            return got == 0 ? done(ReadStatus::Eof, Err::ERR_IO_ERROR) : done(ReadStatus::Error, Err::ERR_IO_ERROR);
        } else if (r == IoResult::Timeout) {
            return got == 0 ? done(ReadStatus::IdleTimeout, Err::ERR_TIMEOUT)
                            : done(ReadStatus::FrameTimeout, Err::ERR_TIMEOUT);
        } else {
            return done(ReadStatus::Error, Err::ERR_IO_ERROR);
        }
    }
    const uint32_t len = static_cast<uint32_t>(prefix[0]) | (static_cast<uint32_t>(prefix[1]) << 8) |
                         (static_cast<uint32_t>(prefix[2]) << 16) | (static_cast<uint32_t>(prefix[3]) << 24);
    if (len > MAX_FRAME_SIZE) return done(ReadStatus::TooLarge, Err::ERR_FRAME_TOO_LARGE);

    std::vector<uint8_t> body(len);
    size_t have = 0;
    struct ResetHint {
        bool& flag;
        ~ResetHint() { flag = false; }
    } reset_hint{data_likely_ready_};
    while (have < len) {
        size_t n = 0;
        const IoResult r = read_some(body.data() + have, len - have, frame_deadline, &n);
        if (r == IoResult::Ok) have += n;
        else if (r == IoResult::Timeout) return done(ReadStatus::FrameTimeout, Err::ERR_TIMEOUT);
        else return done(ReadStatus::Error, Err::ERR_IO_ERROR);
    }
    return R::ok(std::move(body));
}

Result<void> StreamConnection::write_frame(const std::vector<uint8_t>& body) {
    if (body.size() > MAX_FRAME_SIZE) return Result<void>::err(Err::ERR_FRAME_TOO_LARGE);
    // One buffer, one write: a frame is never split by another writer's bytes.
    std::vector<uint8_t> out;
    out.reserve(FRAME_PREFIX_SIZE + body.size());
    const uint32_t len = static_cast<uint32_t>(body.size());
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>((len >> (8 * i)) & 0xFF));
    out.insert(out.end(), body.begin(), body.end());
    const IoResult r = write_bytes(out.data(), out.size(), deadline_from(timeouts_.write_ms));
    if (r == IoResult::Ok) return Result<void>::ok();
    return Result<void>::err(r == IoResult::Timeout ? Err::ERR_TIMEOUT : Err::ERR_IO_ERROR);
}

IoResult FdConnection::read_some(uint8_t* buf, size_t len, int64_t deadline_ms, size_t* n) {
    bool try_first = data_likely_ready_;
    while (true) {
        if (!try_first) {
            const IoResult w = wait_fd(POLLIN, deadline_ms);
            if (w != IoResult::Ok) return w;
        }
        try_first = false;
        const ssize_t r = ::read(fd_, buf, len);
        if (r > 0) { *n = static_cast<size_t>(r); return IoResult::Ok; }
        if (r == 0) return IoResult::Eof;
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
        return IoResult::Error;
    }
}

IoResult FdConnection::write_bytes(const uint8_t* buf, size_t len, int64_t deadline_ms) {
    size_t done = 0;
    while (done < len) {
        const ssize_t r = ::write(fd_, buf + done, len - done);
        if (r > 0) { done += static_cast<size_t>(r); continue; }
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            const IoResult w = wait_fd(POLLOUT, deadline_ms);
            if (w != IoResult::Ok) return w;
            continue;
        }
        return IoResult::Error;
    }
    return IoResult::Ok;
}

}  // namespace minifs
