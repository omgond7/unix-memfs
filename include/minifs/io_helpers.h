#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

#include "minifs/error_codes.h"

namespace minifs {

// Ignores SIGPIPE process-wide so writes to a closed peer fail with EPIPE
// (reported as ERR_IO_ERROR) instead of killing the process.
void ignore_sigpipe();

// Reads exactly `len` bytes, retrying on short reads, EINTR and EAGAIN.
// Any failure, including EOF, is ERR_IO_ERROR. If `eof` is non-null it is set
// to true only when the peer closed before a single byte of this call arrived.
Result<void> read_exact(int fd, uint8_t* buf, size_t len, bool* eof = nullptr);

// Writes exactly `len` bytes, retrying on short writes, EINTR and EAGAIN.
Result<void> write_all(int fd, const uint8_t* buf, size_t len);

// Reads one length-prefixed frame and returns its body (everything after the
// u32 length). ERR_FRAME_TOO_LARGE if the length exceeds MAX_FRAME_SIZE (the
// body is NOT consumed, so the stream must be closed), ERR_IO_ERROR otherwise.
Result<std::vector<uint8_t>> read_frame(int fd, bool* eof = nullptr);

// Writes [u32 length][body]. ERR_FRAME_TOO_LARGE if body exceeds MAX_FRAME_SIZE.
Result<void> write_frame(int fd, const std::vector<uint8_t>& body);

}  // namespace minifs
