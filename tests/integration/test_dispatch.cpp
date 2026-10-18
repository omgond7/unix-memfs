#include <gtest/gtest.h>

#include <sys/socket.h>
#include <unistd.h>

#include <thread>

#include "minifs/io_helpers.h"
#include "test_util.h"

using namespace minifs;
using E = ErrorCode;
using minifs_test::TestServer;
using Bytes = std::vector<uint8_t>;

namespace {
struct Conn {
    TestServer ts;
    Client c;
    Conn() {
        EXPECT_TRUE(ts.listening());
        EXPECT_TRUE(c.connect(ts.path()).is_ok());
        EXPECT_TRUE(c.handshake().is_ok());
    }
    Response call(const Request& r) {
        auto res = c.call(r);
        EXPECT_TRUE(res.is_ok());
        return res.is_ok() ? res.take_value() : Response(ErrorResponse{E::ERR_INTERNAL, "transport"});
    }
};

template <typename T>
bool is(const Response& r) { return std::holds_alternative<T>(r); }

E code(const Response& r) {
    EXPECT_TRUE(is<ErrorResponse>(r));
    return std::get<ErrorResponse>(r).code;
}

// Sends a raw frame body and returns the decoded reply frame.
DecodedFrame raw_exchange(int fd, uint16_t version, uint32_t id, uint16_t opcode, const Bytes& payload) {
    auto body = encode_frame_body({version, id, opcode}, payload);
    EXPECT_TRUE(write_frame(fd, body.value()).is_ok());
    auto reply = read_frame(fd);
    EXPECT_TRUE(reply.is_ok());
    auto f = decode_frame_body(reply.value().data(), reply.value().size());
    EXPECT_TRUE(f.is_ok());
    return f.value();
}
}  // namespace

TEST(Dispatch, DispatchPwd) {
    Conn x;
    auto r = x.call(PwdRequest{});
    ASSERT_TRUE(is<PwdResponse>(r));
    EXPECT_EQ(std::get<PwdResponse>(r).path, "/");
}

TEST(Dispatch, DispatchMkdir) {
    Conn x;
    EXPECT_TRUE(is<OkResponse>(x.call(MkdirRequest{"/dir"})));
    EXPECT_EQ(code(x.call(MkdirRequest{"/dir"})), E::ERR_ALREADY_EXISTS);
    EXPECT_EQ(code(x.call(MkdirRequest{"/nope/dir"})), E::ERR_NOT_FOUND);
    auto st = x.call(StatRequest{"/dir"});
    ASSERT_TRUE(is<StatResponse>(st));
    EXPECT_EQ(std::get<StatResponse>(st).type, InodeType::Directory);
}

TEST(Dispatch, DispatchLs) {
    Conn x;
    x.call(MkdirRequest{"/b"});
    x.call(MkdirRequest{"/a"});
    x.call(TouchRequest{"/c"});
    auto r = x.call(LsRequest{"/"});
    ASSERT_TRUE(is<LsResponse>(r));
    EXPECT_EQ(std::get<LsResponse>(r).entries, (std::vector<std::string>{"a", "b", "c"}));

    auto l = x.call(LsLongRequest{"/"});
    ASSERT_TRUE(is<LsLongResponse>(l));
    const auto& e = std::get<LsLongResponse>(l).entries;
    ASSERT_EQ(e.size(), 3u);
    EXPECT_EQ(e[2].name, "c");
    EXPECT_EQ(e[2].type, InodeType::File);
    EXPECT_EQ(e[0].type, InodeType::Directory);

    EXPECT_EQ(code(x.call(LsRequest{"/c"})), E::ERR_NOT_A_DIRECTORY);
    EXPECT_EQ(code(x.call(LsRequest{"/zzz"})), E::ERR_NOT_FOUND);
}

TEST(Dispatch, DispatchTouch) {
    Conn x;
    EXPECT_TRUE(is<OkResponse>(x.call(TouchRequest{"/f"})));
    auto st = x.call(StatRequest{"/f"});
    ASSERT_TRUE(is<StatResponse>(st));
    EXPECT_EQ(std::get<StatResponse>(st).type, InodeType::File);
    EXPECT_EQ(std::get<StatResponse>(st).size, 0u);
}

