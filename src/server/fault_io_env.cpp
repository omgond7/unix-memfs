#include "minifs/fault_io_env.h"

#include <fcntl.h>

#include <algorithm>

namespace minifs {

namespace {
using Err = ErrorCode;
bool opens_for_write(int flags) {
    return (flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND)) != 0;
}
}  // namespace

void FaultIoEnv::clear_faults() {
    fail_write_at_ = tear_write_at_ = fail_sync_at_ = fail_rename_at_ = fail_truncate_at_ = 0;
    crash_at_op_ = 0;
    crash_tear_ = false;
    has_capacity_ = false;
    random_one_in_ = 0;
    crashed_ = false;
}

void FaultIoEnv::reset_counters() {
    write_calls_ = sync_calls_ = rename_calls_ = truncate_calls_ = mutating_ops_ = bytes_written_ = 0;
    fail_write_at_ = tear_write_at_ = fail_sync_at_ = fail_rename_at_ = fail_truncate_at_ = 0;
    crash_at_op_ = 0;
    written_.clear();
}

bool FaultIoEnv::begin_mutation() {
    if (crashed_) return false;
    ++mutating_ops_;
    if (crash_at_op_ != 0 && mutating_ops_ == crash_at_op_) {
        crashed_ = true;
        return false;
    }
    return true;
}

template <typename WriteFn>
Result<size_t> FaultIoEnv::do_write(const uint8_t* buf, size_t len, WriteFn inner_write) {
    if (crashed_) return Result<size_t>::err(Err::ERR_IO_ERROR);
    ++write_calls_;
    ++mutating_ops_;

    auto write_prefix = [&](size_t n) -> Result<size_t> {
        if (n == 0) return Result<size_t>::ok(0);
        auto r = inner_write(buf, n);
        if (r.is_ok()) {
            bytes_written_ += r.value();
            if (track_) written_.insert(written_.end(), buf, buf + r.value());
        }
        return r;
    };

    // Crash scheduled for this very operation.
    if (crash_at_op_ != 0 && mutating_ops_ == crash_at_op_) {
        crashed_ = true;
        if (crash_tear_) write_prefix(std::min(crash_tear_keep_, len));
        return Result<size_t>::err(Err::ERR_IO_ERROR);
    }
    if (tear_write_at_ != 0 && write_calls_ == tear_write_at_) {
        crashed_ = true;
        write_prefix(std::min(tear_keep_, len));
        return Result<size_t>::err(Err::ERR_IO_ERROR);
    }
    if (fail_write_at_ != 0 && write_calls_ == fail_write_at_) {
        return Result<size_t>::err(Err::ERR_IO_ERROR);
    }
    if (random_one_in_ != 0 && rng_() % random_one_in_ == 0) {
        return Result<size_t>::err(Err::ERR_IO_ERROR);
    }
    if (has_capacity_) {
        if (bytes_written_ >= capacity_) return Result<size_t>::err(Err::ERR_IO_ERROR);  // ENOSPC
        len = static_cast<size_t>(std::min<uint64_t>(len, capacity_ - bytes_written_));
    }
    return write_prefix(len);
}

Result<int> FaultIoEnv::open_file(const std::string& path, int flags, mode_t mode) {
    if (opens_for_write(flags)) {
        if (!begin_mutation()) return Result<int>::err(Err::ERR_IO_ERROR);
    } else if (crashed_) {
        return Result<int>::err(Err::ERR_IO_ERROR);
    }
    return inner_.open_file(path, flags, mode);
}

Result<void> FaultIoEnv::close_file(int fd) { return inner_.close_file(fd); }

Result<size_t> FaultIoEnv::read_file(int fd, uint8_t* buf, size_t len) {
    if (crashed_) return Result<size_t>::err(Err::ERR_IO_ERROR);
    return inner_.read_file(fd, buf, len);
}

Result<size_t> FaultIoEnv::pread_file(int fd, uint8_t* buf, size_t len, off_t offset) {
    if (crashed_) return Result<size_t>::err(Err::ERR_IO_ERROR);
    return inner_.pread_file(fd, buf, len, offset);
}

Result<size_t> FaultIoEnv::write_file(int fd, const uint8_t* buf, size_t len) {
    return do_write(buf, len, [&](const uint8_t* b, size_t n) { return inner_.write_file(fd, b, n); });
}

Result<size_t> FaultIoEnv::pwrite_file(int fd, const uint8_t* buf, size_t len, off_t offset) {
    return do_write(buf, len, [&](const uint8_t* b, size_t n) { return inner_.pwrite_file(fd, b, n, offset); });
}

Result<void> FaultIoEnv::truncate_file(int fd, uint64_t size) {
    if (!begin_mutation()) return Result<void>::err(Err::ERR_IO_ERROR);
    ++truncate_calls_;
    if (fail_truncate_at_ != 0 && truncate_calls_ == fail_truncate_at_) return Result<void>::err(Err::ERR_IO_ERROR);
    return inner_.truncate_file(fd, size);
}

Result<void> FaultIoEnv::sync_file(int fd) {
    if (!begin_mutation()) return Result<void>::err(Err::ERR_IO_ERROR);
    ++sync_calls_;
    if (fail_sync_at_ != 0 && sync_calls_ == fail_sync_at_) return Result<void>::err(Err::ERR_IO_ERROR);
    return inner_.sync_file(fd);
}

Result<void> FaultIoEnv::rename_file(const std::string& from, const std::string& to) {
    if (!begin_mutation()) return Result<void>::err(Err::ERR_IO_ERROR);
    ++rename_calls_;
    if (fail_rename_at_ != 0 && rename_calls_ == fail_rename_at_) return Result<void>::err(Err::ERR_IO_ERROR);
    return inner_.rename_file(from, to);
}

Result<void> FaultIoEnv::unlink_file(const std::string& path) {
    if (!begin_mutation()) return Result<void>::err(Err::ERR_IO_ERROR);
    return inner_.unlink_file(path);
}

Result<void> FaultIoEnv::make_dir(const std::string& path, mode_t mode) {
    if (!begin_mutation()) return Result<void>::err(Err::ERR_IO_ERROR);
    return inner_.make_dir(path, mode);
}

Result<void> FaultIoEnv::sync_dir(const std::string& path) {
    if (!begin_mutation()) return Result<void>::err(Err::ERR_IO_ERROR);
    return inner_.sync_dir(path);
}

Result<std::vector<std::string>> FaultIoEnv::list_dir(const std::string& path) {
    if (crashed_) return Result<std::vector<std::string>>::err(Err::ERR_IO_ERROR);
    return inner_.list_dir(path);
}

Result<uint64_t> FaultIoEnv::file_size(const std::string& path) {
    if (crashed_) return Result<uint64_t>::err(Err::ERR_IO_ERROR);
    return inner_.file_size(path);
}

}  // namespace minifs
