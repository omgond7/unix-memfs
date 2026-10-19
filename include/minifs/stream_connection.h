#pragma once
// Shared implementation of Connection over a stream socket: length-prefixed framing with
// deadlines. Concrete classes provide the byte transport (plain sockets, TLS).
#include <atomic>
#include <cstdint>
#include <string>

#include "minifs/transport.h"

namespace minifs {

int64_t monotonic_ms();

enum class IoResult { Ok, Eof, Timeout, Error };

class StreamConnection : public Connection {
public:
    // The socket is switched to non-blocking mode: every wait goes through poll() with a
    // deadline. If `owns_fd`, close() closes it.
    StreamConnection(int fd, bool owns_fd, std::string peer);
    ~StreamConnection() override;

    Result<std::vector<uint8_t>> read_frame(ReadStatus* status = nullptr) override;
    Result<void> write_frame(const std::vector<uint8_t>& body) override;
    std::string peer_info() const override { return peer_; }
    std::string detail() const override { return detail_; }
    void set_timeouts(const Timeouts& t) override { timeouts_ = t; }
    void interrupt() override;
    void close() override;

    const Timeouts& timeouts() const { return timeouts_; }
    int fd() const { return fd_; }

protected:
    // Reads at least one byte (up to len) or reports Eof/Timeout/Error. deadline is an
    // absolute monotonic_ms() value, or -1 for none.
    virtual IoResult read_some(uint8_t* buf, size_t len, int64_t deadline_ms, size_t* n) = 0;
    // True while reading the rest of a frame whose first byte has arrived: more data is almost
    // certainly already there, so implementations may try to read before polling (saves a
    // system call per request on the hot path).
    bool data_likely_ready_ = false;
    // Writes everything or fails.
    virtual IoResult write_bytes(const uint8_t* buf, size_t len, int64_t deadline_ms) = 0;
    // Called by close() before the descriptor is closed (TLS close_notify, free).
    virtual void on_close() {}

    // poll() the descriptor; Ok = ready, Timeout, or Error.
    IoResult wait_fd(short events, int64_t deadline_ms);

    int fd_;
    bool owns_fd_;
    std::string peer_;
    std::string detail_;
    Timeouts timeouts_;
    std::atomic<bool> closed_{false};
};

// Plain (unencrypted) stream socket: Unix domain or TCP.
class FdConnection : public StreamConnection {
public:
    using StreamConnection::StreamConnection;

protected:
    IoResult read_some(uint8_t* buf, size_t len, int64_t deadline_ms, size_t* n) override;
    IoResult write_bytes(const uint8_t* buf, size_t len, int64_t deadline_ms) override;
};

}  // namespace minifs
