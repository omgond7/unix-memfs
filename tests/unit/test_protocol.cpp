#include <gtest/gtest.h>

#include <climits>
#include <string>

#include "minifs/protocol.h"

using namespace minifs;
using E = ErrorCode;
using Bytes = std::vector<uint8_t>;

// --- Primitive encoding (MFS-031) ---

TEST(ProtocolEncoding, EncodeDecodeU16) {
    for (uint16_t v : {uint16_t(0), uint16_t(1), uint16_t(0x1234), uint16_t(UINT16_MAX)}) {
        ByteWriter w;
        w.put_u16(v);
        Bytes b = w.finish();
        ByteReader r(b);
        EXPECT_EQ(r.read_u16().value(), v);
        EXPECT_FALSE(r.has_remaining());
    }
}

TEST(ProtocolEncoding, EncodeDecodeU32) {
    for (uint32_t v : {0u, 1u, 0xDEADBEEFu, UINT32_MAX}) {
        ByteWriter w;
        w.put_u32(v);
        Bytes b = w.finish();
        ByteReader r(b);
        EXPECT_EQ(r.read_u32().value(), v);
    }
}

TEST(ProtocolEncoding, EncodeDecodeU64) {
    for (uint64_t v : {uint64_t(0), uint64_t(1), uint64_t(0x0123456789ABCDEFull), UINT64_MAX}) {
        ByteWriter w;
        w.put_u64(v);
        Bytes b = w.finish();
        ByteReader r(b);
        EXPECT_EQ(r.read_u64().value(), v);
    }
}

TEST(ProtocolEncoding, EncodeDecodeI64Negative) {
    ByteWriter w;
    w.put_i64(-5);
    Bytes b = w.finish();
    ByteReader r(b);
    EXPECT_EQ(r.read_i64().value(), -5);
}

TEST(ProtocolEncoding, EncodeDecodeString) {
    ByteWriter w;
    w.put_string("");
    w.put_string("hello");
    w.put_string(std::string("a\0b", 3));
    Bytes b = w.finish();
    ByteReader r(b);
    EXPECT_EQ(r.read_string().value(), "");
    EXPECT_EQ(r.read_string().value(), "hello");
    EXPECT_EQ(r.read_string().value(), std::string("a\0b", 3));
    EXPECT_FALSE(r.has_remaining());
}

TEST(ProtocolEncoding, EncodeDecodeBytes) {
    ByteWriter w;
    w.put_bytes({});
    w.put_bytes({0, 255, 0, 1});
    Bytes b = w.finish();
    ByteReader r(b);
    EXPECT_TRUE(r.read_bytes().value().empty());
    EXPECT_EQ(r.read_bytes().value(), (Bytes{0, 255, 0, 1}));
}

TEST(ProtocolEncoding, LittleEndianVerification) {
    ByteWriter w;
    w.put_u16(0x0102);
    w.put_u32(0x03040506);
    w.put_u64(0x0708090A0B0C0D0Eull);
    w.put_string("hi");
    w.put_bytes({9});
    EXPECT_EQ(w.finish(), (Bytes{0x02, 0x01,                                      // u16
                                 0x06, 0x05, 0x04, 0x03,                          // u32
                                 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07,  // u64
                                 0x02, 0x00, 'h', 'i',                            // string
                                 0x01, 0x00, 0x00, 0x00, 0x09}));                 // bytes
}

TEST(ProtocolEncoding, ByteReaderExhausted) {
    Bytes b{1, 2, 3};
    ByteReader r(b);
    EXPECT_EQ(r.read_u32().error(), E::ERR_PROTOCOL_ERROR);
    EXPECT_TRUE(r.read_u16().is_ok());
    EXPECT_EQ(r.remaining(), 1u);
    EXPECT_EQ(r.read_u16().error(), E::ERR_PROTOCOL_ERROR);
    EXPECT_TRUE(r.read_u8().is_ok());
    EXPECT_EQ(r.read_u8().error(), E::ERR_PROTOCOL_ERROR);
}

