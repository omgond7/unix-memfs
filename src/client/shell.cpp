#include "minifs/shell.h"

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iostream>

#include "minifs/connect.h"
#include "minifs/io_helpers.h"
#include "minifs/stream_connection.h"

namespace minifs {

// ---------------------------------------------------------------------------
// Tokeniser
// ---------------------------------------------------------------------------

TokenizeResult tokenize(const std::string& line) {
    TokenizeResult res;
    std::string cur;
    bool in_token = false;
    size_t i = 0;
    const size_t n = line.size();

    auto fail = [&](const char* msg) {
        res.ok = false;
        res.tokens.clear();
        res.error = msg;
        return res;
    };

    while (i < n) {
        const char c = line[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            if (in_token) {
                res.tokens.push_back(cur);
                cur.clear();
                in_token = false;
            }
            ++i;
        } else if (c == '\'') {
            in_token = true;
            size_t end = line.find('\'', i + 1);
            if (end == std::string::npos) return fail("unclosed single quote");
            cur.append(line, i + 1, end - i - 1);
            i = end + 1;
        } else if (c == '"') {
            in_token = true;
            ++i;
            bool closed = false;
            while (i < n) {
                if (line[i] == '"') {
                    closed = true;
                    ++i;
                    break;
                }
                if (line[i] == '\\' && i + 1 < n && (line[i + 1] == '\\' || line[i + 1] == '"')) {
                    cur.push_back(line[i + 1]);
                    i += 2;
                } else {
                    cur.push_back(line[i++]);
                }
            }
            if (!closed) return fail("unclosed double quote");
        } else if (c == '\\') {
            if (i + 1 >= n) return fail("trailing backslash");
            in_token = true;
            cur.push_back(line[i + 1]);
            i += 2;
        } else {
            in_token = true;
            cur.push_back(c);
            ++i;
        }
    }
    if (in_token) res.tokens.push_back(cur);
    return res;
}

// ---------------------------------------------------------------------------
// Command parsing
// ---------------------------------------------------------------------------

namespace {
ParsedCommand usage_error(const std::string& usage) {
    ParsedCommand c;
    c.kind = ParsedCommand::Kind::Error;
    c.text = "usage: " + usage;
    return c;
}

template <typename Req>
ParsedCommand make_request(Req r) {
    ParsedCommand c;
    c.kind = ParsedCommand::Kind::Request;
    c.request = Request(std::move(r));
    return c;
}

std::vector<uint8_t> to_bytes(const std::string& s) {
    return std::vector<uint8_t>(s.begin(), s.end());
}
}  // namespace

ParsedCommand parse_command(const std::vector<std::string>& t) {
    ParsedCommand empty;
    if (t.empty()) return empty;
    const std::string& cmd = t[0];
    const size_t argc = t.size() - 1;

    if (cmd == "pwd") {
        if (argc != 0) return usage_error("pwd");
        return make_request(PwdRequest{});
    }
    if (cmd == "ls") {
        if (argc >= 1 && t[1] == "-l") {
            if (argc > 2) return usage_error("ls [-l] [path]");
            return make_request(LsLongRequest{argc == 2 ? t[2] : ""});
        }
        if (argc > 1) return usage_error("ls [-l] [path]");
        return make_request(LsRequest{argc == 1 ? t[1] : ""});
    }
    if (cmd == "cd") {
        if (argc != 1) return usage_error("cd <path>");
        return make_request(CdRequest{t[1]});
    }
    if (cmd == "mkdir") {
        if (argc != 1) return usage_error("mkdir <path>");
        return make_request(MkdirRequest{t[1]});
    }
    if (cmd == "touch") {
        if (argc != 1) return usage_error("touch <path>");
        return make_request(TouchRequest{t[1]});
    }
    if (cmd == "rm") {
        if (argc == 2 && t[1] == "-rf") return make_request(RmRfRequest{t[2]});
        if (argc != 1 || t[1] == "-rf") return usage_error("rm [-rf] <path>");
        return make_request(RmRequest{t[1]});
    }
    if (cmd == "stat") {
        if (argc != 1) return usage_error("stat <path>");
        return make_request(StatRequest{t[1]});
    }
    if (cmd == "write") {
        if (argc != 2) return usage_error("write <path> <data>");
        return make_request(WriteRequest{t[1], to_bytes(t[2])});
    }
    if (cmd == "read") {
        if (argc != 1) return usage_error("read <path>");
        return make_request(ReadRequest{t[1]});
    }
    if (cmd == "append") {
        if (argc != 2) return usage_error("append <path> <data>");
        return make_request(AppendRequest{t[1], to_bytes(t[2])});
    }
    if (cmd == "truncate") {
        if (argc != 1) return usage_error("truncate <path>");
        return make_request(TruncateRequest{t[1]});
    }
    if (cmd == "mv") {
        if (argc != 2) return usage_error("mv <src> <dst>");
        return make_request(MvRequest{t[1], t[2]});
    }
    if (cmd == "stats") {
        if (argc != 0) return usage_error("stats");
        return make_request(StatsRequest{});
    }
    if (cmd == "exit") {
        if (argc != 0) return usage_error("exit");
        ParsedCommand c;
        c.kind = ParsedCommand::Kind::Exit;
        return c;
    }
    if (cmd == "help") {
        if (argc > 1) return usage_error("help [command]");
        ParsedCommand c;
        c.kind = ParsedCommand::Kind::Help;
        c.text = argc == 1 ? t[1] : "";
        return c;
    }

    ParsedCommand c;
    c.kind = ParsedCommand::Kind::Error;
    c.text = "unknown command: " + cmd + " (try 'help')";
    return c;
}

std::string help_text(const std::string& topic) {
    struct Entry { const char* name; const char* usage; const char* desc; };
    static const Entry entries[] = {
        {"pwd", "pwd", "print the working directory"},
        {"ls", "ls [-l] [path]", "list a directory (-l: type, size, time)"},
        {"cd", "cd <path>", "change the working directory"},
        {"mkdir", "mkdir <path>", "create a directory"},
        {"touch", "touch <path>", "create an empty file or update its timestamp"},
        {"rm", "rm [-rf] <path>", "remove a file or empty directory (-rf: recursively)"},
        {"stat", "stat <path>", "show metadata"},
        {"write", "write <path> <data>", "replace the contents of an existing file"},
        {"read", "read <path>", "print a file's contents"},
        {"append", "append <path> <data>", "append to an existing file"},
        {"truncate", "truncate <path>", "empty a file"},
        {"mv", "mv <src> <dst>", "move or rename"},
        {"stats", "stats", "show server statistics (requests, connections, WAL, checkpoints, memory)"},
        {"exit", "exit", "leave the shell"},
        {"help", "help [command]", "show this help"},
    };
    std::string out;
    for (const Entry& e : entries) {
        if (!topic.empty() && topic != e.name) continue;
        out += std::string("  ") + e.usage + "  - " + e.desc + "\n";
    }
    if (out.empty()) return "no help for '" + topic + "'\n";
    return out;
}

// ---------------------------------------------------------------------------
// Connection
// ---------------------------------------------------------------------------

Client::~Client() { close(); }

void Client::close() { conn_.reset(); }

void Client::adopt(int fd) {
    ignore_sigpipe();
    auto c = std::make_unique<FdConnection>(fd, true, "fd");
    c->set_timeouts(timeouts_);
    conn_ = std::move(c);
}

void Client::adopt(std::unique_ptr<Connection> conn) {
    conn_ = std::move(conn);
    if (conn_) conn_->set_timeouts(timeouts_);
}

void Client::set_timeouts(const Timeouts& t) {
    timeouts_ = t;
    if (conn_) conn_->set_timeouts(t);
}

Result<void> Client::connect(const std::string& socket_path) {
    detail_.clear();
    auto c = connect_unix(socket_path);
    if (c.is_err()) return Result<void>::err(c.error());
    adopt(c.take_value());
    return Result<void>::ok();
}

Result<void> Client::connect_tcp(const std::string& host, const std::string& port) {
    detail_.clear();
    auto c = minifs::connect_tcp(host, port);
    if (c.is_err()) {
        detail_ = "cannot reach " + host + ":" + port;
        return Result<void>::err(c.error());
    }
    adopt(c.take_value());
    return Result<void>::ok();
}

Result<void> Client::connect_tls(const std::string& host, const std::string& port, const TlsClientConfig& cfg) {
    detail_.clear();
    auto c = minifs::connect_tls(host, port, cfg, 10000, &detail_);
    if (c.is_err()) return Result<void>::err(c.error());
    adopt(c.take_value());
    return Result<void>::ok();
}

Result<Response> Client::call(const Request& req) {
    using R = Result<Response>;
    if (!conn_) return R::err(ErrorCode::ERR_IO_ERROR);

    auto payload = encode_request(req);
    if (payload.is_err()) return R::err(payload.error());
    const uint32_t id = next_id_++;
    auto body = encode_frame_body({PROTOCOL_VERSION, id, request_opcode(req)}, payload.value());
    if (body.is_err()) return R::err(body.error());
    auto sent = conn_->write_frame(body.value());
    if (sent.is_err()) return R::err(sent.error() == ErrorCode::ERR_TIMEOUT ? ErrorCode::ERR_TIMEOUT : ErrorCode::ERR_IO_ERROR);

    auto raw = conn_->read_frame();
    if (raw.is_err()) return R::err(raw.error());
    auto frame = decode_frame_body(raw.value().data(), raw.value().size());
    if (frame.is_err()) return R::err(frame.error());
    // Replies to our single outstanding request must echo its id (the server
    // uses 0 for errors it could not attribute to a request).
    const FrameHeader& h = frame.value().header;
    if (h.request_id != id && h.request_id != 0) return R::err(ErrorCode::ERR_PROTOCOL_ERROR);
    return decode_response(h.opcode, frame.value().payload);
}

Result<void> Client::handshake() {
    auto r = call(HelloRequest{PROTOCOL_VERSION});
    if (r.is_err()) {
        // With TLS 1.3 a rejected client certificate only shows up on the first read.
        if (conn_ && !conn_->detail().empty()) detail_ = conn_->detail();
        return Result<void>::err(r.error());
    }
    if (auto* e = std::get_if<ErrorResponse>(&r.value())) return Result<void>::err(e->code);
    auto* ack = std::get_if<HelloAckResponse>(&r.value());
    if (!ack) return Result<void>::err(ErrorCode::ERR_PROTOCOL_ERROR);
    negotiated_version_ = ack->negotiated_version;
    return Result<void>::ok();
}

// ---------------------------------------------------------------------------
// Display
// ---------------------------------------------------------------------------

namespace {
std::string format_time(Timestamp t) {
    std::time_t secs = std::chrono::system_clock::to_time_t(t);
    std::tm tm;
    localtime_r(&secs, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
    return buf;
}
}  // namespace

void print_response(const Response& resp, std::ostream& out, std::ostream& err) {
    if (auto* e = std::get_if<ErrorResponse>(&resp)) {
        err << "Error: " << e->message << "\n";
    } else if (auto* p = std::get_if<PwdResponse>(&resp)) {
        out << p->path << "\n";
    } else if (auto* l = std::get_if<LsResponse>(&resp)) {
        for (const auto& name : l->entries) out << name << "\n";
    } else if (auto* ll = std::get_if<LsLongResponse>(&resp)) {
        for (const auto& e : ll->entries) {
            char size[32];
            std::snprintf(size, sizeof(size), "%10llu", static_cast<unsigned long long>(e.size));
            out << (e.type == InodeType::Directory ? 'd' : '-') << " " << size << " "
                << format_time(e.modified_at) << " " << e.name << "\n";
        }
    } else if (auto* s = std::get_if<StatResponse>(&resp)) {
        out << "type: " << (s->type == InodeType::Directory ? "directory" : "file") << "\n"
            << "size: " << s->size << "\n"
            << "inode: " << s->ino << "\n"
            << "created: " << format_time(s->created) << "\n"
            << "modified: " << format_time(s->modified) << "\n";
    } else if (auto* st = std::get_if<StatsResponse>(&resp)) {
        size_t width = 0;
        for (const auto& e : st->entries) width = std::max(width, e.name.size());
        for (const auto& e : st->entries) {
            out << e.name << std::string(width - e.name.size(), ' ') << " : " << e.value << "\n";
        }
    } else if (auto* r = std::get_if<ReadResponse>(&resp)) {
        out.write(reinterpret_cast<const char*>(r->data.data()),
                  static_cast<std::streamsize>(r->data.size()));
        if (!r->data.empty() && r->data.back() != '\n') out << "\n";
    } else if (std::holds_alternative<OkResponse>(resp)) {
        out << "OK\n";
    }
    // HelloAckResponse is handled by handshake().
}

Client::Outcome Client::run_line(const std::string& line, std::ostream& out, std::ostream& err) {
    TokenizeResult tok = tokenize(line);
    if (!tok.ok) {
        err << "Error: " << tok.error << "\n";
        return Outcome::Continue;
    }
    ParsedCommand cmd = parse_command(tok.tokens);
    switch (cmd.kind) {
        case ParsedCommand::Kind::Empty:
            return Outcome::Continue;
        case ParsedCommand::Kind::Exit:
            return Outcome::Exit;
        case ParsedCommand::Kind::Help:
            out << help_text(cmd.text);
            return Outcome::Continue;
        case ParsedCommand::Kind::Error:
            err << cmd.text << "\n";
            return Outcome::Continue;
        case ParsedCommand::Kind::Request:
            break;
    }

    auto reply = call(cmd.request);
    if (reply.is_err()) {
        if (reply.error() == ErrorCode::ERR_TIMEOUT) {
            err << "Error: timed out waiting for the server\n";
            close();
            return Outcome::Disconnected;
        }
        if (reply.error() == ErrorCode::ERR_IO_ERROR || reply.error() == ErrorCode::ERR_PROTOCOL_ERROR) {
            err << "Error: server disconnected\n";
            close();
            return Outcome::Disconnected;
        }
        err << "Error: " << error_to_string(reply.error()) << "\n";  // e.g. data too large to send
        return Outcome::Continue;
    }
    print_response(reply.value(), out, err);
    return Outcome::Continue;
}

int Client::repl(std::istream& in, std::ostream& out, std::ostream& err, bool show_prompt) {
    std::string line;
    while (true) {
        if (show_prompt) out << "minifs> " << std::flush;
        if (!std::getline(in, line)) break;
        Outcome o = run_line(line, out, err);
        if (o == Outcome::Exit) return 0;
        if (o == Outcome::Disconnected) return 1;
    }
    return 0;
}

}  // namespace minifs
