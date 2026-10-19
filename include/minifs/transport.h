#pragma once
// Transport abstraction (MFS-070): the server's accept loop and the protocol loop work
// against these interfaces, so Unix sockets, plain TCP and TLS are interchangeable.
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "minifs/error_codes.h"

namespace minifs {

// Why a read_frame() ended.
enum class ReadStatus {
    Ok,
    Eof,           // the peer closed cleanly between frames
    IdleTimeout,   // no byte arrived within idle_ms
    FrameTimeout,  // a frame started but did not finish within frame_ms
    TooLarge,      // the length prefix exceeds MAX_FRAME_SIZE (stream no longer trustworthy)
    Error,         // I/O error, reset, or truncated frame
};

// Deadlines in milliseconds; 0 means "no limit" except where noted.
struct Timeouts {
    int idle_ms = 0;          // waiting for the first byte of the next frame
    int frame_ms = 30000;     // from a frame's first byte to its last
    int write_ms = 30000;     // sending one frame (a peer that never reads must not hold a thread)
    int handshake_ms = 10000; // TLS handshake, and waiting for the protocol HELLO
};

class Connection {
public:
    virtual ~Connection() = default;

    // Transport-level handshake (TLS). Blocks for at most timeouts.handshake_ms.
    virtual Result<void> handshake() { return Result<void>::ok(); }

    // Reads one length-prefixed frame and returns its body (everything after the u32
    // length). ERR_TIMEOUT on a timeout, ERR_FRAME_TOO_LARGE for an oversized prefix,
    // ERR_IO_ERROR otherwise.
    virtual Result<std::vector<uint8_t>> read_frame(ReadStatus* status = nullptr) = 0;
    virtual Result<void> write_frame(const std::vector<uint8_t>& body) = 0;

    virtual std::string peer_info() const = 0;   // "ip:port", or "unix" for local sockets
    // Authenticated identity of the peer (client certificate CN) once handshake() succeeded;
    // empty when the transport does not authenticate.
    virtual std::string identity() const { return {}; }
    // Human-readable reason for the last failure (e.g. the TLS alert), for logs only.
    virtual std::string detail() const { return {}; }

    virtual void set_timeouts(const Timeouts& t) = 0;
    // Wakes a thread blocked in read_frame/write_frame/handshake (safe from any thread).
    virtual void interrupt() = 0;
    // Releases the descriptor. Not thread-safe against concurrent use of the connection.
    virtual void close() = 0;
};

class Transport {
public:
    virtual ~Transport() = default;

    // Binds and listens. `address` is a socket path (unix) or "host:port" (tcp, tls).
    virtual Result<void> listen(const std::string& address) = 0;
    // Blocks until a client arrives. ok(nullptr) means shutdown() woke the call; an error
    // is a failed accept (e.g. out of descriptors) after which accepting may continue.
    virtual Result<std::unique_ptr<Connection>> accept() = 0;
    // Thread-safe, idempotent, usable before accept(): makes accept() return ok(nullptr).
    virtual void shutdown() = 0;
    // Stops listening and releases the address (unlinks a unix socket file). Idempotent.
    virtual void close() = 0;
    // Write end of a self-pipe that wakes accept(): async-signal-safe to write(2) to.
    virtual int wake_fd() const = 0;
    virtual std::string name() const = 0;           // "unix", "tcp", "tls"
    virtual std::string local_address() const = 0;  // as bound (port 0 resolved)
};

}  // namespace minifs
