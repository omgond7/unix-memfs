#pragma once
// MiniFS wire protocol: little-endian, length-prefixed binary frames.
// Frame = [u32 length][u16 version][u32 request_id][u16 opcode][payload]
// where `length` counts everything after itself (8 + payload size).
// See docs/protocol.md for the full specification.
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <variant>
#include <vector>

#include "minifs/error_codes.h"
#include "minifs/inode.h"

namespace minifs {

constexpr uint16_t PROTOCOL_VERSION = 1;
constexpr uint32_t MAX_FRAME_SIZE = 16 * 1024 * 1024;  // limit on the `length` field
constexpr size_t FRAME_PREFIX_SIZE = 4;                // the u32 length field
constexpr size_t FRAME_HEADER_SIZE = 8;                // version + request_id + opcode

// Request opcodes. Values are part of the wire format and never change.
enum Opcode : uint16_t {
    OP_HELLO = 0x00,
    OP_PWD = 0x01,
    OP_LS = 0x02,
    OP_LS_LONG = 0x03,
    OP_CD = 0x04,
    OP_MKDIR = 0x05,
    OP_TOUCH = 0x06,
    OP_RM = 0x07,
    OP_RM_RF = 0x08,
    OP_STAT = 0x09,
    OP_WRITE = 0x0A,
    OP_READ = 0x0B,
    OP_APPEND = 0x0C,
    OP_TRUNCATE = 0x0D,
    OP_MV = 0x0E,
    OP_STATS = 0x0F,
    OP_ERROR = 0xFF,  // response only
};
// Successful responses carry the request opcode with this bit set
// (HELLO_ACK is therefore 0x8000).
constexpr uint16_t RESPONSE_FLAG = 0x8000;
constexpr uint16_t OP_HELLO_ACK = OP_HELLO | RESPONSE_FLAG;

// ---------------------------------------------------------------------------
// Primitive encoding
// ---------------------------------------------------------------------------

class ByteWriter {
public:
    void put_u8(uint8_t v);
    void put_u16(uint16_t v);
    void put_u32(uint32_t v);
    void put_u64(uint64_t v);
    void put_i64(int64_t v) { put_u64(static_cast<uint64_t>(v)); }
    // [u16 length][data]. Longer than 65535 bytes marks the writer as failed.
    void put_string(const std::string& s);
    // [u32 length][data]. Longer than UINT32_MAX marks the writer as failed.
    void put_bytes(const std::vector<uint8_t>& data);

    bool ok() const { return ok_; }
    size_t size() const { return buf_.size(); }
    std::vector<uint8_t> finish() { return std::move(buf_); }

private:
    std::vector<uint8_t> buf_;
    bool ok_ = true;
};

// Bounds-checked reader. Every failure is ERR_PROTOCOL_ERROR.
class ByteReader {
public:
    ByteReader(const uint8_t* data, size_t len) : data_(data), len_(len) {}
    explicit ByteReader(const std::vector<uint8_t>& v) : data_(v.data()), len_(v.size()) {}

    Result<uint8_t> read_u8();
    Result<uint16_t> read_u16();
    Result<uint32_t> read_u32();
    Result<uint64_t> read_u64();
    Result<int64_t> read_i64();
    Result<std::string> read_string();
    Result<std::vector<uint8_t>> read_bytes();

