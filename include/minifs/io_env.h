#pragma once
// All persistence goes through IoEnv: a thin interface over raw POSIX file
// operations (DR-006). Production uses PosixIoEnv; tests wrap it in FaultIoEnv
// to inject failures and simulate crashes.
#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "minifs/error_codes.h"

namespace minifs {

class IoEnv {
public:
    virtual ~IoEnv() = default;

    // `flags` are the usual O_* flags from <fcntl.h>. Missing file: ERR_NOT_FOUND.
    virtual Result<int> open_file(const std::string& path, int flags, mode_t mode = 0644) = 0;
    virtual Result<void> close_file(int fd) = 0;
    // Single read/write calls; may transfer fewer bytes than requested.
    virtual Result<size_t> read_file(int fd, uint8_t* buf, size_t len) = 0;  // 0 = EOF
    virtual Result<size_t> write_file(int fd, const uint8_t* buf, size_t len) = 0;
    virtual Result<size_t> pread_file(int fd, uint8_t* buf, size_t len, off_t offset) = 0;
    virtual Result<size_t> pwrite_file(int fd, const uint8_t* buf, size_t len, off_t offset) = 0;
    virtual Result<void> truncate_file(int fd, uint64_t size) = 0;
    // Flushes file data to stable storage (F_FULLFSYNC on macOS, fdatasync on Linux).
    virtual Result<void> sync_file(int fd) = 0;
    virtual Result<void> rename_file(const std::string& from, const std::string& to) = 0;
    virtual Result<void> unlink_file(const std::string& path) = 0;
    // Existing directory: ERR_ALREADY_EXISTS.
    virtual Result<void> make_dir(const std::string& path, mode_t mode = 0755) = 0;
    // Flushes directory metadata so creations/renames/unlinks in it are durable.
    virtual Result<void> sync_dir(const std::string& path) = 0;
    // Entry names, without "." and "..", in unspecified order.
    virtual Result<std::vector<std::string>> list_dir(const std::string& path) = 0;
    virtual Result<uint64_t> file_size(const std::string& path) = 0;

    // Loops over the single-call primitives, so an implementation that overrides
    // only those (like FaultIoEnv) sees every byte. A read/write returning 0 where
    // progress is required is an error rather than an infinite loop.
    virtual Result<void> read_exact(int fd, uint8_t* buf, size_t len);
    virtual Result<void> write_all(int fd, const uint8_t* buf, size_t len);
    virtual Result<void> pwrite_all(int fd, const uint8_t* buf, size_t len, off_t offset);
    virtual Result<void> pread_exact(int fd, uint8_t* buf, size_t len, off_t offset);

    // Opens, reads to EOF and closes.
    Result<std::vector<uint8_t>> read_whole_file(const std::string& path);
};

// How hard sync_file() works. Full is the only mode that survives power loss.
enum class SyncMode {
    Full,   // F_FULLFSYNC (macOS) / fdatasync (Linux)  - the default
    Fsync,  // plain fsync: cheaper, but on macOS may leave data in the drive cache
    None,   // no flush at all: for tests and benchmarks, NOT crash-safe on power loss
};

class PosixIoEnv : public IoEnv {
public:
    explicit PosixIoEnv(SyncMode mode = SyncMode::Full) : mode_(mode) {}

    Result<int> open_file(const std::string& path, int flags, mode_t mode = 0644) override;
    Result<void> close_file(int fd) override;
    Result<size_t> read_file(int fd, uint8_t* buf, size_t len) override;
    Result<size_t> write_file(int fd, const uint8_t* buf, size_t len) override;
    Result<size_t> pread_file(int fd, uint8_t* buf, size_t len, off_t offset) override;
    Result<size_t> pwrite_file(int fd, const uint8_t* buf, size_t len, off_t offset) override;
    Result<void> truncate_file(int fd, uint64_t size) override;
    Result<void> sync_file(int fd) override;
    Result<void> rename_file(const std::string& from, const std::string& to) override;
    Result<void> unlink_file(const std::string& path) override;
    Result<void> make_dir(const std::string& path, mode_t mode = 0755) override;
    Result<void> sync_dir(const std::string& path) override;
    Result<std::vector<std::string>> list_dir(const std::string& path) override;
    Result<uint64_t> file_size(const std::string& path) override;

    SyncMode sync_mode() const { return mode_; }

private:
    SyncMode mode_;
};

}  // namespace minifs
