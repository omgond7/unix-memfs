#include "minifs/wal.h"

#include <fcntl.h>

#include <algorithm>
#include <cstdio>

#include "minifs/crc32c.h"

namespace minifs {

namespace {
using Err = ErrorCode;

uint32_t get_u32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t get_u64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(p[i]) << (8 * i);
    return v;
}

void put_u16(std::vector<uint8_t>& o, uint16_t v) {
    o.push_back(static_cast<uint8_t>(v & 0xFF));
    o.push_back(static_cast<uint8_t>(v >> 8));
}

void put_u32(std::vector<uint8_t>& o, uint32_t v) {
    for (int i = 0; i < 4; ++i) o.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}

void put_u64(std::vector<uint8_t>& o, uint64_t v) {
    for (int i = 0; i < 8; ++i) o.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}

// crc over seq(8) || type(2) || payload
uint32_t record_crc(uint64_t seq, uint16_t type, const uint8_t* payload, size_t len) {
    uint8_t head[10];
    for (int i = 0; i < 8; ++i) head[i] = static_cast<uint8_t>((seq >> (8 * i)) & 0xFF);
    head[8] = static_cast<uint8_t>(type & 0xFF);
    head[9] = static_cast<uint8_t>(type >> 8);
    return crc32c_extend(crc32c(head, sizeof(head)), payload, len);
}
}  // namespace

bool is_valid_wal_type(uint16_t raw) {
    switch (raw) {
        case OP_MKDIR: case OP_TOUCH: case OP_RM: case OP_RM_RF:
        case OP_WRITE: case OP_APPEND: case OP_TRUNCATE: case OP_MV:
            return true;
        default:
            return false;
    }
}

Result<std::vector<uint8_t>> encode_wal_record(uint64_t seq, WalRecordType type,
                                               const std::vector<uint8_t>& payload) {
    using R = Result<std::vector<uint8_t>>;
    if (payload.size() > WAL_MAX_PAYLOAD) return R::err(Err::ERR_RESOURCE_LIMIT);
    const uint16_t t = static_cast<uint16_t>(type);
    std::vector<uint8_t> out;
    out.reserve(WAL_LENGTH_FIELD + WAL_BODY_FIXED + payload.size());
    put_u32(out, static_cast<uint32_t>(WAL_BODY_FIXED + payload.size()));
    put_u64(out, seq);
    put_u32(out, record_crc(seq, t, payload.data(), payload.size()));
    put_u16(out, t);
    out.insert(out.end(), payload.begin(), payload.end());
    return R::ok(std::move(out));
}

WalDecode decode_wal_record_ex(const uint8_t* data, size_t len) {
    WalDecode d;
    if (len < WAL_LENGTH_FIELD) { d.status = WalDecodeStatus::Incomplete; return d; }
    const uint32_t body = get_u32(data);
    if (body < WAL_BODY_FIXED || body - WAL_BODY_FIXED > WAL_MAX_PAYLOAD) {
        d.status = WalDecodeStatus::BadLength;
        return d;
    }
    d.total = WAL_LENGTH_FIELD + static_cast<size_t>(body);
    if (len < d.total) { d.status = WalDecodeStatus::Incomplete; return d; }

    const uint8_t* p = data + WAL_LENGTH_FIELD;
    const uint64_t seq = get_u64(p);
    const uint32_t crc = get_u32(p + 8);
    const uint16_t type = static_cast<uint16_t>(p[12] | (p[13] << 8));
    const uint8_t* payload = p + WAL_BODY_FIXED;
    const size_t plen = body - WAL_BODY_FIXED;

    if (crc != record_crc(seq, type, payload, plen)) { d.status = WalDecodeStatus::BadChecksum; return d; }
    if (!is_valid_wal_type(type)) { d.status = WalDecodeStatus::BadType; return d; }

    d.status = WalDecodeStatus::Ok;
    d.record.seq = seq;
    d.record.type = static_cast<WalRecordType>(type);
    d.record.payload.assign(payload, payload + plen);
    return d;
}

Result<WalRecord> decode_wal_record(const uint8_t* data, size_t len, size_t* consumed) {
    WalDecode d = decode_wal_record_ex(data, len);
    if (d.status != WalDecodeStatus::Ok) return Result<WalRecord>::err(Err::ERR_DATA_CORRUPT);
    if (consumed) *consumed = d.total;
    return Result<WalRecord>::ok(std::move(d.record));
}

std::string wal_segment_name(uint64_t first_seq) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), "wal_%020llu.log", static_cast<unsigned long long>(first_seq));
    return buf;
}

