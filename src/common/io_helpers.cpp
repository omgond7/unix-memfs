#include "minifs/io_helpers.h"

#include <poll.h>
#include <signal.h>
#include <unistd.h>

#include <cerrno>

#include "minifs/protocol.h"

namespace minifs {

namespace {
using Err = ErrorCode;

// Blocks until fd is ready for `events`. False on poll failure.
bool wait_ready(int fd, short events) {
    pollfd p{fd, events, 0};
    while (true) {
        int rc = ::poll(&p, 1, -1);
        if (rc >= 0) return true;
        if (errno != EINTR) return false;
    }
}
}  // namespace

void ignore_sigpipe() {
    ::signal(SIGPIPE, SIG_IGN);
}

Result<void> read_exact(int fd, uint8_t* buf, size_t len, bool* eof) {
    if (eof) *eof = false;
    size_t done = 0;
    while (done < len) {
        ssize_t n = ::read(fd, buf + done, len - done);
        if (n > 0) {
            done += static_cast<size_t>(n);
        } else if (n == 0) {
            if (eof && done == 0) *eof = true;
            return Result<void>::err(Err::ERR_IO_ERROR);
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (!wait_ready(fd, POLLIN)) return Result<void>::err(Err::ERR_IO_ERROR);
        } else {
            return Result<void>::err(Err::ERR_IO_ERROR);
        }
    }
    return Result<void>::ok();
}

Result<void> write_all(int fd, const uint8_t* buf, size_t len) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = ::write(fd, buf + done, len - done);
        if (n >= 0) {
            done += static_cast<size_t>(n);
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (!wait_ready(fd, POLLOUT)) return Result<void>::err(Err::ERR_IO_ERROR);
        } else {
            return Result<void>::err(Err::ERR_IO_ERROR);
        }
    }
    return Result<void>::ok();
}

Result<std::vector<uint8_t>> read_frame(int fd, bool* eof) {
    using R = Result<std::vector<uint8_t>>;
    uint8_t prefix[FRAME_PREFIX_SIZE];
    auto got = read_exact(fd, prefix, sizeof(prefix), eof);
    if (got.is_err()) return R::err(got.error());

    uint32_t len = static_cast<uint32_t>(prefix[0]) | (static_cast<uint32_t>(prefix[1]) << 8) |
                   (static_cast<uint32_t>(prefix[2]) << 16) | (static_cast<uint32_t>(prefix[3]) << 24);
    if (len > MAX_FRAME_SIZE) return R::err(Err::ERR_FRAME_TOO_LARGE);

    std::vector<uint8_t> body(len);
    if (len > 0) {
        bool body_eof = false;
        auto rest = read_exact(fd, body.data(), len, &body_eof);
        if (rest.is_err()) {
            if (eof) *eof = false;  // EOF mid-frame is a truncated frame, not a clean close
            return R::err(rest.error());
        }
    }
    return R::ok(std::move(body));
}

Result<void> write_frame(int fd, const std::vector<uint8_t>& body) {
    if (body.size() > MAX_FRAME_SIZE) return Result<void>::err(Err::ERR_FRAME_TOO_LARGE);
    const uint32_t len = static_cast<uint32_t>(body.size());
    // Single write so concurrent writers on one fd cannot interleave a header
    // with another frame's body.
    std::vector<uint8_t> out;
    out.reserve(FRAME_PREFIX_SIZE + body.size());
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>((len >> (8 * i)) & 0xFF));
    out.insert(out.end(), body.begin(), body.end());
    return write_all(fd, out.data(), out.size());
}

}  // namespace minifs