TEST(ProtocolEncoding, StringLengthBeyondBufferRejected) {
    Bytes b{0xFF, 0xFF, 'x'};  // claims 65535 bytes, has 1
    ByteReader r(b);
    EXPECT_EQ(r.read_string().error(), E::ERR_PROTOCOL_ERROR);
}

TEST(ProtocolEncoding, BytesHugeLengthDoesNotAllocate) {
    Bytes b{0xFF, 0xFF, 0xFF, 0xFF, 1};
    ByteReader r(b);
    EXPECT_EQ(r.read_bytes().error(), E::ERR_PROTOCOL_ERROR);
}

TEST(ProtocolEncoding, OverlongStringFailsWriter) {
    ByteWriter w;
    w.put_string(std::string(70000, 'x'));
    EXPECT_FALSE(w.ok());
}

// --- Frames ---

TEST(ProtocolFrame, EncodeDecodeFrameHeader) {
    FrameHeader h{PROTOCOL_VERSION, 0xAABBCCDD, OP_MKDIR};
    Bytes payload{1, 2, 3};
    auto enc = encode_frame(h, payload);
    ASSERT_TRUE(enc.is_ok());
    EXPECT_EQ(enc.value().size(), FRAME_PREFIX_SIZE + FRAME_HEADER_SIZE + 3);
    auto dec = decode_frame(enc.value().data(), enc.value().size());
    ASSERT_TRUE(dec.is_ok());
    EXPECT_EQ(dec.value().header.version, PROTOCOL_VERSION);
    EXPECT_EQ(dec.value().header.request_id, 0xAABBCCDDu);
    EXPECT_EQ(dec.value().header.opcode, OP_MKDIR);
    EXPECT_EQ(dec.value().payload, payload);
}

TEST(ProtocolFrame, FrameLayoutBytes) {
    auto enc = encode_frame({1, 7, OP_PWD}, {});
    ASSERT_TRUE(enc.is_ok());
    EXPECT_EQ(enc.value(), (Bytes{8, 0, 0, 0,  1, 0,  7, 0, 0, 0,  1, 0}));
}

TEST(ProtocolFrame, BodyRoundTrip) {
    auto body = encode_frame_body({PROTOCOL_VERSION, 3, OP_LS}, {5});
    ASSERT_TRUE(body.is_ok());
    auto dec = decode_frame_body(body.value().data(), body.value().size());
    ASSERT_TRUE(dec.is_ok());
    EXPECT_EQ(dec.value().header.request_id, 3u);
    EXPECT_EQ(dec.value().payload, Bytes{5});
}

TEST(ProtocolFrame, FrameTooLarge) {
    Bytes huge(MAX_FRAME_SIZE);  // + 8 header bytes exceeds the limit
    EXPECT_EQ(encode_frame({PROTOCOL_VERSION, 1, OP_WRITE}, huge).error(), E::ERR_FRAME_TOO_LARGE);

    Bytes forged{0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0};
    EXPECT_EQ(decode_frame(forged.data(), forged.size()).error(), E::ERR_FRAME_TOO_LARGE);
}

TEST(ProtocolFrame, MaxSizeFrameAccepted) {
    Bytes payload(MAX_FRAME_SIZE - FRAME_HEADER_SIZE, 7);
    auto enc = encode_frame({PROTOCOL_VERSION, 1, OP_WRITE}, payload);
    ASSERT_TRUE(enc.is_ok());
    auto dec = decode_frame(enc.value().data(), enc.value().size());
    ASSERT_TRUE(dec.is_ok());
    EXPECT_EQ(dec.value().payload.size(), payload.size());
}

TEST(ProtocolFrame, TruncatedFrame) {
    auto enc = encode_frame({PROTOCOL_VERSION, 1, OP_LS}, {1, 2, 3, 4});
    ASSERT_TRUE(enc.is_ok());
    for (size_t n = 0; n < enc.value().size(); ++n) {
        EXPECT_EQ(decode_frame(enc.value().data(), n).error(), E::ERR_PROTOCOL_ERROR) << "len " << n;
    }
}

