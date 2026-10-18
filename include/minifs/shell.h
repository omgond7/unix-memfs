#pragma once
// fsclient shell: tokeniser, command parsing and the request/response loop.
// The client is deliberately thin: it never touches filesystem state itself.
#include <cstdint>
#include <iosfwd>
#include <string>
#include <vector>

#include "minifs/error_codes.h"
#include "minifs/protocol.h"

namespace minifs {

struct TokenizeResult {
    bool ok = true;
    std::vector<std::string> tokens;
    std::string error;  // set when !ok (e.g. unclosed quote)
};

// Splits a line into tokens. Rules (docs/command_syntax.md):
//   unquoted: split on spaces/tabs; 'single': literal; "double": \\ and \" escapes;
//   backslash outside quotes escapes the next char; adjacent parts concatenate;
//   '' and "" produce an empty token.
TokenizeResult tokenize(const std::string& line);

struct ParsedCommand {
    enum class Kind { Empty, Request, Exit, Help, Error };
    Kind kind = Kind::Empty;
    Request request;   // Kind::Request
    std::string text;  // Kind::Help: topic (may be empty); Kind::Error: message
};

// Maps tokens to a protocol request or a client-side command.
ParsedCommand parse_command(const std::vector<std::string>& tokens);

std::string help_text(const std::string& topic = "");

class Client {
public:
    enum class Outcome { Continue, Exit, Disconnected };

    Client() = default;
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    // Connects to the server's Unix domain socket.
    Result<void> connect(const std::string& socket_path);
    // Takes over an already-connected socket (used by tests).
    void adopt(int fd);
    // HELLO / HELLO_ACK version negotiation. Must succeed before run_line().
    Result<void> handshake();
    void close();

    bool connected() const { return fd_ >= 0; }
    uint16_t negotiated_version() const { return negotiated_version_; }

    // Sends one request and decodes the reply (errors from the server arrive as
    // an ErrorResponse inside a successful Result; transport failures as errors).
    Result<Response> call(const Request& req);

    // Tokenises, executes and prints one input line. Server errors and usage
    // problems go to `err`; results go to `out`.
    Outcome run_line(const std::string& line, std::ostream& out, std::ostream& err);

    // Interactive loop: prompt, read, run_line until exit/EOF/disconnect.
    int repl(std::istream& in, std::ostream& out, std::ostream& err, bool show_prompt = true);

private:
    int fd_ = -1;
    uint32_t next_id_ = 1;
    uint16_t negotiated_version_ = 0;
};

// Human-readable rendering of a response (what run_line prints).
void print_response(const Response& resp, std::ostream& out, std::ostream& err);

}  // namespace minifs