    bool has_remaining() const { return pos_ < len_; }
    size_t remaining() const { return len_ - pos_; }

private:
    bool need(size_t n) const { return len_ - pos_ >= n; }
    const uint8_t* data_;
    size_t len_;
    size_t pos_ = 0;
};

// ---------------------------------------------------------------------------
// Frames
// ---------------------------------------------------------------------------

struct FrameHeader {
    uint16_t version = PROTOCOL_VERSION;
    uint32_t request_id = 0;
    uint16_t opcode = 0;
};

struct DecodedFrame {
    FrameHeader header;
    std::vector<uint8_t> payload;
};

// Complete frame including the length prefix. ERR_FRAME_TOO_LARGE if the
// resulting length would exceed MAX_FRAME_SIZE.
Result<std::vector<uint8_t>> encode_frame(const FrameHeader& header,
                                          const std::vector<uint8_t>& payload);
// Same without the length prefix (what write_frame() expects).
Result<std::vector<uint8_t>> encode_frame_body(const FrameHeader& header,
                                               const std::vector<uint8_t>& payload);

// Decodes a complete frame (with prefix). ERR_PROTOCOL_ERROR for truncated or
// inconsistent input, ERR_FRAME_TOO_LARGE for an oversized length field.
Result<DecodedFrame> decode_frame(const uint8_t* data, size_t len);
// Decodes a frame body (what read_frame() returns).
Result<DecodedFrame> decode_frame_body(const uint8_t* data, size_t len);

// ---------------------------------------------------------------------------
// Requests
// ---------------------------------------------------------------------------

struct HelloRequest { uint16_t client_version = PROTOCOL_VERSION; };
struct PwdRequest {};
struct LsRequest { std::string path; };  // empty path = working directory
struct LsLongRequest { std::string path; };
struct CdRequest { std::string path; };
struct MkdirRequest { std::string path; };
struct TouchRequest { std::string path; };
struct RmRequest { std::string path; };
struct RmRfRequest { std::string path; };
struct StatRequest { std::string path; };
struct WriteRequest { std::string path; std::vector<uint8_t> data; };
struct ReadRequest { std::string path; };
struct AppendRequest { std::string path; std::vector<uint8_t> data; };
struct TruncateRequest { std::string path; };
struct MvRequest { std::string src; std::string dst; };
struct StatsRequest {};   // server runtime statistics (no payload)

using Request = std::variant<HelloRequest, PwdRequest, LsRequest, LsLongRequest, CdRequest,
                             MkdirRequest, TouchRequest, RmRequest, RmRfRequest, StatRequest,
                             WriteRequest, ReadRequest, AppendRequest, TruncateRequest, MvRequest, StatsRequest>;

uint16_t request_opcode(const Request& req);
// Payload only (no frame header). Fails with ERR_PATH_TOO_LONG-style limits
// via ERR_FRAME_TOO_LARGE if a field cannot be represented.
Result<std::vector<uint8_t>> encode_request(const Request& req);
// ERR_PROTOCOL_ERROR for unknown opcodes, truncated payloads and trailing bytes.
Result<Request> decode_request(uint16_t opcode, const uint8_t* payload, size_t len);
inline Result<Request> decode_request(uint16_t opcode, const std::vector<uint8_t>& payload) {
    return decode_request(opcode, payload.data(), payload.size());
}

// ---------------------------------------------------------------------------
// Responses
// ---------------------------------------------------------------------------

struct LsLongEntry {
    std::string name;
    InodeType type = InodeType::File;
    uint64_t size = 0;
    Timestamp created_at;
    Timestamp modified_at;
    InodeNumber ino = 0;
};

struct HelloAckResponse { uint16_t negotiated_version = PROTOCOL_VERSION; };
struct PwdResponse { std::string path; };
struct LsResponse { std::vector<std::string> entries; };
struct LsLongResponse { std::vector<LsLongEntry> entries; };
struct StatResponse {
    InodeType type = InodeType::File;
    uint64_t size = 0;
    InodeNumber ino = 0;
    Timestamp created;
    Timestamp modified;
};
struct ReadResponse { std::vector<uint8_t> data; };
struct StatEntry { std::string name; std::string value; };
struct StatsResponse { std::vector<StatEntry> entries; };   // ordered name/value pairs
struct OkResponse {};  // success with no data (cd, mkdir, touch, rm, ...)
struct ErrorResponse { ErrorCode code = ErrorCode::ERR_INTERNAL; std::string message; };

using Response = std::variant<HelloAckResponse, PwdResponse, LsResponse, LsLongResponse,
                              StatResponse, ReadResponse, StatsResponse, OkResponse, ErrorResponse>;

// Opcode for a response frame: OP_ERROR for ErrorResponse, otherwise
// request_opcode | RESPONSE_FLAG.
uint16_t response_opcode(uint16_t request_opcode, const Response& resp);
Result<std::vector<uint8_t>> encode_response(const Response& resp);
// `opcode` is the response frame's opcode (flagged request opcode or OP_ERROR).
Result<Response> decode_response(uint16_t opcode, const uint8_t* payload, size_t len);
inline Result<Response> decode_response(uint16_t opcode, const std::vector<uint8_t>& payload) {
    return decode_response(opcode, payload.data(), payload.size());
}

}  // namespace minifs
