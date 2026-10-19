// MiniFS Server - Entry Point
//
// Usage: fsserver [options] [socket_path]      (default socket: /tmp/minifs.sock)
//
// Transport (how clients reach the server):
//   --transport uds|tcp|tls    unix socket (default), plain TCP, or TLS with client certificates
//   --bind HOST                tcp/tls: address to listen on (default 127.0.0.1)
//   --port N                   tcp/tls: port (default 9090)
//   TLS:
//   --cert FILE --key FILE     server certificate chain and private key (PEM)
//   --client-ca FILE           CA that must have signed client certificates (mutual TLS)
//   --allow-anonymous-clients  accept clients WITHOUT a certificate (encryption only; insecure)
//
// Limits:
//   --max-connections N        clients served at once (default 64, 0 = unlimited)
//   --idle-timeout SECONDS     drop clients silent this long (default 300 for tcp/tls, 0 = never for uds)
//   --handshake-timeout SECONDS  time allowed for TLS and for the first protocol message (default 10)
//
// Storage:
//   --data-dir DIR             persistent storage directory (default: minifs_data)
//   --memory-only              keep everything in RAM; nothing survives a restart
//   --sync full|fsync|none     durability of each commit (default: full)
//                                full  = F_FULLFSYNC / fdatasync, survives power loss
//                                fsync = fsync(2); on macOS may stay in the drive cache
//                                none  = never flush; survives a process crash only
//   --checkpoint-every N       snapshot after N mutations (default 1000, 0 = never)
//   --checkpoint-seconds S     snapshot after S seconds with pending changes (default 60)
//
//   --log-level L              debug|info|warn|error|off (default: info; env MINIFS_LOG_LEVEL)
//   -h, --help
//
// Every option also accepts --name=value. Environment: MINIFS_SOCKET sets the default socket path.

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "minifs/log.h"
#include "minifs/server.h"
#include "minifs/socket_transport.h"
#include "minifs/tls_transport.h"

namespace {
void usage(std::ostream& out) {
    out << "usage: fsserver [--transport uds|tcp|tls] [--bind HOST] [--port N]\n"
           "                [--cert F --key F --client-ca F | --allow-anonymous-clients]\n"
           "                [--max-connections N] [--idle-timeout S] [--handshake-timeout S]\n"
           "                [--data-dir DIR | --memory-only] [--sync full|fsync|none]\n"
           "                [--checkpoint-every N] [--checkpoint-seconds S] [--log-level L] [socket_path]\n";
}

bool parse_uint(const std::string& s, uint64_t* out) {
    if (s.empty() || s.size() > 18 || s.find_first_not_of("0123456789") != std::string::npos) return false;
    *out = std::strtoull(s.c_str(), nullptr, 10);
    return true;
}

bool is_loopback(const std::string& host) {
    return host == "127.0.0.1" || host == "::1" || host == "localhost" || host.rfind("127.", 0) == 0;
}
}  // namespace

