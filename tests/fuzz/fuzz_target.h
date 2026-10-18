#pragma once
// Shared fuzz target (MFS-067). Used three ways:
//   - fuzz_protocol.cpp:   libFuzzer entry point (LLVMFuzzerTestOneInput)
//   - fuzz_standalone.cpp: deterministic mutation fuzzer, works with any compiler
//   - tests/unit/test_fuzz_smoke.cpp: bounded run inside the normal test suite
//
// The first input byte selects the decoder under test; the rest is its input:
//   0 frame decoders        3 WAL record + WAL payload decoders
//   1 request decoder       4 snapshot decoder (checksum repaired so the fuzzer
//   2 response decoder          reaches the parser instead of failing the CRC)
//
// Beyond "must not crash / read out of bounds / leak" (sanitizers), every target
// checks a property: input a decoder accepts must re-encode to the same bytes
// (or, where the encoding is not canonical, to a fixed point). A violation calls
// abort() so the fuzzer records it like a crash.
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

#include "minifs/crc32c.h"
#include "minifs/filesystem.h"
#include "minifs/mutation.h"
#include "minifs/protocol.h"
#include "minifs/snapshot.h"
#include "minifs/wal.h"

namespace minifs_fuzz {

using Bytes = std::vector<uint8_t>;

constexpr int kTargets = 5;

struct Stats {
    uint64_t runs[kTargets] = {};
    uint64_t accepted[kTargets] = {};   // inputs the decoder fully accepted (deep coverage check)
};

[[noreturn]] inline void property_violation() { std::abort(); }

inline void check(bool ok) {
    if (!ok) property_violation();
}

inline uint16_t u16_at(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }

// Returns true if the decoder under test accepted the input.
inline bool fuzz_one(const uint8_t* data, size_t size, Stats* stats = nullptr) {
    using namespace minifs;
    if (size == 0) return false;
    const int target = data[0] % kTargets;
    const uint8_t* in = data + 1;
    const size_t n = size - 1;
    bool accepted = false;

    switch (target) {
        case 0: {   // frames
            auto whole = decode_frame(in, n);
            if (whole.is_ok()) {
                auto again = encode_frame(whole.value().header, whole.value().payload);
                check(again.is_ok() && again.value() == Bytes(in, in + n));
                accepted = true;
            }
            auto body = decode_frame_body(in, n);
            if (body.is_ok()) {
                auto again = encode_frame_body(body.value().header, body.value().payload);
                check(again.is_ok() && again.value() == Bytes(in, in + n));
                accepted = true;
            }
            break;
        }
        case 1: {   // requests
            if (n < 2) break;
            const uint16_t opcode = u16_at(in);
            auto req = decode_request(opcode, in + 2, n - 2);
            if (req.is_ok()) {
                check(request_opcode(req.value()) == opcode);
                auto again = encode_request(req.value());
                check(again.is_ok() && again.value() == Bytes(in + 2, in + n));
                accepted = true;
            }
            break;
        }
        case 2: {   // responses
            if (n < 2) break;
            const uint16_t opcode = u16_at(in);
            auto resp = decode_response(opcode, in + 2, n - 2);
            if (resp.is_ok()) {
                // Timestamps are narrowed to the platform's clock resolution, so check
                // that re-encoding reaches a fixed point rather than byte equality.
                auto enc1 = encode_response(resp.value());
                check(enc1.is_ok());
                auto dec2 = decode_response(opcode, enc1.value());
                check(dec2.is_ok());
                auto enc2 = encode_response(dec2.value());
                check(enc2.is_ok() && enc2.value() == enc1.value());
                accepted = true;
            }
            break;
        }
        case 3: {   // WAL records and their mutation payloads
            WalDecode d = decode_wal_record_ex(in, n);
            if (d.status == WalDecodeStatus::Ok) {
                auto again = encode_wal_record(d.record.seq, d.record.type, d.record.payload);
                check(again.is_ok() && again.value() == Bytes(in, in + d.total));
                auto m = decode_wal_payload(d.record.type, d.record.payload);
                if (m.is_ok()) {
                    auto p = encode_wal_payload(m.value().ts, m.value().request);
                    check(p.is_ok() && p.value() == d.record.payload);
                }
                accepted = true;
            }
            // Structure-aware pass: repair the length and checksum so mutations of the
            // payload and type reach the record/payload parsers instead of dying at the CRC.
            if (n >= WAL_LENGTH_FIELD + WAL_BODY_FIXED) {
                Bytes fixed(in, in + n);
                const uint32_t body = static_cast<uint32_t>(n - WAL_LENGTH_FIELD);
                for (int i = 0; i < 4; ++i) fixed[i] = static_cast<uint8_t>((body >> (8 * i)) & 0xFF);
                // The stored checksum covers seq || type || payload.
                Bytes covered(fixed.begin() + 4, fixed.begin() + 12);
                covered.insert(covered.end(), fixed.begin() + 16, fixed.end());
                const uint32_t good = crc32c(covered);
                for (int i = 0; i < 4; ++i) fixed[12 + i] = static_cast<uint8_t>((good >> (8 * i)) & 0xFF);
                WalDecode r = decode_wal_record_ex(fixed.data(), fixed.size());
                if (r.status == WalDecodeStatus::Ok) {
                    auto again = encode_wal_record(r.record.seq, r.record.type, r.record.payload);
                    check(again.is_ok() && again.value() == fixed);
                    auto m = decode_wal_payload(r.record.type, r.record.payload);
                    if (m.is_ok()) {
                        auto p = encode_wal_payload(m.value().ts, m.value().request);
                        check(p.is_ok() && p.value() == r.record.payload);
                    }
                    accepted = true;
                }
            }
            // Also feed raw bytes as a payload for each record type.
            for (uint16_t t : {uint16_t{OP_MKDIR}, uint16_t{OP_WRITE}, uint16_t{OP_MV}}) {
                (void)decode_wal_payload(static_cast<WalRecordType>(t), Bytes(in, in + n));
            }
            break;
        }
        case 4: {   // snapshots
            (void)verify_snapshot(in, n);   // raw: nearly always rejected by the checksum
            if (n < 4 + 4 + 8 + 4) break;
            Bytes fixed(in, in + n);
            std::memcpy(fixed.data(), "MFS\x01", 4);
            fixed[4] = SNAPSHOT_FORMAT_VERSION & 0xFF;
            fixed[5] = fixed[6] = fixed[7] = 0;
            const uint32_t crc = crc32c(fixed.data(), fixed.size() - 4);
            for (int i = 0; i < 4; ++i) fixed[fixed.size() - 4 + i] = static_cast<uint8_t>(crc >> (8 * i));
            auto snap = deserialise_filesystem(fixed);
            if (snap.is_ok()) {
                // Whatever was accepted is a consistent filesystem that serialises canonically.
                auto s1 = serialise_filesystem(snap.value().fs, snap.value().seq);
                check(s1.is_ok());
                auto snap2 = deserialise_filesystem(s1.value());
                check(snap2.is_ok());
                auto s2 = serialise_filesystem(snap2.value().fs, snap2.value().seq);
                check(s2.is_ok() && s2.value() == s1.value());
                accepted = true;
            }
            break;
        }
    }
    if (stats) {
        ++stats->runs[target];
        if (accepted) ++stats->accepted[target];
    }
    return accepted;
}

// --- Seed corpus: valid messages of every kind, so mutations start close to real input ---

inline Bytes with_target(int target, const Bytes& body) {
    Bytes b;
    b.push_back(static_cast<uint8_t>(target));
    b.insert(b.end(), body.begin(), body.end());
    return b;
}

inline Bytes with_opcode(int target, uint16_t opcode, const Bytes& payload) {
    Bytes body{static_cast<uint8_t>(opcode & 0xFF), static_cast<uint8_t>(opcode >> 8)};
    body.insert(body.end(), payload.begin(), payload.end());
    return with_target(target, body);
}

inline std::vector<Bytes> seed_corpus() {
    using namespace minifs;
    std::vector<Bytes> c;

    const std::vector<Request> requests = {
        HelloRequest{1}, PwdRequest{}, LsRequest{"/a/b"}, LsLongRequest{""}, CdRequest{".."},
        MkdirRequest{"/dir"}, TouchRequest{"f"}, RmRequest{"/x"}, RmRfRequest{"/y"}, StatRequest{"/"},
        WriteRequest{"/f", {0, 1, 2, 255}}, ReadRequest{"/f"}, AppendRequest{"/f", {9}},
        TruncateRequest{"/f"}, MvRequest{"/a", "/b"}, StatsRequest{}};
    for (const Request& r : requests) {
        Bytes payload = encode_request(r).value();
        c.push_back(with_opcode(1, request_opcode(r), payload));
        FrameHeader h{PROTOCOL_VERSION, 7, request_opcode(r)};
        Bytes frame = encode_frame(h, payload).value();
        c.push_back(with_target(0, frame));
        c.push_back(with_target(0, encode_frame_body(h, payload).value()));
    }

    const Timestamp t1 = Timestamp(std::chrono::microseconds(1700000000123456));
    LsLongResponse ll;
    ll.entries.push_back({"f", InodeType::File, 5, t1, t1, 9});
    ll.entries.push_back({"d", InodeType::Directory, 2, t1, t1, 10});
    const std::vector<std::pair<uint16_t, Response>> responses = {
        {OP_HELLO, HelloAckResponse{1}}, {OP_PWD, PwdResponse{"/x/y"}}, {OP_LS, LsResponse{{"a", "b"}}},
        {OP_LS_LONG, ll}, {OP_STAT, StatResponse{InodeType::File, 3, 4, t1, t1}},
        {OP_READ, ReadResponse{{1, 2, 3}}}, {OP_MKDIR, OkResponse{}},
        {OP_STATS, StatsResponse{{{"requests_total", "12"}, {"persistence", "enabled"}}}},
        {OP_RM, ErrorResponse{ErrorCode::ERR_NOT_FOUND, "not found"}}};
    for (const auto& pr : responses) {
        c.push_back(with_opcode(2, response_opcode(pr.first, pr.second), encode_response(pr.second).value()));
    }

    const Timestamp ts = Timestamp(std::chrono::microseconds(1234567));
    const std::vector<Request> mutations = {MkdirRequest{"/a"}, TouchRequest{"/a/f"},
                                            WriteRequest{"/a/f", {1, 2, 3}}, MvRequest{"/a/f", "/g"},
                                            RmRfRequest{"/a"}};
    uint64_t seq = 1;
    for (const Request& m : mutations) {
        Bytes rec = encode_wal_record(seq++, wal_type_for(m), encode_wal_payload(ts, m).value()).value();
        c.push_back(with_target(3, rec));
    }

    Filesystem fs;
    execute_mutation(fs, nullptr, MkdirRequest{"/docs"}, INODE_ROOT);
    execute_mutation(fs, nullptr, TouchRequest{"/docs/a"}, INODE_ROOT);
    execute_mutation(fs, nullptr, WriteRequest{"/docs/a", {0, 1, 2, 3}}, INODE_ROOT);
    c.push_back(with_target(4, serialise_filesystem(fs, 3).value()));
    c.push_back(with_target(4, serialise_filesystem(Filesystem(), 0).value()));
    return c;
}

// --- Mutations ---

inline Bytes mutate(std::mt19937_64& rng, const std::vector<Bytes>& corpus) {
    Bytes b = corpus[rng() % corpus.size()];
    const int rounds = 1 + static_cast<int>(rng() % 4);
    for (int r = 0; r < rounds; ++r) {
        switch (rng() % 9) {
            case 0:   // flip a bit
                if (!b.empty()) b[rng() % b.size()] ^= static_cast<uint8_t>(1u << (rng() % 8));
                break;
            case 1:   // overwrite a byte
                if (!b.empty()) b[rng() % b.size()] = static_cast<uint8_t>(rng());
                break;
            case 2:   // interesting values (length fields!)
                if (!b.empty()) {
                    static const uint8_t vals[] = {0x00, 0x01, 0x7F, 0x80, 0xFF};
                    b[rng() % b.size()] = vals[rng() % sizeof(vals)];
                }
                break;
            case 3:   // insert random bytes
                b.insert(b.begin() + static_cast<std::ptrdiff_t>(rng() % (b.size() + 1)),
                         1 + rng() % 8, static_cast<uint8_t>(rng()));
                break;
            case 4:   // delete a range
                if (b.size() > 1) {
                    size_t at = rng() % b.size();
                    size_t len = std::min<size_t>(1 + rng() % 8, b.size() - at);
                    b.erase(b.begin() + static_cast<std::ptrdiff_t>(at), b.begin() + static_cast<std::ptrdiff_t>(at + len));
                }
                break;
            case 5:   // truncate
                if (!b.empty()) b.resize(rng() % b.size());
                break;
            case 6:   // append garbage
                for (size_t i = rng() % 6; i > 0; --i) b.push_back(static_cast<uint8_t>(rng()));
                break;
            case 7: { // splice with another seed
                const Bytes& o = corpus[rng() % corpus.size()];
                if (!b.empty() && !o.empty()) {
                    size_t cut = rng() % b.size();
                    size_t from = rng() % o.size();
                    b.resize(cut);
                    b.insert(b.end(), o.begin() + static_cast<std::ptrdiff_t>(from), o.end());
                }
                break;
            }
            case 8:   // fresh random bytes
                b.assign(rng() % 64, 0);
                for (auto& x : b) x = static_cast<uint8_t>(rng());
                break;
        }
    }
    if (b.size() > 4096) b.resize(4096);
    if (!b.empty() && rng() % 16 == 0) b[0] = static_cast<uint8_t>(rng() % kTargets);   // retarget
    return b;
}

}  // namespace minifs_fuzz