TEST(Dispatch, DispatchRm) {
    Conn x;
    x.call(TouchRequest{"/f"});
    x.call(MkdirRequest{"/d"});
    x.call(TouchRequest{"/d/x"});
    EXPECT_TRUE(is<OkResponse>(x.call(RmRequest{"/f"})));
    EXPECT_EQ(code(x.call(StatRequest{"/f"})), E::ERR_NOT_FOUND);
    EXPECT_EQ(code(x.call(RmRequest{"/d"})), E::ERR_NOT_EMPTY);
    EXPECT_EQ(code(x.call(RmRequest{"/"})), E::ERR_ROOT_PROTECTED);
    EXPECT_EQ(code(x.call(RmRequest{"/nope"})), E::ERR_NOT_FOUND);
}

TEST(Dispatch, DispatchRmRf) {
    Conn x;
    x.call(MkdirRequest{"/d"});
    x.call(MkdirRequest{"/d/e"});
    x.call(TouchRequest{"/d/e/f"});
    EXPECT_TRUE(is<OkResponse>(x.call(RmRfRequest{"/d"})));
    EXPECT_EQ(code(x.call(StatRequest{"/d"})), E::ERR_NOT_FOUND);
    EXPECT_EQ(code(x.call(RmRfRequest{"/"})), E::ERR_ROOT_PROTECTED);
}

TEST(Dispatch, DispatchFileContents) {
    Conn x;
    x.call(TouchRequest{"/f"});
    Bytes bin{0, 1, 2, 255, 0};
    EXPECT_TRUE(is<OkResponse>(x.call(WriteRequest{"/f", bin})));
    EXPECT_EQ(std::get<ReadResponse>(x.call(ReadRequest{"/f"})).data, bin);
    EXPECT_TRUE(is<OkResponse>(x.call(AppendRequest{"/f", {9}})));
    EXPECT_EQ(std::get<ReadResponse>(x.call(ReadRequest{"/f"})).data, (Bytes{0, 1, 2, 255, 0, 9}));
    EXPECT_EQ(std::get<StatResponse>(x.call(StatRequest{"/f"})).size, 6u);
    EXPECT_TRUE(is<OkResponse>(x.call(TruncateRequest{"/f"})));
    EXPECT_TRUE(std::get<ReadResponse>(x.call(ReadRequest{"/f"})).data.empty());
    EXPECT_EQ(code(x.call(WriteRequest{"/nope", {1}})), E::ERR_NOT_FOUND);
    x.call(MkdirRequest{"/d"});
    EXPECT_EQ(code(x.call(ReadRequest{"/d"})), E::ERR_IS_A_DIRECTORY);
}

TEST(Dispatch, DispatchMv) {
    Conn x;
    x.call(TouchRequest{"/a"});
    x.call(MkdirRequest{"/d"});
    EXPECT_TRUE(is<OkResponse>(x.call(MvRequest{"/a", "/d"})));
    EXPECT_TRUE(is<StatResponse>(x.call(StatRequest{"/d/a"})));
    EXPECT_EQ(code(x.call(MvRequest{"/d", "/d/x"})), E::ERR_INVALID_PATH);
}

TEST(Dispatch, DispatchCdAndPwd) {
    Conn x;
    x.call(MkdirRequest{"/a"});
    x.call(MkdirRequest{"/a/b"});
    x.call(TouchRequest{"/f"});
    EXPECT_TRUE(is<OkResponse>(x.call(CdRequest{"/a/b"})));
    EXPECT_EQ(std::get<PwdResponse>(x.call(PwdRequest{})).path, "/a/b");
    EXPECT_TRUE(is<OkResponse>(x.call(TouchRequest{"here"})));
    EXPECT_TRUE(is<StatResponse>(x.call(StatRequest{"/a/b/here"})));
    EXPECT_TRUE(is<OkResponse>(x.call(CdRequest{".."})));
    EXPECT_EQ(std::get<PwdResponse>(x.call(PwdRequest{})).path, "/a");
    EXPECT_EQ(code(x.call(CdRequest{"/f"})), E::ERR_NOT_A_DIRECTORY);
    EXPECT_EQ(code(x.call(CdRequest{"/nope"})), E::ERR_NOT_FOUND);
    EXPECT_EQ(std::get<PwdResponse>(x.call(PwdRequest{})).path, "/a");  // failed cd keeps cwd
}

