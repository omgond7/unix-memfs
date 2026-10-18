// MiniFS Server — Entry Point
// Usage: fsserver [socket_path]   (default: /tmp/minifs.sock)

#include <cstdlib>
#include <iostream>
#include <string>

#include "minifs/server.h"

int main(int argc, char* argv[]) {
    std::string path = "/tmp/minifs.sock";
    if (const char* env = std::getenv("MINIFS_SOCKET")) path = env;
    if (argc > 2) {
        std::cerr << "usage: fsserver [socket_path]\n";
        return 2;
    }
    if (argc == 2) path = argv[1];

    minifs::Server server;
    auto r = server.listen(path);
    if (r.is_err()) {
        std::cerr << "fsserver: cannot listen on " << path << ": "
                  << minifs::error_to_string(r.error()) << "\n";
        return 1;
    }
    minifs::Server::install_signal_handlers();
    std::cout << "fsserver: listening on " << path << std::endl;

    server.accept_loop();
    std::cout << "fsserver: shut down" << std::endl;
    return 0;
}
