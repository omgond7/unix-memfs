// MiniFS Server — Entry Point
//
// Usage: fsserver [options] [socket_path]      (default socket: /tmp/minifs.sock)
//   --data-dir DIR           persistent storage directory (default: minifs_data)
//   --memory-only            keep everything in RAM; nothing survives a restart
//   --sync full|fsync|none   durability of each commit (default: full)
//                              full  = F_FULLFSYNC / fdatasync, survives power loss
//                              fsync = fsync(2); on macOS may stay in the drive cache
//                              none  = never flush; survives a process crash only
//   --checkpoint-every N     snapshot after N mutations (default 1000, 0 = never)
//   --checkpoint-seconds S   snapshot after S seconds with pending changes (default 60)
//   -h, --help
//
// Environment: MINIFS_SOCKET sets the default socket path.

#include <cstdlib>
#include <iostream>
#include <string>

#include "minifs/server.h"

namespace {
void usage(std::ostream& out) {
    out << "usage: fsserver [--data-dir DIR | --memory-only] [--sync full|fsync|none]\n"
           "                [--checkpoint-every N] [--checkpoint-seconds S] [socket_path]\n";
}

bool parse_uint(const std::string& s, uint64_t* out) {
    if (s.empty() || s.find_first_not_of("0123456789") != std::string::npos) return false;
    *out = std::strtoull(s.c_str(), nullptr, 10);
    return true;
}
}  // namespace

int main(int argc, char* argv[]) {
    std::string socket_path = "/tmp/minifs.sock";
    if (const char* env = std::getenv("MINIFS_SOCKET")) socket_path = env;

    minifs::StorageConfig storage;
    minifs::SyncMode sync = minifs::SyncMode::Full;
    bool persist = true;
    bool have_socket_arg = false;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto need_value = [&](const char* name) -> const char* {
            if (i + 1 >= argc) {
                std::cerr << "fsserver: " << name << " needs a value\n";
                usage(std::cerr);
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "-h" || a == "--help") {
            usage(std::cout);
            return 0;
        } else if (a == "--memory-only") {
            persist = false;
        } else if (a == "--data-dir") {
            storage.dir = need_value("--data-dir");
        } else if (a == "--sync") {
            const std::string v = need_value("--sync");
            if (v == "full") sync = minifs::SyncMode::Full;
            else if (v == "fsync") sync = minifs::SyncMode::Fsync;
            else if (v == "none") sync = minifs::SyncMode::None;
            else { std::cerr << "fsserver: --sync must be full, fsync or none\n"; return 2; }
        } else if (a == "--checkpoint-every") {
            if (!parse_uint(need_value("--checkpoint-every"), &storage.checkpoint_every_mutations)) {
                std::cerr << "fsserver: --checkpoint-every needs a non-negative integer\n";
                return 2;
            }
        } else if (a == "--checkpoint-seconds") {
            uint64_t secs;
            if (!parse_uint(need_value("--checkpoint-seconds"), &secs)) {
                std::cerr << "fsserver: --checkpoint-seconds needs a non-negative integer\n";
                return 2;
            }
            storage.checkpoint_every_seconds = static_cast<double>(secs);
        } else if (!a.empty() && a[0] == '-') {
            std::cerr << "fsserver: unknown option " << a << "\n";
            usage(std::cerr);
            return 2;
        } else if (!have_socket_arg) {
            socket_path = a;
            have_socket_arg = true;
        } else {
            usage(std::cerr);
            return 2;
        }
    }

    minifs::Server server;

    if (persist) {
        auto p = server.enable_persistence(storage, nullptr, sync);
        if (p.is_err()) {
            // Refuse to start rather than serve a filesystem that is missing data.
            std::cerr << "fsserver: cannot recover " << storage.dir << ": "
                      << minifs::error_to_string(p.error());
            if (!server.persistence_detail().empty()) std::cerr << " (" << server.persistence_detail() << ")";
            std::cerr << "\nfsserver: refusing to start; fix or move the data directory\n";
            return 1;
        }
        const minifs::RecoveryReport& r = server.recovery_report();
        std::cout << "fsserver: data directory " << storage.dir << ": ";
        if (r.fresh_start) {
            std::cout << "new filesystem\n";
        } else {
            std::cout << "recovered (snapshot " << r.snapshot_seq << " + " << r.records_replayed
                      << " log records, last sequence " << r.last_seq << ")\n";
        }
        for (const std::string& w : r.warnings) std::cout << "fsserver: warning: " << w << "\n";
        if (sync == minifs::SyncMode::None) {
            std::cout << "fsserver: warning: --sync none; data is lost on power failure\n";
        }
    } else {
        std::cout << "fsserver: memory-only mode, nothing will be saved\n";
    }

    auto r = server.listen(socket_path);
    if (r.is_err()) {
        std::cerr << "fsserver: cannot listen on " << socket_path << ": "
                  << minifs::error_to_string(r.error()) << "\n";
        return 1;
    }
    minifs::Server::install_signal_handlers();
    std::cout << "fsserver: listening on " << socket_path << std::endl;

    server.accept_loop();
    std::cout << "fsserver: shut down" << std::endl;
    return 0;
}
