#pragma once
// Client-side connection establishment.
#include <memory>
#include <string>

#include "minifs/transport.h"

namespace minifs {

// Connects to a Unix domain socket.
Result<std::unique_ptr<Connection>> connect_unix(const std::string& path);

// Opens a TCP socket to host:port (hostname or IP literal), trying every resolved address,
// giving up after `timeout_ms` per address (0 = wait as long as the OS does). On success
// returns a connected, non-blocking descriptor the caller owns.
Result<int> connect_tcp_fd(const std::string& host, const std::string& port, int timeout_ms);

// Plain (unencrypted, unauthenticated) TCP.
Result<std::unique_ptr<Connection>> connect_tcp(const std::string& host, const std::string& port, int timeout_ms = 10000);

}  // namespace minifs