TEST(ProtocolFrame, LengthMismatchRejected) {
    auto enc = encode_frame({PROTOCOL_VERSION, 1, OP_LS}, {1});
    Bytes extra = enc.value();
    extra.push_back(0);  // trailing garbage after the declared length
    EXPECT_EQ(decode_frame(extra.data(), extra.size()).error(), E::ERR_PROTOCOL_ERROR);
}

TEST(ProtocolFrame, ShortLengthRejected) {
    Bytes body{1, 0, 2};  // less than the 8-byte header
    EXPECT_EQ(decode_frame_body(body.data(), body.size()).error(), E::ERR_PROTOCOL_ERROR);
}

// --- Requests (MFS-032) ---

namespace {
template <typename T>
T round_trip_request(const T& req) {
    Request r = req;
    auto payload = encode_request(r);
    EXPECT_TRUE(payload.is_ok());
    auto dec = decode_request(request_opcode(r), payload.value());
    EXPECT_TRUE(dec.is_ok());
    return std::get<T>(dec.value());
}
}  // namespace

TEST(ProtocolRequest, RoundTripHello) {
    EXPECT_EQ(round_trip_request(HelloRequest{7}).client_version, 7);
}

TEST(ProtocolRequest, RoundTripPwd) {
    Request r = PwdRequest{};
    auto payload = encode_request(r);
    ASSERT_TRUE(payload.is_ok());
    EXPECT_TRUE(payload.value().empty());
    EXPECT_TRUE(std::holds_alternative<PwdRequest>(decode_request(OP_PWD, payload.value()).value()));
}

TEST(ProtocolRequest, RoundTripLs) {
    EXPECT_EQ(round_trip_request(LsRequest{"/a/b"}).path, "/a/b");
    EXPECT_EQ(round_trip_request(LsRequest{""}).path, "");
    EXPECT_EQ(round_trip_request(LsLongRequest{"x"}).path, "x");
}

TEST(ProtocolRequest, RoundTripMkdir) {
    EXPECT_EQ(round_trip_request(MkdirRequest{"/dir"}).path, "/dir");
}

TEST(ProtocolRequest, RoundTripSimplePathRequests) {
    EXPECT_EQ(round_trip_request(CdRequest{"c"}).path, "c");
    EXPECT_EQ(round_trip_request(TouchRequest{"t"}).path, "t");
    EXPECT_EQ(round_trip_request(RmRequest{"r"}).path, "r");
    EXPECT_EQ(round_trip_request(RmRfRequest{"rf"}).path, "rf");
    EXPECT_EQ(round_trip_request(StatRequest{"s"}).path, "s");
    EXPECT_EQ(round_trip_request(ReadRequest{"rd"}).path, "rd");
    EXPECT_EQ(round_trip_request(TruncateRequest{"tr"}).path, "tr");
}

TEST(ProtocolRequest, RoundTripWrite) {
    Bytes data{0, 1, 2, 255, 0, 0};
    auto w = round_trip_request(WriteRequest{"/f", data});
    EXPECT_EQ(w.path, "/f");
    EXPECT_EQ(w.data, data);
    auto a = round_trip_request(AppendRequest{"/g", {}});
    EXPECT_EQ(a.path, "/g");
    EXPECT_TRUE(a.data.empty());
}

TEST(ProtocolRequest, RoundTripMv) {
    auto m = round_trip_request(MvRequest{"/a", "/b/c"});
    EXPECT_EQ(m.src, "/a");
    EXPECT_EQ(m.dst, "/b/c");
}