TEST(Dispatch, WorkingDirectoryIsPerConnection) {
    TestServer ts;
    Client a, b;
    ASSERT_TRUE(a.connect(ts.path()).is_ok());
    ASSERT_TRUE(a.handshake().is_ok());
    ASSERT_TRUE(b.connect(ts.path()).is_ok());
    ASSERT_TRUE(b.handshake().is_ok());
    a.call(MkdirRequest{"/x"});
    a.call(CdRequest{"/x"});
    EXPECT_EQ(std::get<PwdResponse>(a.call(PwdRequest{}).value()).path, "/x");
    EXPECT_EQ(std::get<PwdResponse>(b.call(PwdRequest{}).value()).path, "/");
}

TEST(Dispatch, DispatchInvalidOpcode) {
    Conn x;
    int fd = minifs_test::connect_raw(x.ts.path());
    ASSERT_GE(fd, 0);
    ASSERT_EQ(raw_exchange(fd, PROTOCOL_VERSION, 1, OP_HELLO, Bytes{1, 0}).header.opcode, OP_HELLO_ACK);

    DecodedFrame f = raw_exchange(fd, PROTOCOL_VERSION, 42, 0x77, Bytes{});
    EXPECT_EQ(f.header.request_id, 42u);
    EXPECT_EQ(f.header.opcode, OP_ERROR);
    auto resp = decode_response(f.header.opcode, f.payload);
    ASSERT_TRUE(resp.is_ok());
    EXPECT_EQ(std::get<ErrorResponse>(resp.value()).code, E::ERR_PROTOCOL_ERROR);

    // A malformed payload is also an error response, and the session survives.
    f = raw_exchange(fd, PROTOCOL_VERSION, 43, OP_MKDIR, Bytes{0xFF});
    EXPECT_EQ(f.header.opcode, OP_ERROR);
    f = raw_exchange(fd, PROTOCOL_VERSION, 44, OP_PWD, Bytes{});
    EXPECT_EQ(f.header.opcode, OP_PWD | RESPONSE_FLAG);
    ::close(fd);
}

TEST(Dispatch, DispatchVersionMismatch) {
    TestServer ts;
    ASSERT_TRUE(ts.listening());
    {   // Wrong frame version on the first frame.
        int fd = minifs_test::connect_raw(ts.path());
        DecodedFrame f = raw_exchange(fd, 99, 1, OP_HELLO, Bytes{1, 0});
        EXPECT_EQ(f.header.opcode, OP_ERROR);
        EXPECT_EQ(std::get<ErrorResponse>(decode_response(f.header.opcode, f.payload).value()).code,
                  E::ERR_VERSION_MISMATCH);
        bool eof = false;
        EXPECT_TRUE(read_frame(fd, &eof).is_err());  // connection rejected
        EXPECT_TRUE(eof);
        ::close(fd);
    }
    {   // HELLO announcing unsupported client version 0.
        int fd = minifs_test::connect_raw(ts.path());
        DecodedFrame f = raw_exchange(fd, PROTOCOL_VERSION, 1, OP_HELLO, Bytes{0, 0});
        EXPECT_EQ(std::get<ErrorResponse>(decode_response(f.header.opcode, f.payload).value()).code,
                  E::ERR_VERSION_MISMATCH);
        ::close(fd);
    }
    {   // A newer client negotiates down to our version.
        int fd = minifs_test::connect_raw(ts.path());
        DecodedFrame f = raw_exchange(fd, PROTOCOL_VERSION, 1, OP_HELLO, Bytes{9, 0});
        EXPECT_EQ(std::get<HelloAckResponse>(decode_response(f.header.opcode, f.payload).value())
                      .negotiated_version, PROTOCOL_VERSION);
        ::close(fd);
    }
    {   // Requests before HELLO are refused.
        int fd = minifs_test::connect_raw(ts.path());
        DecodedFrame f = raw_exchange(fd, PROTOCOL_VERSION, 1, OP_PWD, Bytes{});
        EXPECT_EQ(f.header.opcode, OP_ERROR);
        EXPECT_EQ(std::get<ErrorResponse>(decode_response(f.header.opcode, f.payload).value()).code,
                  E::ERR_PROTOCOL_ERROR);
        ::close(fd);
    }
}

