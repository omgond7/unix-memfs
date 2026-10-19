#include "minifs/net_util.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include <cstdint>

namespace minifs {

namespace {
std::string format_sockaddr(const sockaddr* sa, socklen_t len) {
    char host[INET6_ADDRSTRLEN] = {};
    uint16_t port = 0;
    if (sa->sa_family == AF_INET && len >= sizeof(sockaddr_in)) {
        const auto* in = reinterpret_cast<const sockaddr_in*>(sa);
        ::inet_ntop(AF_INET, &in->sin_addr, host, sizeof(host));
        port = ntohs(in->sin_port);
        return std::string(host) + ":" + std::to_string(port);
    }
    if (sa->sa_family == AF_INET6 && len >= sizeof(sockaddr_in6)) {
        const auto* in6 = reinterpret_cast<const sockaddr_in6*>(sa);
        ::inet_ntop(AF_INET6, &in6->sin6_addr, host, sizeof(host));
        port = ntohs(in6->sin6_port);
        return "[" + std::string(host) + "]:" + std::to_string(port);
    }
    return "unknown";
}
}  // namespace

std::string format_address(const void* sockaddr_ptr, unsigned len) {
    return format_sockaddr(static_cast<const sockaddr*>(sockaddr_ptr), static_cast<socklen_t>(len));
}

bool split_host_port(const std::string& address, std::string* host, std::string* port) {
    if (address.empty()) return false;
    size_t colon;
    if (address[0] == '[') {
        const size_t close = address.find(']');
        if (close == std::string::npos || close + 1 >= address.size() || address[close + 1] != ':') return false;
        *host = address.substr(1, close - 1);
        colon = close + 1;
    } else {
        colon = address.rfind(':');
        if (colon == std::string::npos) return false;
        *host = address.substr(0, colon);
    }
    *port = address.substr(colon + 1);
    if (port->empty() || port->size() > 5 || port->find_first_not_of("0123456789") != std::string::npos) return false;
    return std::stoul(*port) <= 65535;
}

std::string peer_address_of(int fd) {
    sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    if (::getpeername(fd, reinterpret_cast<sockaddr*>(&ss), &len) != 0) return "unknown";
    return format_sockaddr(reinterpret_cast<sockaddr*>(&ss), len);
}

void tune_tcp_socket(int fd) {
    const int on = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
    ::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
}

}  // namespace minifs