TEST(ProtocolRequest, OpcodeValuesAreStable) {
    EXPECT_EQ(request_opcode(PwdRequest{}), 0x01);
    EXPECT_EQ(request_opcode(LsRequest{}), 0x02);
    EXPECT_EQ(request_opcode(LsLongRequest{}), 0x03);
    EXPECT_EQ(request_opcode(CdRequest{}), 0x04);
    EXPECT_EQ(request_opcode(MkdirRequest{}), 0x05);
    EXPECT_EQ(request_opcode(TouchRequest{}), 0x06);
    EXPECT_EQ(request_opcode(RmRequest{}), 0x07);
    EXPECT_EQ(request_opcode(RmRfRequest{}), 0x08);
    EXPECT_EQ(request_opcode(StatRequest{}), 0x09);
    EXPECT_EQ(request_opcode(WriteRequest{}), 0x0A);
    EXPECT_EQ(request_opcode(ReadRequest{}), 0x0B);
    EXPECT_EQ(request_opcode(AppendRequest{}), 0x0C);
    EXPECT_EQ(request_opcode(TruncateRequest{}), 0x0D);
    EXPECT_EQ(request_opcode(MvRequest{}), 0x0E);
    EXPECT_EQ(request_opcode(HelloRequest{}), 0x00);
}

TEST(ProtocolRequest, InvalidOpcode) {
    EXPECT_EQ(decode_request(0x77, Bytes{}).error(), E::ERR_PROTOCOL_ERROR);
    EXPECT_EQ(decode_request(OP_ERROR, Bytes{}).error(), E::ERR_PROTOCOL_ERROR);
    EXPECT_EQ(decode_request(OP_HELLO_ACK, Bytes{}).error(), E::ERR_PROTOCOL_ERROR);
}

TEST(ProtocolRequest, TruncatedPayload) {
    auto payload = encode_request(WriteRequest{"/file", {1, 2, 3}}).value();
    for (size_t n = 0; n < payload.size(); ++n) {
        Bytes cut(payload.begin(), payload.begin() + n);
        EXPECT_EQ(decode_request(OP_WRITE, cut).error(), E::ERR_PROTOCOL_ERROR) << "len " << n;
    }
    EXPECT_EQ(decode_request(OP_MV, Bytes{1, 0, 'a'}).error(), E::ERR_PROTOCOL_ERROR);
}

TEST(ProtocolRequest, TrailingBytesRejected) {
    auto payload = encode_request(MkdirRequest{"/d"}).value();
    payload.push_back(0);
    EXPECT_EQ(decode_request(OP_MKDIR, payload).error(), E::ERR_PROTOCOL_ERROR);
    EXPECT_EQ(decode_request(OP_PWD, Bytes{0}).error(), E::ERR_PROTOCOL_ERROR);
}

TEST(ProtocolRequest, OverlongPathCannotEncode) {
    EXPECT_EQ(encode_request(MkdirRequest{std::string(70000, 'a')}).error(), E::ERR_FRAME_TOO_LARGE);
}

// --- Responses (MFS-033) ---

namespace {
Response round_trip_response(uint16_t req_op, const Response& resp) {
    auto payload = encode_response(resp);
    EXPECT_TRUE(payload.is_ok());
    auto dec = decode_response(response_opcode(req_op, resp), payload.value());
    EXPECT_TRUE(dec.is_ok());
    return dec.value();
}

Timestamp ts(int64_t micros) { return Timestamp(std::chrono::microseconds(micros)); }
}  // namespace

TEST(ProtocolResponse, RoundTripPwdResponse) {
    auto r = round_trip_response(OP_PWD, PwdResponse{"/a/b"});
    EXPECT_EQ(std::get<PwdResponse>(r).path, "/a/b");
}

TEST(ProtocolResponse, RoundTripLsResponse) {
    auto r = round_trip_response(OP_LS, LsResponse{{"a", "b", ""}});
    EXPECT_EQ(std::get<LsResponse>(r).entries, (std::vector<std::string>{"a", "b", ""}));
    auto e = round_trip_response(OP_LS, LsResponse{});
    EXPECT_TRUE(std::get<LsResponse>(e).entries.empty());
}

