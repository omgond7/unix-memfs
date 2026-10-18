// Golden-byte tests: fixtures in data/golden/ are produced by
// scripts/gen_golden.py (independently of the C++ encoder). Decoding them must
// give the expected values, and encoding those values must reproduce the bytes.
// Run from the repository root (make test does).
#include <gtest/gtest.h>

#include <fstream>
#include <iterator>
#include <string>

#include "minifs/protocol.h"

using namespace minifs;
using Bytes = std::vector<uint8_t>;

namespace {
Bytes load(const std::string& name) {
    std::ifstream f("data/golden/" + name, std::ios::binary);
    EXPECT_TRUE(f.good()) << "missing fixture data/golden/" << name << " (run from repo root)";
    return Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

DecodedFrame decode(const Bytes& fixture) {
    auto d = decode_frame(fixture.data(), fixture.size());
    EXPECT_TRUE(d.is_ok());
    return d.is_ok() ? d.take_value() : DecodedFrame{};
}

Bytes encode_req(uint32_t id, const Request& r) {
    return encode_frame({PROTOCOL_VERSION, id, request_opcode(r)}, encode_request(r).value()).value();
}

Bytes encode_resp(uint32_t id, uint16_t req_op, const Response& r) {
    return encode_frame({PROTOCOL_VERSION, id, response_opcode(req_op, r)},
                        encode_response(r).value()).value();
}

Timestamp ns(int64_t n) {
    return Timestamp(std::chrono::duration_cast<Timestamp::duration>(std::chrono::nanoseconds(n)));
}
}  // namespace

TEST(Golden, HelloRequest) {
    Bytes fx = load("hello_request.bin");
    DecodedFrame f = decode(fx);
    EXPECT_EQ(f.header.version, 1);
    EXPECT_EQ(f.header.request_id, 1u);
    EXPECT_EQ(f.header.opcode, OP_HELLO);
    EXPECT_EQ(std::get<HelloRequest>(decode_request(f.header.opcode, f.payload).value()).client_version, 1);
    EXPECT_EQ(encode_req(1, HelloRequest{1}), fx);
}

TEST(Golden, PwdResponse) {
    Bytes fx = load("pwd_response.bin");
    DecodedFrame f = decode(fx);
    EXPECT_EQ(f.header.request_id, 2u);
    EXPECT_EQ(f.header.opcode, OP_PWD | RESPONSE_FLAG);
    EXPECT_EQ(std::get<PwdResponse>(decode_response(f.header.opcode, f.payload).value()).path, "/");
    EXPECT_EQ(encode_resp(2, OP_PWD, PwdResponse{"/"}), fx);
}

TEST(Golden, LsResponse) {
    Bytes fx = load("ls_response.bin");
    DecodedFrame f = decode(fx);
    EXPECT_EQ(f.header.request_id, 3u);
    auto r = std::get<LsResponse>(decode_response(f.header.opcode, f.payload).value());
    EXPECT_EQ(r.entries, (std::vector<std::string>{"a", "bc"}));
    EXPECT_EQ(encode_resp(3, OP_LS, LsResponse{{"a", "bc"}}), fx);
}

TEST(Golden, WriteRequestWithBinaryData) {
    Bytes fx = load("write_request.bin");
    DecodedFrame f = decode(fx);
    EXPECT_EQ(f.header.request_id, 4u);
    EXPECT_EQ(f.header.opcode, OP_WRITE);
    auto r = std::get<WriteRequest>(decode_request(f.header.opcode, f.payload).value());
    EXPECT_EQ(r.path, "/f");
    EXPECT_EQ(r.data, (Bytes{0, 1, 255, 0}));
    EXPECT_EQ(encode_req(4, WriteRequest{"/f", {0, 1, 255, 0}}), fx);
}

TEST(Golden, ErrorResponse) {
    Bytes fx = load("error_response.bin");
    DecodedFrame f = decode(fx);
    EXPECT_EQ(f.header.request_id, 5u);
    EXPECT_EQ(f.header.opcode, OP_ERROR);
    auto r = std::get<ErrorResponse>(decode_response(f.header.opcode, f.payload).value());
    EXPECT_EQ(r.code, ErrorCode::ERR_NOT_FOUND);
    EXPECT_EQ(r.message, "not found");
    EXPECT_EQ(encode_resp(5, OP_RM, ErrorResponse{ErrorCode::ERR_NOT_FOUND, "not found"}), fx);
}

TEST(Golden, StatResponse) {
    Bytes fx = load("stat_response.bin");
    DecodedFrame f = decode(fx);
    EXPECT_EQ(f.header.opcode, OP_STAT | RESPONSE_FLAG);
    auto r = std::get<StatResponse>(decode_response(f.header.opcode, f.payload).value());
    EXPECT_EQ(r.type, InodeType::Directory);
    EXPECT_EQ(r.size, 3u);
    EXPECT_EQ(r.ino, 7u);
    EXPECT_EQ(r.created, ns(1'000'000'000));
    EXPECT_EQ(r.modified, ns(2'000'000'000));
    EXPECT_EQ(encode_resp(6, OP_STAT,
                          StatResponse{InodeType::Directory, 3, 7, ns(1'000'000'000), ns(2'000'000'000)}),
              fx);
}

TEST(Golden, MvRequest) {
    Bytes fx = load("mv_request.bin");
    DecodedFrame f = decode(fx);
    auto r = std::get<MvRequest>(decode_request(f.header.opcode, f.payload).value());
    EXPECT_EQ(r.src, "/a");
    EXPECT_EQ(r.dst, "/b");
    EXPECT_EQ(encode_req(7, MvRequest{"/a", "/b"}), fx);
}

TEST(Golden, LsLongResponse) {
    Bytes fx = load("ls_long_response.bin");
    DecodedFrame f = decode(fx);
    auto r = std::get<LsLongResponse>(decode_response(f.header.opcode, f.payload).value());
    ASSERT_EQ(r.entries.size(), 1u);
    EXPECT_EQ(r.entries[0].name, "f");
    EXPECT_EQ(r.entries[0].type, InodeType::File);
    EXPECT_EQ(r.entries[0].size, 5u);
    EXPECT_EQ(r.entries[0].ino, 9u);
    EXPECT_EQ(r.entries[0].created_at, ns(1'000'000'000));
    EXPECT_EQ(r.entries[0].modified_at, ns(3'000'000'000));
    LsLongResponse in;
    in.entries.push_back({"f", InodeType::File, 5, ns(1'000'000'000), ns(3'000'000'000), 9});
    EXPECT_EQ(encode_resp(8, OP_LS_LONG, in), fx);
}

TEST(Golden, AtLeastFiveFixturesExist) {
    for (const char* n : {"hello_request.bin", "pwd_response.bin", "ls_response.bin",
                          "write_request.bin", "error_response.bin"}) {
        EXPECT_FALSE(load(n).empty()) << n;
    }
}