int main(int argc, char* argv[]) {
    std::string socket_path = "/tmp/minifs.sock";
    if (const char* env = std::getenv("MINIFS_SOCKET")) socket_path = env;

    minifs::StorageConfig storage;
    minifs::SyncMode sync = minifs::SyncMode::Full;
    bool persist = true;
    bool have_socket_arg = false;

    std::string transport = "uds", bind_host = "127.0.0.1";
    uint64_t port = 9090;
    minifs::TlsServerConfig tls;
    bool anonymous = false;
    minifs::ServerOptions options;
    bool idle_set = false;
    uint64_t idle_seconds = 0;

    minifs::Logger::instance().set_level(minifs::LogLevel::Info);   // servers narrate; libraries stay quiet
    minifs::Logger::instance().init_from_env();

    // Normalise "--name=value" into two arguments.
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        const size_t eq = a.find('=');
        if (a.rfind("--", 0) == 0 && eq != std::string::npos) {
            args.push_back(a.substr(0, eq));
            args.push_back(a.substr(eq + 1));
        } else {
            args.push_back(a);
        }
    }

    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        auto value = [&](const char* name) -> std::string {
            if (i + 1 >= args.size()) {
                std::cerr << "fsserver: " << name << " needs a value\n";
                usage(std::cerr);
                std::exit(2);
            }
            return args[++i];
        };
        auto number = [&](const char* name) -> uint64_t {
            uint64_t v;
            if (!parse_uint(value(name), &v)) {
                std::cerr << "fsserver: " << name << " needs a non-negative integer\n";
                std::exit(2);
            }
            return v;
        };
        if (a == "-h" || a == "--help") { usage(std::cout); return 0; }
        else if (a == "--memory-only") persist = false;
        else if (a == "--data-dir") storage.dir = value("--data-dir");
        else if (a == "--sync") {
            const std::string v = value("--sync");
            if (v == "full") sync = minifs::SyncMode::Full;
            else if (v == "fsync") sync = minifs::SyncMode::Fsync;
            else if (v == "none") sync = minifs::SyncMode::None;
            else { std::cerr << "fsserver: --sync must be full, fsync or none\n"; return 2; }
        }
        else if (a == "--checkpoint-every") storage.checkpoint_every_mutations = number("--checkpoint-every");
        else if (a == "--checkpoint-seconds") storage.checkpoint_every_seconds = static_cast<double>(number("--checkpoint-seconds"));
        else if (a == "--log-level") {
            minifs::LogLevel l;
            if (!minifs::parse_log_level(value("--log-level"), &l)) {
                std::cerr << "fsserver: --log-level must be debug, info, warn, error or off\n";
                return 2;
            }
            minifs::Logger::instance().set_level(l);
        }
        else if (a == "--transport") {
            transport = value("--transport");
            if (transport != "uds" && transport != "tcp" && transport != "tls") {
                std::cerr << "fsserver: --transport must be uds, tcp or tls\n";
                return 2;
            }
        }
        else if (a == "--bind") bind_host = value("--bind");
        else if (a == "--port") {
            port = number("--port");
            if (port > 65535) { std::cerr << "fsserver: --port must be 0-65535\n"; return 2; }
        }
        else if (a == "--cert") tls.cert_path = value("--cert");
        else if (a == "--key") tls.key_path = value("--key");
        else if (a == "--client-ca") tls.client_ca_path = value("--client-ca");
        else if (a == "--allow-anonymous-clients") anonymous = true;
        else if (a == "--max-connections") options.max_connections = number("--max-connections");
        else if (a == "--idle-timeout") { idle_seconds = number("--idle-timeout"); idle_set = true; }
        else if (a == "--handshake-timeout") options.timeouts.handshake_ms = static_cast<int>(number("--handshake-timeout") * 1000);
        else if (!a.empty() && a[0] == '-') {
            std::cerr << "fsserver: unknown option " << a << "\n";
            usage(std::cerr);
            return 2;
        } else if (!have_socket_arg) { socket_path = a; have_socket_arg = true; }
        else { usage(std::cerr); return 2; }
    }
    options.timeouts.idle_ms = static_cast<int>((idle_set ? idle_seconds : (transport == "uds" ? 0 : 300)) * 1000);

    // --- Build the transport first: a bad certificate must stop startup before anything else ---
    std::unique_ptr<minifs::Transport> tr;
    std::string address;
    if (transport == "uds") {
        tr = std::make_unique<minifs::UdsTransport>();
        address = socket_path;
    } else {
        address = bind_host.find(':') != std::string::npos ? "[" + bind_host + "]:" + std::to_string(port)
                                                           : bind_host + ":" + std::to_string(port);
        if (transport == "tcp") {
            tr = std::make_unique<minifs::TcpTransport>();
            minifs::log_warn("plain TCP: traffic is NOT encrypted and clients are NOT authenticated; use --transport tls "
                             "outside a trusted network");
            if (!is_loopback(bind_host)) {
                minifs::log_warn("listening on a non-loopback address without encryption or authentication",
                                 {{"bind", bind_host}});
            }
        } else {
            tls.require_client_cert = !anonymous;
            if (anonymous) {
                minifs::log_warn("--allow-anonymous-clients: any client can connect and read/write the filesystem");
            }
            std::string detail;
            auto t = minifs::TlsTransport::create(tls, &detail);
            if (t.is_err()) {
                minifs::log_error("cannot set up TLS", {{"reason", detail}});
                return 1;
            }
            tr = t.take_value();
        }
    }

    minifs::Server server;
    server.set_options(options);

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

    auto r = server.listen_on(std::move(tr), address);
    if (r.is_err()) {
        minifs::log_error("cannot listen", {{"address", address}, {"error", minifs::error_to_string(r.error())}});
        return 1;
    }
    minifs::Server::install_signal_handlers();
    server.accept_loop();
    return 0;
}
