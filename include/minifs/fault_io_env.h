#pragma once
// FaultIoEnv wraps another IoEnv and injects failures deterministically, to
// test crash recovery without killing processes. Counters start at zero and
// every fault is addressed by "the Nth call", so a test fully controls where
// the failure lands.
//
// A "crash" models the process dying: from that point every operation fails with
// ERR_IO_ERROR and touches nothing (close_file still passes through so tests do
// not leak descriptors). Bytes already handed to the wrapped env stay on disk,
// as they would in the OS page cache after a process crash. (Power-loss data
// loss in the page cache is not modelled.)
#include <cstdint>
#include <random>
#include <vector>

#include "minifs/io_env.h"

namespace minifs {

class FaultIoEnv : public IoEnv {
public:
    explicit FaultIoEnv(IoEnv& inner) : inner_(inner) {}

    // --- Fault configuration (n is 1-based and counts calls since construction
    // or since clear_faults()/reset_counters()) ---

    // The nth write_file/pwrite_file call fails with ERR_IO_ERROR; nothing is written.
    void fail_write_number(uint64_t n) { fail_write_at_ = write_calls_ + n; }
    // The nth write call writes only `keep_bytes` of its data, then the env crashes.
    void tear_write_number(uint64_t n, size_t keep_bytes) {
        tear_write_at_ = write_calls_ + n;
        tear_keep_ = keep_bytes;
    }
    void fail_sync_number(uint64_t n) { fail_sync_at_ = sync_calls_ + n; }
    void fail_rename_number(uint64_t n) { fail_rename_at_ = rename_calls_ + n; }
    void fail_truncate_number(uint64_t n) { fail_truncate_at_ = truncate_calls_ + n; }
    // Disk full: only `bytes` more bytes can be written. The write that crosses
    // the limit is short (what fits is written); later writes fail.
    void set_disk_capacity(uint64_t bytes) { capacity_ = bytes_written_ + bytes; has_capacity_ = true; }
    // The nth mutating operation (write, sync, rename, unlink, mkdir, truncate,
    // sync_dir, or open for writing) does not execute: the env crashes just before it.
    void crash_at_operation(uint64_t n) { crash_at_op_ = mutating_ops_ + n; }
    // Like crash_at_operation, but if that operation is a write, `keep_bytes` of it
    // are written first (a torn write).
    void crash_at_operation_torn(uint64_t n, size_t keep_bytes) {
        crash_at_operation(n);
        crash_tear_keep_ = keep_bytes;
        crash_tear_ = true;
    }
    void crash_now() { crashed_ = true; }
    // Each write fails with probability 1/one_in, from a seeded generator.
    void set_random_write_failures(uint64_t seed, uint32_t one_in) {
        rng_.seed(seed);
        random_one_in_ = one_in;
    }
    void clear_faults();
    // Zeroes the counters (faults already configured are kept relative to new counts).
    void reset_counters();

    // --- Observation ---
    bool crashed() const { return crashed_; }
    uint64_t write_calls() const { return write_calls_; }
    uint64_t sync_calls() const { return sync_calls_; }
    uint64_t rename_calls() const { return rename_calls_; }
    uint64_t mutating_ops() const { return mutating_ops_; }
    uint64_t bytes_written() const { return bytes_written_; }
    // Every byte successfully passed to the wrapped env, in order, when tracking is on.
    void track_data(bool on) { track_ = on; }
    const std::vector<uint8_t>& written_data() const { return written_; }

    // --- IoEnv ---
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

private:
    // Counts a mutating operation; false if the env is (or just became) crashed.
    bool begin_mutation();
    template <typename WriteFn>
    Result<size_t> do_write(const uint8_t* buf, size_t len, WriteFn inner_write);

    IoEnv& inner_;
    bool crashed_ = false;

    uint64_t write_calls_ = 0, sync_calls_ = 0, rename_calls_ = 0, truncate_calls_ = 0;
    uint64_t mutating_ops_ = 0, bytes_written_ = 0;
    uint64_t fail_write_at_ = 0, tear_write_at_ = 0, fail_sync_at_ = 0, fail_rename_at_ = 0;
    uint64_t fail_truncate_at_ = 0, crash_at_op_ = 0;
    size_t tear_keep_ = 0, crash_tear_keep_ = 0;
    bool crash_tear_ = false;
    bool has_capacity_ = false;
    uint64_t capacity_ = 0;
    std::mt19937_64 rng_;
    uint32_t random_one_in_ = 0;
    bool track_ = false;
    std::vector<uint8_t> written_;
};

}  // namespace minifs
