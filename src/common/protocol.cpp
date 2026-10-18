#include "minifs/protocol.h"

#include <limits>
#include <type_traits>

namespace minifs {

namespace {
using Err = ErrorCode;

template <typename T>
Result<T> proto_err() {
    return Result<T>::err(Err::ERR_PROTOCOL_ERROR);
}

int64_t to_wire(Timestamp t) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
}

Timestamp from_wire(int64_t ns) {
    return Timestamp(std::chrono::duration_cast<Timestamp::duration>(std::chrono::nanoseconds(ns)));
}

Result<InodeType> to_inode_type(uint8_t v) {
    if (v == static_cast<uint8_t>(InodeType::File)) return Result<InodeType>::ok(InodeType::File);
    if (v == static_cast<uint8_t>(InodeType::Directory)) {
        return Result<InodeType>::ok(InodeType::Directory);
    }
    return proto_err<InodeType>();
}
}  // namespace

// ---------------------------------------------------------------------------
// ByteWriter / ByteReader
// ---------------------------------------------------------------------------

void ByteWriter::put_u8(uint8_t v) { buf_.push_back(v); }

void ByteWriter::put_u16(uint16_t v) {
    buf_.push_back(static_cast<uint8_t>(v & 0xFF));
    buf_.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

void ByteWriter::put_u32(uint32_t v) {
    for (int i = 0; i < 4; ++i) buf_.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}

void ByteWriter::put_u64(uint64_t v) {
    for (int i = 0; i < 8; ++i) buf_.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}

void ByteWriter::put_string(const std::string& s) {
    if (s.size() > std::numeric_limits<uint16_t>::max()) {
        ok_ = false;
        return;
    }
    put_u16(static_cast<uint16_t>(s.size()));
    buf_.insert(buf_.end(), s.begin(), s.end());
}

void ByteWriter::put_bytes(const std::vector<uint8_t>& data) {
    if (data.size() > std::numeric_limits<uint32_t>::max()) {
        ok_ = false;
        return;
    }
    put_u32(static_cast<uint32_t>(data.size()));
    buf_.insert(buf_.end(), data.begin(), data.end());
}

Result<uint8_t> ByteReader::read_u8() {
    if (!need(1)) return proto_err<uint8_t>();
    return Result<uint8_t>::ok(data_[pos_++]);
}

Result<uint16_t> ByteReader::read_u16() {
    if (!need(2)) return proto_err<uint16_t>();
    uint16_t v = static_cast<uint16_t>(data_[pos_] | (data_[pos_ + 1] << 8));
    pos_ += 2;
    return Result<uint16_t>::ok(v);
}

Result<uint32_t> ByteReader::read_u32() {
    if (!need(4)) return proto_err<uint32_t>();
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(data_[pos_ + i]) << (8 * i);
    pos_ += 4;
    return Result<uint32_t>::ok(v);
}

Result<uint64_t> ByteReader::read_u64() {
    if (!need(8)) return proto_err<uint64_t>();
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(data_[pos_ + i]) << (8 * i);
    pos_ += 8;
    return Result<uint64_t>::ok(v);
}

Result<int64_t> ByteReader::read_i64() {
    auto v = read_u64();
    if (v.is_err()) return proto_err<int64_t>();
    return Result<int64_t>::ok(static_cast<int64_t>(v.value()));
}

Result<std::string> ByteReader::read_string() {
    auto n = read_u16();
    if (n.is_err()) return proto_err<std::string>();
    if (!need(n.value())) return proto_err<std::string>();
    std::string s(reinterpret_cast<const char*>(data_ + pos_), n.value());
    pos_ += n.value();
    return Result<std::string>::ok(std::move(s));
}

Result<std::vector<uint8_t>> ByteReader::read_bytes() {
    auto n = read_u32();
    if (n.is_err()) return proto_err<std::vector<uint8_t>>();
    if (!need(n.value())) return proto_err<std::vector<uint8_t>>();  // before allocating
    std::vector<uint8_t> v(data_ + pos_, data_ + pos_ + n.value());
    pos_ += n.value();
    return Result<std::vector<uint8_t>>::ok(std::move(v));
}

// ---------------------------------------------------------------------------
// Frames
// ---------------------------------------------------------------------------

Result<std::vector<uint8_t>> encode_frame_body(const FrameHeader& header,
                                               const std::vector<uint8_t>& payload) {
    using R = Result<std::vector<uint8_t>>;
    if (payload.size() > MAX_FRAME_SIZE - FRAME_HEADER_SIZE) return R::err(Err::ERR_FRAME_TOO_LARGE);
    ByteWriter w;
    w.put_u16(header.version);
    w.put_u32(header.request_id);
    w.put_u16(header.opcode);
    std::vector<uint8_t> out = w.finish();
    out.insert(out.end(), payload.begin(), payload.end());
    return R::ok(std::move(out));
}

Result<std::vector<uint8_t>> encode_frame(const FrameHeader& header,
                                          const std::vector<uint8_t>& payload) {
    using R = Result<std::vector<uint8_t>>;
    auto body = encode_frame_body(header, payload);
    if (body.is_err()) return R::err(body.error());
    ByteWriter w;
    w.put_u32(static_cast<uint32_t>(body.value().size()));
    std::vector<uint8_t> out = w.finish();
    out.insert(out.end(), body.value().begin(), body.value().end());
    return R::ok(std::move(out));
}

Result<DecodedFrame> decode_frame_body(const uint8_t* data, size_t len) {
    using R = Result<DecodedFrame>;
    if (len > MAX_FRAME_SIZE) return R::err(Err::ERR_FRAME_TOO_LARGE);
    if (len < FRAME_HEADER_SIZE) return R::err(Err::ERR_PROTOCOL_ERROR);
    ByteReader r(data, len);
    DecodedFrame f;
    f.header.version = r.read_u16().value();
    f.header.request_id = r.read_u32().value();
    f.header.opcode = r.read_u16().value();
    f.payload.assign(data + FRAME_HEADER_SIZE, data + len);
    return R::ok(std::move(f));
}

Result<DecodedFrame> decode_frame(const uint8_t* data, size_t len) {
    using R = Result<DecodedFrame>;
    ByteReader r(data, len);
    auto length = r.read_u32();
    if (length.is_err()) return R::err(Err::ERR_PROTOCOL_ERROR);
    if (length.value() > MAX_FRAME_SIZE) return R::err(Err::ERR_FRAME_TOO_LARGE);
    if (r.remaining() != length.value()) return R::err(Err::ERR_PROTOCOL_ERROR);
    return decode_frame_body(data + FRAME_PREFIX_SIZE, length.value());
}

// ---------------------------------------------------------------------------
// Requests
// ---------------------------------------------------------------------------

uint16_t request_opcode(const Request& req) {
    struct V {
        uint16_t operator()(const HelloRequest&) const { return OP_HELLO; }
        uint16_t operator()(const PwdRequest&) const { return OP_PWD; }
        uint16_t operator()(const LsRequest&) const { return OP_LS; }
        uint16_t operator()(const LsLongRequest&) const { return OP_LS_LONG; }
        uint16_t operator()(const CdRequest&) const { return OP_CD; }
        uint16_t operator()(const MkdirRequest&) const { return OP_MKDIR; }
        uint16_t operator()(const TouchRequest&) const { return OP_TOUCH; }
        uint16_t operator()(const RmRequest&) const { return OP_RM; }
        uint16_t operator()(const RmRfRequest&) const { return OP_RM_RF; }
        uint16_t operator()(const StatRequest&) const { return OP_STAT; }
        uint16_t operator()(const WriteRequest&) const { return OP_WRITE; }
        uint16_t operator()(const ReadRequest&) const { return OP_READ; }
        uint16_t operator()(const AppendRequest&) const { return OP_APPEND; }
        uint16_t operator()(const TruncateRequest&) const { return OP_TRUNCATE; }
        uint16_t operator()(const MvRequest&) const { return OP_MV; }
        uint16_t operator()(const StatsRequest&) const { return OP_STATS; }
    };
    return std::visit(V{}, req);
}

Result<std::vector<uint8_t>> encode_request(const Request& req) {
    ByteWriter w;
    std::visit(
        [&w](const auto& r) {
            using T = std::decay_t<decltype(r)>;
            if constexpr (std::is_same_v<T, HelloRequest>) {
                w.put_u16(r.client_version);
            } else if constexpr (std::is_same_v<T, PwdRequest> || std::is_same_v<T, StatsRequest>) {
                // empty payload
            } else if constexpr (std::is_same_v<T, WriteRequest> ||
                                 std::is_same_v<T, AppendRequest>) {
                w.put_string(r.path);
                w.put_bytes(r.data);
            } else if constexpr (std::is_same_v<T, MvRequest>) {
                w.put_string(r.src);
                w.put_string(r.dst);
            } else {
                w.put_string(r.path);  // all remaining requests carry one path
            }
        },
        req);
    if (!w.ok()) return Result<std::vector<uint8_t>>::err(Err::ERR_FRAME_TOO_LARGE);
    return Result<std::vector<uint8_t>>::ok(w.finish());
}

namespace {
// Reads one path; the request must then be fully consumed.
template <typename Req>
Result<Request> decode_path_request(ByteReader& r) {
    auto p = r.read_string();
    if (p.is_err()) return proto_err<Request>();
    Req req;
    req.path = p.take_value();
    return Result<Request>::ok(Request(std::move(req)));
}

template <typename Req>
Result<Request> decode_path_data_request(ByteReader& r) {
    auto p = r.read_string();
    if (p.is_err()) return proto_err<Request>();
    auto d = r.read_bytes();
    if (d.is_err()) return proto_err<Request>();
    Req req;
    req.path = p.take_value();
    req.data = d.take_value();
    return Result<Request>::ok(Request(std::move(req)));
}
}  // namespace

Result<Request> decode_request(uint16_t opcode, const uint8_t* payload, size_t len) {
    ByteReader r(payload, len);
    Result<Request> out = proto_err<Request>();
    switch (opcode) {
        case OP_HELLO: {
            auto v = r.read_u16();
            if (v.is_err()) return proto_err<Request>();
            out = Result<Request>::ok(Request(HelloRequest{v.value()}));
            break;
        }
        case OP_PWD: out = Result<Request>::ok(Request(PwdRequest{})); break;
        case OP_STATS: out = Result<Request>::ok(Request(StatsRequest{})); break;
        case OP_LS: out = decode_path_request<LsRequest>(r); break;
        case OP_LS_LONG: out = decode_path_request<LsLongRequest>(r); break;
        case OP_CD: out = decode_path_request<CdRequest>(r); break;
        case OP_MKDIR: out = decode_path_request<MkdirRequest>(r); break;
        case OP_TOUCH: out = decode_path_request<TouchRequest>(r); break;
        case OP_RM: out = decode_path_request<RmRequest>(r); break;
        case OP_RM_RF: out = decode_path_request<RmRfRequest>(r); break;
        case OP_STAT: out = decode_path_request<StatRequest>(r); break;
        case OP_WRITE: out = decode_path_data_request<WriteRequest>(r); break;
        case OP_READ: out = decode_path_request<ReadRequest>(r); break;
        case OP_APPEND: out = decode_path_data_request<AppendRequest>(r); break;
        case OP_TRUNCATE: out = decode_path_request<TruncateRequest>(r); break;
        case OP_MV: {
            auto s = r.read_string();
            if (s.is_err()) return proto_err<Request>();
            auto d = r.read_string();
            if (d.is_err()) return proto_err<Request>();
            out = Result<Request>::ok(Request(MvRequest{s.take_value(), d.take_value()}));
            break;
        }
        default:
            return proto_err<Request>();  // unknown opcode
    }
    if (out.is_ok() && r.has_remaining()) return proto_err<Request>();  // trailing bytes
    return out;
}

// ---------------------------------------------------------------------------
// Responses
// ---------------------------------------------------------------------------

uint16_t response_opcode(uint16_t request_op, const Response& resp) {
    if (std::holds_alternative<ErrorResponse>(resp)) return OP_ERROR;
    return static_cast<uint16_t>(request_op | RESPONSE_FLAG);
}

Result<std::vector<uint8_t>> encode_response(const Response& resp) {
    ByteWriter w;
    std::visit(
        [&w](const auto& r) {
            using T = std::decay_t<decltype(r)>;
            if constexpr (std::is_same_v<T, HelloAckResponse>) {
                w.put_u16(r.negotiated_version);
            } else if constexpr (std::is_same_v<T, PwdResponse>) {
                w.put_string(r.path);
            } else if constexpr (std::is_same_v<T, LsResponse>) {
                w.put_u32(static_cast<uint32_t>(r.entries.size()));
                for (const auto& e : r.entries) w.put_string(e);
            } else if constexpr (std::is_same_v<T, LsLongResponse>) {
                w.put_u32(static_cast<uint32_t>(r.entries.size()));
                for (const auto& e : r.entries) {
                    w.put_string(e.name);
                    w.put_u8(static_cast<uint8_t>(e.type));
                    w.put_u64(e.size);
                    w.put_i64(to_wire(e.created_at));
                    w.put_i64(to_wire(e.modified_at));
                    w.put_u64(e.ino);
                }
            } else if constexpr (std::is_same_v<T, StatResponse>) {
                w.put_u8(static_cast<uint8_t>(r.type));
                w.put_u64(r.size);
                w.put_u64(r.ino);
                w.put_i64(to_wire(r.created));
                w.put_i64(to_wire(r.modified));
            } else if constexpr (std::is_same_v<T, ReadResponse>) {
                w.put_bytes(r.data);
            } else if constexpr (std::is_same_v<T, StatsResponse>) {
                w.put_u32(static_cast<uint32_t>(r.entries.size()));
                for (const auto& e : r.entries) {
                    w.put_string(e.name);
                    w.put_string(e.value);
                }
            } else if constexpr (std::is_same_v<T, ErrorResponse>) {
                w.put_u16(static_cast<uint16_t>(r.code));
                w.put_string(r.message);
            }
            // OkResponse: empty payload
        },
        resp);
    if (!w.ok()) return Result<std::vector<uint8_t>>::err(Err::ERR_FRAME_TOO_LARGE);
    return Result<std::vector<uint8_t>>::ok(w.finish());
}

Result<Response> decode_response(uint16_t opcode, const uint8_t* payload, size_t len) {
    ByteReader r(payload, len);
    Result<Response> out = proto_err<Response>();

    if (opcode == OP_ERROR) {
        auto code = r.read_u16();
        auto msg = r.read_string();
        if (code.is_err() || msg.is_err()) return proto_err<Response>();
        out = Result<Response>::ok(Response(ErrorResponse{static_cast<ErrorCode>(code.value()),
                                                           msg.take_value()}));
    } else if ((opcode & RESPONSE_FLAG) == 0) {
        return proto_err<Response>();  // requests are not responses
    } else {
        switch (opcode & ~RESPONSE_FLAG) {
            case OP_HELLO: {
                auto v = r.read_u16();
                if (v.is_err()) return proto_err<Response>();
                out = Result<Response>::ok(Response(HelloAckResponse{v.value()}));
                break;
            }
            case OP_PWD: {
                auto p = r.read_string();
                if (p.is_err()) return proto_err<Response>();
                out = Result<Response>::ok(Response(PwdResponse{p.take_value()}));
                break;
            }
            case OP_LS: {
                auto n = r.read_u32();
                if (n.is_err() || n.value() > r.remaining() / 2) return proto_err<Response>();
                LsResponse resp;
                resp.entries.reserve(n.value());
                for (uint32_t i = 0; i < n.value(); ++i) {
                    auto s = r.read_string();
                    if (s.is_err()) return proto_err<Response>();
                    resp.entries.push_back(s.take_value());
                }
                out = Result<Response>::ok(Response(std::move(resp)));
                break;
            }
            case OP_LS_LONG: {
                auto n = r.read_u32();
                // Each entry is at least 2 + 1 + 8 + 8 + 8 + 8 bytes.
                if (n.is_err() || n.value() > r.remaining() / 35) return proto_err<Response>();
                LsLongResponse resp;
                resp.entries.reserve(n.value());
                for (uint32_t i = 0; i < n.value(); ++i) {
                    auto name = r.read_string();
                    auto type = r.read_u8();
                    auto size = r.read_u64();
                    auto ct = r.read_i64();
                    auto mt = r.read_i64();
                    auto ino = r.read_u64();
                    if (name.is_err() || type.is_err() || size.is_err() || ct.is_err() ||
                        mt.is_err() || ino.is_err()) {
                        return proto_err<Response>();
                    }
                    auto t = to_inode_type(type.value());
                    if (t.is_err()) return proto_err<Response>();
                    resp.entries.push_back({name.take_value(), t.value(), size.value(),
                                            from_wire(ct.value()), from_wire(mt.value()),
                                            ino.value()});
                }
                out = Result<Response>::ok(Response(std::move(resp)));
                break;
            }
            case OP_STAT: {
                auto type = r.read_u8();
                auto size = r.read_u64();
                auto ino = r.read_u64();
                auto ct = r.read_i64();
                auto mt = r.read_i64();
                if (type.is_err() || size.is_err() || ino.is_err() || ct.is_err() || mt.is_err()) {
                    return proto_err<Response>();
                }
                auto t = to_inode_type(type.value());
                if (t.is_err()) return proto_err<Response>();
                out = Result<Response>::ok(Response(StatResponse{
                    t.value(), size.value(), ino.value(), from_wire(ct.value()),
                    from_wire(mt.value())}));
                break;
            }
            case OP_STATS: {
                auto n = r.read_u32();
                if (n.is_err() || n.value() > r.remaining() / 4) return proto_err<Response>();   // 2 strings, >= 4 bytes
                StatsResponse resp;
                resp.entries.reserve(n.value());
                for (uint32_t i = 0; i < n.value(); ++i) {
                    auto name = r.read_string();
                    auto value = r.read_string();
                    if (name.is_err() || value.is_err()) return proto_err<Response>();
                    resp.entries.push_back({name.take_value(), value.take_value()});
                }
                out = Result<Response>::ok(Response(std::move(resp)));
                break;
            }
            case OP_READ: {
                auto d = r.read_bytes();
                if (d.is_err()) return proto_err<Response>();
                out = Result<Response>::ok(Response(ReadResponse{d.take_value()}));
                break;
            }
            case OP_CD:
            case OP_MKDIR:
            case OP_TOUCH:
            case OP_RM:
            case OP_RM_RF:
            case OP_WRITE:
            case OP_APPEND:
            case OP_TRUNCATE:
            case OP_MV:
                out = Result<Response>::ok(Response(OkResponse{}));
                break;
            default:
                return proto_err<Response>();
        }
    }
    if (out.is_ok() && r.has_remaining()) return proto_err<Response>();
    return out;
}

}  // namespace minifs