TEST(ProtocolResponse, RoundTripLsLongResponse) {
    LsLongResponse in;
    in.entries.push_back({"dir", InodeType::Directory, 3, ts(1000), ts(2000), 5});
    in.entries.push_back({"file", InodeType::File, 99, ts(-5), ts(1700000000123456), 6});
    auto out = std::get<LsLongResponse>(round_trip_response(OP_LS_LONG, in));
    ASSERT_EQ(out.entries.size(), 2u);
    for (size_t i = 0; i < 2; ++i) {
        EXPECT_EQ(out.entries[i].name, in.entries[i].name);
        EXPECT_EQ(out.entries[i].type, in.entries[i].type);
        EXPECT_EQ(out.entries[i].size, in.entries[i].size);
        EXPECT_EQ(out.entries[i].created_at, in.entries[i].created_at);
        EXPECT_EQ(out.entries[i].modified_at, in.entries[i].modified_at);
        EXPECT_EQ(out.entries[i].ino, in.entries[i].ino);
    }
}

TEST(ProtocolResponse, RoundTripReadResponse) {
    Bytes data{0, 1, 0, 255};
    auto r = round_trip_response(OP_READ, ReadResponse{data});
    EXPECT_EQ(std::get<ReadResponse>(r).data, data);
}

TEST(ProtocolResponse, RoundTripStatResponse) {
    StatResponse in{InodeType::Directory, 42, 9, ts(111), ts(222)};
    auto out = std::get<StatResponse>(round_trip_response(OP_STAT, in));
    EXPECT_EQ(out.type, InodeType::Directory);
    EXPECT_EQ(out.size, 42u);
    EXPECT_EQ(out.ino, 9u);
    EXPECT_EQ(out.created, in.created);
    EXPECT_EQ(out.modified, in.modified);
}

TEST(ProtocolResponse, RoundTripErrorResponse) {
    auto r = round_trip_response(OP_MKDIR, ErrorResponse{E::ERR_ALREADY_EXISTS, "already exists"});
    EXPECT_EQ(std::get<ErrorResponse>(r).code, E::ERR_ALREADY_EXISTS);
    EXPECT_EQ(std::get<ErrorResponse>(r).message, "already exists");
    EXPECT_EQ(response_opcode(OP_MKDIR, ErrorResponse{}), OP_ERROR);
}

TEST(ProtocolResponse, RoundTripOkResponse) {
    for (uint16_t op : {OP_CD, OP_MKDIR, OP_TOUCH, OP_RM, OP_RM_RF, OP_WRITE, OP_APPEND,
                        OP_TRUNCATE, OP_MV}) {
        auto r = round_trip_response(op, OkResponse{});
        EXPECT_TRUE(std::holds_alternative<OkResponse>(r)) << op;
        EXPECT_EQ(response_opcode(op, OkResponse{}), op | RESPONSE_FLAG);
    }
}

TEST(ProtocolResponse, RoundTripHelloAck) {
    auto r = round_trip_response(OP_HELLO, HelloAckResponse{1});
    EXPECT_EQ(std::get<HelloAckResponse>(r).negotiated_version, 1);
    EXPECT_EQ(response_opcode(OP_HELLO, HelloAckResponse{}), OP_HELLO_ACK);
}

TEST(ProtocolResponse, MalformedResponsesRejected) {
    EXPECT_EQ(decode_response(OP_PWD, Bytes{}).error(), E::ERR_PROTOCOL_ERROR);  // missing flag
    EXPECT_EQ(decode_response(0x8077, Bytes{}).error(), E::ERR_PROTOCOL_ERROR);  // unknown opcode
    EXPECT_EQ(decode_response(OP_MKDIR | RESPONSE_FLAG, Bytes{1}).error(), E::ERR_PROTOCOL_ERROR);
    EXPECT_EQ(decode_response(OP_ERROR, Bytes{1}).error(), E::ERR_PROTOCOL_ERROR);
    // LS claiming 1,000,000 entries with no data must not allocate or succeed.
    EXPECT_EQ(decode_response(OP_LS | RESPONSE_FLAG, Bytes{0x40, 0x42, 0x0F, 0x00}).error(),
              E::ERR_PROTOCOL_ERROR);
    // Bad inode type byte in stat.
    ByteWriter w;
    w.put_u8(9);
    w.put_u64(0); w.put_u64(0); w.put_i64(0); w.put_i64(0);
    EXPECT_EQ(decode_response(OP_STAT | RESPONSE_FLAG, w.finish()).error(), E::ERR_PROTOCOL_ERROR);
}
