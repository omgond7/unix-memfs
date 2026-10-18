#include <gtest/gtest.h>

#include "minifs/shell.h"

using namespace minifs;
using V = std::vector<std::string>;

namespace {
V toks(const std::string& line) {
    auto r = tokenize(line);
    EXPECT_TRUE(r.ok) << line << ": " << r.error;
    return r.tokens;
}
}  // namespace

// --- Tokeniser (MFS-038) ---

TEST(Tokenizer, SimpleCommand) { EXPECT_EQ(toks("ls"), (V{"ls"})); }
TEST(Tokenizer, CommandWithArg) { EXPECT_EQ(toks("mkdir /foo"), (V{"mkdir", "/foo"})); }
TEST(Tokenizer, SingleQuotes) { EXPECT_EQ(toks("ls 'hello world'"), (V{"ls", "hello world"})); }
TEST(Tokenizer, DoubleQuotes) { EXPECT_EQ(toks("ls \"hello world\""), (V{"ls", "hello world"})); }
TEST(Tokenizer, BackslashEscape) { EXPECT_EQ(toks("ls hello\\ world"), (V{"ls", "hello world"})); }
TEST(Tokenizer, EmptyInput) { EXPECT_TRUE(toks("").empty()); }
TEST(Tokenizer, WhitespaceOnly) { EXPECT_TRUE(toks("  \t  ").empty()); }
TEST(Tokenizer, MultipleSpaces) { EXPECT_EQ(toks("ls    /foo"), (V{"ls", "/foo"})); }

TEST(Tokenizer, MixedQuoting) {
    EXPECT_EQ(toks("ls \"a b\" 'c d' e"), (V{"ls", "a b", "c d", "e"}));
}

TEST(Tokenizer, UnclosedQuote) {
    EXPECT_FALSE(tokenize("ls 'abc").ok);
    EXPECT_FALSE(tokenize("ls \"abc").ok);
    EXPECT_FALSE(tokenize("ls abc\\").ok);
    EXPECT_FALSE(tokenize("ls 'abc").error.empty());
    EXPECT_TRUE(tokenize("ls 'abc").tokens.empty());
}

TEST(Tokenizer, DoubleQuoteEscapes) {
    EXPECT_EQ(toks("write f \"say \\\"hi\\\" \\\\ ok\""), (V{"write", "f", "say \"hi\" \\ ok"}));
    EXPECT_EQ(toks("echo \"a\\nb\""), (V{"echo", "a\\nb"}));  // other backslashes stay literal
}

TEST(Tokenizer, SingleQuotesAreLiteral) {
    EXPECT_EQ(toks("write f 'a\\b \"c\"'"), (V{"write", "f", "a\\b \"c\""}));
}

TEST(Tokenizer, AdjacentPartsConcatenate) {
    EXPECT_EQ(toks("a\"b c\"d'e f'"), (V{"ab cde f"}));
}

TEST(Tokenizer, EmptyQuotedTokens) {
    EXPECT_EQ(toks("write f ''"), (V{"write", "f", ""}));
    EXPECT_EQ(toks("write f \"\""), (V{"write", "f", ""}));
}

TEST(Tokenizer, EscapedQuoteOutsideQuotes) {
    EXPECT_EQ(toks("touch it\\'s"), (V{"touch", "it's"}));
}

// --- Command parsing ---

namespace {
ParsedCommand parse(const std::string& line) { return parse_command(tokenize(line).tokens); }

template <typename T>
const T& req(const ParsedCommand& c) {
    EXPECT_EQ(c.kind, ParsedCommand::Kind::Request);
    return std::get<T>(c.request);
}
}  // namespace

TEST(ParseCommand, Basic) {
    EXPECT_EQ(parse("").kind, ParsedCommand::Kind::Empty);
    EXPECT_TRUE(std::holds_alternative<PwdRequest>(parse("pwd").request));
    EXPECT_EQ(req<LsRequest>(parse("ls")).path, "");
    EXPECT_EQ(req<LsRequest>(parse("ls /a")).path, "/a");
    EXPECT_EQ(req<LsLongRequest>(parse("ls -l")).path, "");
    EXPECT_EQ(req<LsLongRequest>(parse("ls -l /a")).path, "/a");
    EXPECT_EQ(req<CdRequest>(parse("cd ..")).path, "..");
    EXPECT_EQ(req<MkdirRequest>(parse("mkdir d")).path, "d");
    EXPECT_EQ(req<TouchRequest>(parse("touch f")).path, "f");
    EXPECT_EQ(req<RmRequest>(parse("rm f")).path, "f");
    EXPECT_EQ(req<RmRfRequest>(parse("rm -rf d")).path, "d");
    EXPECT_EQ(req<StatRequest>(parse("stat f")).path, "f");
    EXPECT_EQ(req<ReadRequest>(parse("read f")).path, "f");
    EXPECT_EQ(req<TruncateRequest>(parse("truncate f")).path, "f");
    EXPECT_EQ(req<MvRequest>(parse("mv a b")).dst, "b");
}

TEST(ParseCommand, WriteAndAppendCarryDataBytes) {
    auto w = req<WriteRequest>(parse("write f 'hello world'"));
    EXPECT_EQ(w.path, "f");
    EXPECT_EQ(std::string(w.data.begin(), w.data.end()), "hello world");
    auto a = req<AppendRequest>(parse("append f x"));
    EXPECT_EQ(a.data, (std::vector<uint8_t>{'x'}));
}

TEST(ParseCommand, ClientSideCommands) {
    EXPECT_EQ(parse("exit").kind, ParsedCommand::Kind::Exit);
    auto h = parse("help ls");
    EXPECT_EQ(h.kind, ParsedCommand::Kind::Help);
    EXPECT_EQ(h.text, "ls");
}

TEST(ParseCommand, UsageErrors) {
    for (const char* bad : {"pwd x", "cd", "cd a b", "mkdir", "touch", "rm", "rm -rf", "rm a b",
                            "stat", "write f", "write f a b", "read", "append f", "truncate",
                            "mv a", "mv a b c", "exit now", "ls -l a b", "ls a b", "help a b"}) {
        auto c = parse(bad);
        EXPECT_EQ(c.kind, ParsedCommand::Kind::Error) << bad;
        EXPECT_EQ(c.text.rfind("usage:", 0), 0u) << bad;
    }
}

TEST(ParseCommand, UnknownCommand) {
    auto c = parse("frobnicate x");
    EXPECT_EQ(c.kind, ParsedCommand::Kind::Error);
    EXPECT_NE(c.text.find("unknown command"), std::string::npos);
}

TEST(ParseCommand, HelpTextMentionsEveryCommand) {
    std::string h = help_text();
    for (const char* c : {"pwd", "ls", "cd", "mkdir", "touch", "rm", "stat", "write", "read",
                          "append", "truncate", "mv", "exit", "help"}) {
        EXPECT_NE(h.find(c), std::string::npos) << c;
    }
    EXPECT_NE(help_text("nope").find("no help"), std::string::npos);
}
