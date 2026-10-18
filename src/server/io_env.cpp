#include "minifs/io_env.h"

#include <fcntl.h>

namespace minifs {

namespace {
using Err = ErrorCode;
}

Result<void> IoEnv::read_exact(int fd, uint8_t* buf, size_t len) {
    size_t done = 0;
    while (done < len) {
        auto n = read_file(fd, buf + done, len - done);
        if (n.is_err()) return Result<void>::err(n.error());
        if (n.value() == 0) return Result<void>::err(Err::ERR_IO_ERROR);  // unexpected EOF
        done += n.value();
    }
    return Result<void>::ok();
}

Result<void> IoEnv::write_all(int fd, const uint8_t* buf, size_t len) {
    size_t done = 0;
    while (done < len) {
        auto n = write_file(fd, buf + done, len - done);
        if (n.is_err()) return Result<void>::err(n.error());
        if (n.value() == 0) return Result<void>::err(Err::ERR_IO_ERROR);  // no progress
        done += n.value();
    }
    return Result<void>::ok();
}

Result<void> IoEnv::pwrite_all(int fd, const uint8_t* buf, size_t len, off_t offset) {
    size_t done = 0;
    while (done < len) {
        auto n = pwrite_file(fd, buf + done, len - done, offset + static_cast<off_t>(done));
        if (n.is_err()) return Result<void>::err(n.error());
        if (n.value() == 0) return Result<void>::err(Err::ERR_IO_ERROR);
        done += n.value();
    }
    return Result<void>::ok();
}

Result<void> IoEnv::pread_exact(int fd, uint8_t* buf, size_t len, off_t offset) {
    size_t done = 0;
    while (done < len) {
        auto n = pread_file(fd, buf + done, len - done, offset + static_cast<off_t>(done));
        if (n.is_err()) return Result<void>::err(n.error());
        if (n.value() == 0) return Result<void>::err(Err::ERR_IO_ERROR);
        done += n.value();
    }
    return Result<void>::ok();
}

Result<std::vector<uint8_t>> IoEnv::read_whole_file(const std::string& path) {
    using R = Result<std::vector<uint8_t>>;
    auto fd = open_file(path, O_RDONLY);
    if (fd.is_err()) return R::err(fd.error());

    std::vector<uint8_t> out;
    uint8_t buf[64 * 1024];
    ErrorCode failure = Err::OK;
    while (true) {
        auto n = read_file(fd.value(), buf, sizeof(buf));
        if (n.is_err()) { failure = n.error(); break; }
        if (n.value() == 0) break;
        out.insert(out.end(), buf, buf + n.value());
    }
    close_file(fd.value());
    if (failure != Err::OK) return R::err(failure);
    return R::ok(std::move(out));
}

}  // namespace minifs
