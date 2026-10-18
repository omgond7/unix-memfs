// MiniFS Client — Entry Point
// Usage: fsclient [socket_path]   (default: /tmp/minifs.sock)

#include <cstdlib>
#include <iostream>
#include <string>

#include <unistd.h>

#include "minifs/shell.h"

int main(int argc, char* argv[]) {
    std::string path = "/tmp/minifs.sock";
    if (const char* env = std::getenv("MINIFS_SOCKET")) path = env;
    if (argc > 2) {
        std::cerr << "usage: fsclient [socket_path]\n";
        return 2;
    }
    if (argc == 2) path = argv[1];

    minifs::Client client;
    auto c = client.connect(path);
    if (c.is_err()) {
        std::cerr << "fsclient: cannot connect to " << path << ": "
                  << minifs::error_to_string(c.error()) << "\n";
        return 1;
    }
    auto h = client.handshake();
    if (h.is_err()) {
        std::cerr << "fsclient: handshake failed: " << minifs::error_to_string(h.error()) << "\n";
        return 1;
    }
    return client.repl(std::cin, std::cout, std::cerr, ::isatty(STDIN_FILENO) != 0);
}
