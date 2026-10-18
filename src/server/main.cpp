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
//   --log-level L            debug|info|warn|error|off (default: info; env MINIFS_LOG_LEVEL)
//   -h, --help
//
// Environment: MINIFS_SOCKET sets the default socket path.

#include <cstdlib>
#include <iostream>
#include <string>

#include "minifs/log.h"
#include "minifs/server.h"

namespace {
void usage(std::ostream& out) {
    out << "usage: fsserver [--data-dir DIR | --memory-only] [--sync full|fsync|none]\n"
           "                [--checkpoint-every N] [--checkpoint-seconds S] [--log-level L] [socket_path]\n";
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
    minifs::Logger::instance().set_level(minifs::LogLevel::Info);   // servers narrate; libraries stay quiet
    minifs::Logger::instance().init_from_env();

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
        } else if (a == "--log-level") {
            minifs::LogLevel l;
            if (!minifs::parse_log_level(need_value("--log-level"), &l)) {
                std::cerr << "fsserver: --log-level must be debug, info, warn, error or off\n";
                return 2;
            }
            minifs::Logger::instance().set_level(l);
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
            minifs::log_error("cannot recover the data directory",
                              {{"data_dir", storage.dir}, {"error", minifs::error_to_string(p.error())},
                               {"detail", server.persistence_detail()}});
            minifs::log_error("refusing to start; fix or move the data directory");
            return 1;
        }
        if (sync == minifs::SyncMode::None) {
            minifs::log_warn("--sync none: committed data is lost if the machine loses power");
        }
    } else {
        minifs::log_warn("memory-only mode: nothing will be saved");
    }

    auto r = server.listen(socket_path);
    if (r.is_err()) {
        minifs::log_error("cannot listen", {{"socket", socket_path}, {"error", minifs::error_to_string(r.error())}});
        return 1;
    }
    minifs::Server::install_signal_handlers();
    server.accept_loop();
    return 0;
}
