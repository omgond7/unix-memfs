// MiniFS Client - Entry Point
//
// Usage: fsclient [options] [socket_path]      (default socket: /tmp/minifs.sock)
//   --transport uds|tcp|tls    unix socket (default), plain TCP, or TLS
//   --host HOST --port N       tcp/tls server (default 127.0.0.1:9090)
//   TLS:
//   --ca-cert FILE             CA that signed the server's certificate (required; the only CA trusted)
//   --client-cert FILE --client-key FILE   this client's certificate, for servers requiring mutual TLS
//   --server-name NAME         name the server certificate must match (default: --host)
//   --no-verify-hostname       skip the name check (the certificate chain is still verified; insecure)
// Every option also accepts --name=value. Environment: MINIFS_SOCKET sets the default socket path.

#include <unistd.h>

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "minifs/shell.h"

namespace {
void usage(std::ostream& out) {
    out << "usage: fsclient [--transport uds|tcp|tls] [--host H] [--port N]\n"
           "                [--ca-cert F [--client-cert F --client-key F] [--server-name N]] [socket_path]\n";
}
}  // namespace

int main(int argc, char* argv[]) {
    std::string path = "/tmp/minifs.sock";
    if (const char* env = std::getenv("MINIFS_SOCKET")) path = env;
    std::string transport = "uds", host = "127.0.0.1", port = "9090";
    minifs::TlsClientConfig tls;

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
    bool have_path = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        auto value = [&](const char* name) -> std::string {
            if (i + 1 >= args.size()) {
                std::cerr << "fsclient: " << name << " needs a value\n";
                usage(std::cerr);
                std::exit(2);
            }
            return args[++i];
        };
        if (a == "-h" || a == "--help") { usage(std::cout); return 0; }
        else if (a == "--transport") {
            transport = value("--transport");
            if (transport != "uds" && transport != "tcp" && transport != "tls") {
                std::cerr << "fsclient: --transport must be uds, tcp or tls\n";
                return 2;
            }
        }
        else if (a == "--host") host = value("--host");
        else if (a == "--port") port = value("--port");
        else if (a == "--ca-cert") tls.ca_path = value("--ca-cert");
        else if (a == "--client-cert") tls.cert_path = value("--client-cert");
        else if (a == "--client-key") tls.key_path = value("--client-key");
        else if (a == "--server-name") tls.server_name = value("--server-name");
        else if (a == "--no-verify-hostname") tls.verify_hostname = false;
        else if (!a.empty() && a[0] == '-') {
            std::cerr << "fsclient: unknown option " << a << "\n";
            usage(std::cerr);
            return 2;
        } else if (!have_path) { path = a; have_path = true; }
        else { usage(std::cerr); return 2; }
    }

    minifs::Client client;
    minifs::Result<void> c = minifs::Result<void>::ok();
    std::string where;
    if (transport == "uds") {
        c = client.connect(path);
        where = path;
    } else if (transport == "tcp") {
        c = client.connect_tcp(host, port);
        where = host + ":" + port;
    } else {
        c = client.connect_tls(host, port, tls);
        where = host + ":" + port;
    }
    if (c.is_err()) {
        std::cerr << "fsclient: cannot connect to " << where << ": " << minifs::error_to_string(c.error());
        if (!client.detail().empty()) std::cerr << " (" << client.detail() << ")";
        std::cerr << "\n";
        return 1;
    }
    auto h = client.handshake();
    if (h.is_err()) {
        std::cerr << "fsclient: handshake with " << where << " failed: " << minifs::error_to_string(h.error());
        if (!client.detail().empty()) std::cerr << " (" << client.detail() << ")";
        std::cerr << "\n";
        return 1;
    }
    return client.repl(std::cin, std::cout, std::cerr, ::isatty(STDIN_FILENO) != 0);
}
