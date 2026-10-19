#pragma once
// Small socket helpers shared by client and server.
#include <string>

namespace minifs {

// Splits "host:port" / "[v6]:port". False if malformed.
bool split_host_port(const std::string& address, std::string* host, std::string* port);
// "ip:port" of a connected socket's peer, or "unknown".
std::string peer_address_of(int fd);
// Applies TCP_NODELAY and SO_KEEPALIVE.
void tune_tcp_socket(int fd);
// "ip:port" for a socket address.
std::string format_address(const void* sockaddr_ptr, unsigned len);

}  // namespace minifs
