// Raw POSIX implementation of IoEnv: open/read/write/pread/pwrite/fsync/close/
// rename only (DR-006). Every call retries on EINTR.
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>

#include "minifs/io_env.h"

namespace minifs {

namespace {
using Err = ErrorCode;

ErrorCode map_errno(int e) {
    switch (e) {
        case ENOENT: return Err::ERR_NOT_FOUND;
        case EEXIST: return Err::ERR_ALREADY_EXISTS;
        default: return Err::ERR_IO_ERROR;
    }
}

template <typename T>
Result<T> fail() { return Result<T>::err(map_errno(errno)); }
}  // namespace

Result<int> PosixIoEnv::open_file(const std::string& path, int flags, mode_t mode) {
    int fd;
    do { fd = ::open(path.c_str(), flags, mode); } while (fd < 0 && errno == EINTR);
    if (fd < 0) return fail<int>();
    return Result<int>::ok(fd);
}

Result<void> PosixIoEnv::close_file(int fd) {
    // On Linux an EINTR from close() still closes the fd, so it must not be retried.
    if (::close(fd) != 0 && errno != EINTR) return fail<void>();
    return Result<void>::ok();
}

Result<size_t> PosixIoEnv::read_file(int fd, uint8_t* buf, size_t len) {
    ssize_t n;
    do { n = ::read(fd, buf, len); } while (n < 0 && errno == EINTR);
    if (n < 0) return fail<size_t>();
    return Result<size_t>::ok(static_cast<size_t>(n));
}

Result<size_t> PosixIoEnv::write_file(int fd, const uint8_t* buf, size_t len) {
    ssize_t n;
    do { n = ::write(fd, buf, len); } while (n < 0 && errno == EINTR);
    if (n < 0) return fail<size_t>();
    return Result<size_t>::ok(static_cast<size_t>(n));
}

Result<size_t> PosixIoEnv::pread_file(int fd, uint8_t* buf, size_t len, off_t offset) {
    ssize_t n;
    do { n = ::pread(fd, buf, len, offset); } while (n < 0 && errno == EINTR);
    if (n < 0) return fail<size_t>();
    return Result<size_t>::ok(static_cast<size_t>(n));
}

Result<size_t> PosixIoEnv::pwrite_file(int fd, const uint8_t* buf, size_t len, off_t offset) {
    ssize_t n;
    do { n = ::pwrite(fd, buf, len, offset); } while (n < 0 && errno == EINTR);
    if (n < 0) return fail<size_t>();
    return Result<size_t>::ok(static_cast<size_t>(n));
}

Result<void> PosixIoEnv::truncate_file(int fd, uint64_t size) {
    int rc;
    do { rc = ::ftruncate(fd, static_cast<off_t>(size)); } while (rc < 0 && errno == EINTR);
    if (rc < 0) return fail<void>();
    return Result<void>::ok();
}

// Portable durable sync (DR-009): macOS fsync() does not flush the drive cache,
// F_FULLFSYNC does; Linux fdatasync() is sufficient for file contents.
Result<void> PosixIoEnv::sync_file(int fd) {
    if (mode_ == SyncMode::None) {
        if (::fcntl(fd, F_GETFD) < 0) return fail<void>();  // still reject a bad fd
        return Result<void>::ok();
    }
    int rc;
#if defined(__APPLE__)
    if (mode_ == SyncMode::Full) {
        do { rc = ::fcntl(fd, F_FULLFSYNC); } while (rc < 0 && errno == EINTR);
        if (rc == 0) return Result<void>::ok();
        if (errno == EBADF) return fail<void>();
        // Some filesystems do not support F_FULLFSYNC: fall back to fsync.
    }
    do { rc = ::fsync(fd); } while (rc < 0 && errno == EINTR);
#elif defined(__linux__)
    if (mode_ == SyncMode::Full) {
        do { rc = ::fdatasync(fd); } while (rc < 0 && errno == EINTR);
    } else {
        do { rc = ::fsync(fd); } while (rc < 0 && errno == EINTR);
    }
#else
    do { rc = ::fsync(fd); } while (rc < 0 && errno == EINTR);
#endif
    if (rc < 0) return fail<void>();
    return Result<void>::ok();
}

Result<void> PosixIoEnv::rename_file(const std::string& from, const std::string& to) {
    if (::rename(from.c_str(), to.c_str()) != 0) return fail<void>();
    return Result<void>::ok();
}

Result<void> PosixIoEnv::unlink_file(const std::string& path) {
    if (::unlink(path.c_str()) != 0) return fail<void>();
    return Result<void>::ok();
}

Result<void> PosixIoEnv::make_dir(const std::string& path, mode_t mode) {
    if (::mkdir(path.c_str(), mode) != 0) return fail<void>();
    return Result<void>::ok();
}

Result<void> PosixIoEnv::sync_dir(const std::string& path) {
    int flags = O_RDONLY;
#ifdef O_DIRECTORY
    flags |= O_DIRECTORY;
#endif
    auto fd = open_file(path, flags);
    if (fd.is_err()) return Result<void>::err(fd.error());
    int rc;
    if (mode_ == SyncMode::None) {
        rc = 0;
    } else {
        do { rc = ::fsync(fd.value()); } while (rc < 0 && errno == EINTR);
    }
    const int saved = errno;
    close_file(fd.value());
    if (rc < 0) { errno = saved; return fail<void>(); }
    return Result<void>::ok();
}

Result<std::vector<std::string>> PosixIoEnv::list_dir(const std::string& path) {
    using R = Result<std::vector<std::string>>;
    DIR* d = ::opendir(path.c_str());
    if (!d) return fail<std::vector<std::string>>();
    std::vector<std::string> names;
    while (dirent* e = ::readdir(d)) {
        std::string n = e->d_name;
        if (n != "." && n != "..") names.push_back(std::move(n));
    }
    ::closedir(d);
    return R::ok(std::move(names));
}

Result<uint64_t> PosixIoEnv::file_size(const std::string& path) {
    struct stat st;
    if (::stat(path.c_str(), &st) != 0) return fail<uint64_t>();
    return Result<uint64_t>::ok(static_cast<uint64_t>(st.st_size));
}

}  // namespace minifs