bool parse_wal_segment_name(const std::string& name, uint64_t* first_seq) {
    // wal_ + 20 digits + .log
    if (name.size() != 4 + 20 + 4 || name.compare(0, 4, "wal_") != 0 ||
        name.compare(24, 4, ".log") != 0) {
        return false;
    }
    uint64_t v = 0;
    for (size_t i = 4; i < 24; ++i) {
        if (name[i] < '0' || name[i] > '9') return false;
        const uint64_t digit = static_cast<uint64_t>(name[i] - '0');
        if (v > (UINT64_MAX - digit) / 10) return false;
        v = v * 10 + digit;
    }
    if (first_seq) *first_seq = v;
    return true;
}

// ---------------------------------------------------------------------------
// Scanning
// ---------------------------------------------------------------------------

namespace {
// A sliding window over a file read with pread().
class Window {
public:
    Window(IoEnv& io, int fd, uint64_t size) : io_(io), fd_(fd), size_(size) {}

    // Makes bytes [offset, offset+n) available (n clamped to the file end).
    // Returns a pointer to offset, or nullptr on I/O error.
    const uint8_t* ensure(uint64_t offset, size_t n) {
        n = static_cast<size_t>(std::min<uint64_t>(n, size_ - offset));
        if (offset < start_ || offset + n > start_ + buf_.size()) {
            if (offset >= start_ && offset <= start_ + buf_.size()) {
                buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(offset - start_));
            } else {
                buf_.clear();
            }
            start_ = offset;
        }
        const uint64_t have_end = start_ + buf_.size();
        const uint64_t want_end = std::max<uint64_t>(offset + n, std::min<uint64_t>(size_, offset + kChunk));
        if (want_end > have_end) {
            const size_t add = static_cast<size_t>(want_end - have_end);
            const size_t old = buf_.size();
            buf_.resize(old + add);
            if (io_.pread_exact(fd_, buf_.data() + old, add, static_cast<off_t>(have_end)).is_err()) {
                buf_.resize(old);
                return nullptr;
            }
        }
        return buf_.data() + (offset - start_);
    }

    // True if every byte from `offset` to EOF is zero (I/O failure counts as false).
    bool all_zero_from(uint64_t offset) {
        while (offset < size_) {
            const size_t n = static_cast<size_t>(std::min<uint64_t>(kChunk, size_ - offset));
            const uint8_t* p = ensure(offset, n);
            if (!p) return false;
            for (size_t i = 0; i < n; ++i) if (p[i] != 0) return false;
            offset += n;
        }
        return true;
    }

private:
    static constexpr size_t kChunk = 1 << 20;
    IoEnv& io_;
    int fd_;
    uint64_t size_;
    uint64_t start_ = 0;
    std::vector<uint8_t> buf_;
};
}  // namespace

WalScanResult scan_wal_file(IoEnv& io, const std::string& path, bool is_last_segment,
                            const WalRecordFn& fn) {
    WalScanResult res;
    auto size = io.file_size(path);
    if (size.is_err()) { res.status = size.error(); res.detail = "cannot stat " + path; return res; }
    res.file_size = size.value();
    if (res.file_size == 0) return res;

    auto fd = io.open_file(path, O_RDONLY);
    if (fd.is_err()) { res.status = fd.error(); res.detail = "cannot open " + path; return res; }

    Window win(io, fd.value(), res.file_size);
    uint64_t off = 0;

    auto fail = [&](Err code, const std::string& why) {
        res.status = code;
        res.detail = path + " at offset " + std::to_string(off) + ": " + why;
    };
    // A damaged tail is acceptable only at the very end of the last segment.
    auto tail_damage = [&](const char* why, bool zero) {
        if (!is_last_segment) { fail(Err::ERR_DATA_CORRUPT, std::string(why) + " in a non-final segment"); return; }
        res.valid_length = off;
        if (zero) res.zero_tail = true; else res.torn_tail = true;
    };

    while (off < res.file_size && res.status == Err::OK) {
        const uint64_t rem = res.file_size - off;
        const uint8_t* p = win.ensure(off, WAL_LENGTH_FIELD);
        if (!p) { fail(Err::ERR_IO_ERROR, "read failed"); break; }

        if (rem < WAL_LENGTH_FIELD) {                       // not even a full length field
            tail_damage(win.all_zero_from(off) ? "zero tail" : "truncated length field",
                        win.all_zero_from(off));
            break;
        }
        const uint32_t body = get_u32(p);
        if (body == 0) {                                    // zero-filled (pre-allocated) tail?
            if (win.all_zero_from(off)) { tail_damage("zero tail", true); }
            else fail(Err::ERR_DATA_CORRUPT, "zero length field followed by data");
            break;
        }
        if (body < WAL_BODY_FIXED || body - WAL_BODY_FIXED > WAL_MAX_PAYLOAD) {
            fail(Err::ERR_DATA_CORRUPT, "impossible record length " + std::to_string(body));
            break;
        }
        const uint64_t total = WAL_LENGTH_FIELD + static_cast<uint64_t>(body);
        if (total > rem) {                                  // record runs past EOF: torn write
            tail_damage("incomplete final record", false);
            break;
        }
        p = win.ensure(off, static_cast<size_t>(total));
        if (!p) { fail(Err::ERR_IO_ERROR, "read failed"); break; }

        WalDecode d = decode_wal_record_ex(p, static_cast<size_t>(total));
        if (d.status == WalDecodeStatus::Ok) {
            if (res.records == 0) res.first_seq = d.record.seq;
            res.last_seq = d.record.seq;
            ++res.records;
            const ErrorCode cb = fn(d.record);
            off += total;
            res.valid_length = off;
            if (cb != Err::OK) { res.status = cb; res.detail = "record " + std::to_string(d.record.seq) + " rejected"; }
            continue;
        }
        // Checksum / type failure. If it is the final record (nothing but zeros
        // after it) it is a torn write; with real data after it, it is corruption.
        if (off + total == res.file_size || win.all_zero_from(off + total)) {
            tail_damage("final record failed validation", false);
        } else {
            fail(Err::ERR_DATA_CORRUPT, d.status == WalDecodeStatus::BadChecksum
                                            ? "checksum mismatch before the end of the log"
                                            : "unknown record type before the end of the log");
        }
        break;
    }

    io.close_file(fd.value());
    return res;
}