TEST(Dispatch, WrongVersionMidSessionClosesConnection) {
    Conn x;
    int fd = minifs_test::connect_raw(x.ts.path());
    raw_exchange(fd, PROTOCOL_VERSION, 1, OP_HELLO, Bytes{1, 0});
    DecodedFrame f = raw_exchange(fd, 2, 5, OP_PWD, Bytes{});
    EXPECT_EQ(std::get<ErrorResponse>(decode_response(f.header.opcode, f.payload).value()).code,
              E::ERR_VERSION_MISMATCH);
    EXPECT_TRUE(read_frame(fd).is_err());
    ::close(fd);
}

TEST(Dispatch, OversizedFrameGetsErrorThenHangup) {
    Conn x;
    int fd = minifs_test::connect_raw(x.ts.path());
    raw_exchange(fd, PROTOCOL_VERSION, 1, OP_HELLO, Bytes{1, 0});
    uint8_t forged[4] = {0xFF, 0xFF, 0xFF, 0x7F};
    ASSERT_TRUE(write_all(fd, forged, 4).is_ok());
    auto reply = read_frame(fd);
    ASSERT_TRUE(reply.is_ok());
    auto f = decode_frame_body(reply.value().data(), reply.value().size());
    EXPECT_EQ(std::get<ErrorResponse>(decode_response(f.value().header.opcode, f.value().payload).value()).code,
              E::ERR_FRAME_TOO_LARGE);
    EXPECT_TRUE(read_frame(fd).is_err());
    ::close(fd);
}

TEST(Dispatch, ClientDisconnect) {
    TestServer ts;
    ASSERT_TRUE(ts.listening());
    {
        Client c;
        ASSERT_TRUE(c.connect(ts.path()).is_ok());
        ASSERT_TRUE(c.handshake().is_ok());
        c.call(MkdirRequest{"/kept"});
    }  // abrupt close, no goodbye
    {
        int fd = minifs_test::connect_raw(ts.path());  // half-open: connects, sends half a frame
        uint8_t partial[3] = {20, 0, 0};
        write_all(fd, partial, 3);
        ::close(fd);
    }
    {
        int fd = minifs_test::connect_raw(ts.path());  // connects and leaves silently
        ::close(fd);
    }
    // The server is still healthy and kept the earlier state.
    Client c2;
    ASSERT_TRUE(c2.connect(ts.path()).is_ok());
    ASSERT_TRUE(c2.handshake().is_ok());
    EXPECT_TRUE(std::holds_alternative<StatResponse>(c2.call(StatRequest{"/kept"}).value()));
}

TEST(Dispatch, HandleClientWorksOverSocketpair) {
    Server server;
    int fds[2];
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    std::thread t([&] { server.handle_client(fds[1]); });
    Client c;
    c.adopt(fds[0]);
    ASSERT_TRUE(c.handshake().is_ok());
    EXPECT_TRUE(std::holds_alternative<OkResponse>(c.call(MkdirRequest{"/x"}).value()));
    c.close();  // EOF ends handle_client
    t.join();
    ::close(fds[1]);
}

TEST(Dispatch, LargeFileRoundTripThroughProtocol) {
    Conn x;
    x.call(TouchRequest{"/big"});
    Bytes data(3 * 1024 * 1024);
    for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint8_t>(i * 31);
    EXPECT_TRUE(is<OkResponse>(x.call(WriteRequest{"/big", data})));
    EXPECT_EQ(std::get<ReadResponse>(x.call(ReadRequest{"/big"})).data, data);
}

TEST(Dispatch, ResourceLimitsSurfaceAsErrors) {
    ResourceLimits l;
    l.max_file_size = 10;
    TestServer ts(l);
    Client c;
    ASSERT_TRUE(c.connect(ts.path()).is_ok());
    ASSERT_TRUE(c.handshake().is_ok());
    c.call(TouchRequest{"/f"});
    EXPECT_EQ(std::get<ErrorResponse>(c.call(WriteRequest{"/f", Bytes(11, 1)}).value()).code,
              E::ERR_RESOURCE_LIMIT);
}