// ---------------------------------------------------------------------------
// WalWriter
// ---------------------------------------------------------------------------

WalWriter::~WalWriter() {
    if (fd_ >= 0) io_.close_file(fd_);
}

Result<void> WalWriter::open(uint64_t next_seq, uint64_t resume_offset) {
    if (fd_ >= 0) return Result<void>::err(Err::ERR_INTERNAL);
    const bool existed = io_.file_size(path_).is_ok();
    auto fd = io_.open_file(path_, O_RDWR | O_CREAT, 0644);
    if (fd.is_err()) return Result<void>::err(fd.error());
    fd_ = fd.value();

    auto fail = [&](ErrorCode code) {
        io_.close_file(fd_);
        fd_ = -1;
        return Result<void>::err(code);
    };
    // Cut off anything past the last good record (a torn tail from a crash).
    auto trunc = io_.truncate_file(fd_, resume_offset);
    if (trunc.is_err()) return fail(trunc.error());
    auto sync = io_.sync_file(fd_);
    if (sync.is_err()) return fail(sync.error());
    if (!existed) {
        // A new directory entry is only durable once the directory itself is synced.
        const size_t slash = path_.find_last_of('/');
        const std::string dir = slash == std::string::npos ? "." : path_.substr(0, slash);
        auto ds = io_.sync_dir(dir.empty() ? "/" : dir);
        if (ds.is_err()) return fail(ds.error());
    }
    first_seq_ = next_seq;
    next_seq_ = next_seq;
    good_size_ = resume_offset;
    broken_ = false;
    return Result<void>::ok();
}

Result<uint64_t> WalWriter::append(WalRecordType type, const std::vector<uint8_t>& payload) {
    using R = Result<uint64_t>;
    if (fd_ < 0) return R::err(Err::ERR_INTERNAL);
    if (broken_) return R::err(Err::ERR_IO_ERROR);
    auto rec = encode_wal_record(next_seq_, type, payload);
    if (rec.is_err()) return R::err(rec.error());

    auto written = io_.pwrite_all(fd_, rec.value().data(), rec.value().size(), static_cast<off_t>(good_size_));
    ErrorCode failure = written.is_err() ? written.error() : Err::OK;
    bool sync_failed = false;
    if (failure == Err::OK) {
        auto s = io_.sync_file(fd_);
        if (s.is_err()) { failure = s.error(); sync_failed = true; }
    }
    if (failure != Err::OK) {
        // Undo the attempt so the next append lands on a clean boundary. After a
        // failed sync the kernel may have dropped or kept the data unpredictably,
        // so be conservative and stop accepting writes.
        auto rollback = io_.truncate_file(fd_, good_size_);
        if (rollback.is_err() || sync_failed) broken_ = true;
        return R::err(failure);
    }
    good_size_ += rec.value().size();
    return R::ok(next_seq_++);
}

Result<void> WalWriter::close() {
    if (fd_ < 0) return Result<void>::ok();
    auto r = io_.close_file(fd_);
    fd_ = -1;
    return r;
}

}  // namespace minifs
