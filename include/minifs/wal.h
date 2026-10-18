#pragma once
// Write-ahead log (DR-007).
//
// Record layout, all little-endian:
//   [u32 length]   bytes after this field (= 14 + payload size)
//   [u64 seq]      monotonically increasing, consecutive
//   [u32 crc32c]   over seq || type || payload
//   [u16 type]     mutation opcode
//   [payload]
// (The checksum also covers the sequence number, which DR-007 left outside it,
// so a corrupted sequence number is detected by the record itself.)
//
// Log files are segments named wal_<first seq, 20 digits>.log.
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "minifs/io_env.h"
#include "minifs/protocol.h"

namespace minifs {

enum class WalRecordType : uint16_t {
    Mkdir = OP_MKDIR,
    Touch = OP_TOUCH,
    Rm = OP_RM,
    RmRf = OP_RM_RF,
    Write = OP_WRITE,
    Append = OP_APPEND,
    Truncate = OP_TRUNCATE,
    Mv = OP_MV,
};

bool is_valid_wal_type(uint16_t raw);

constexpr size_t WAL_LENGTH_FIELD = 4;
constexpr size_t WAL_BODY_FIXED = 8 + 4 + 2;                    // seq + crc + type
constexpr size_t WAL_MAX_PAYLOAD = 32u * 1024 * 1024;           // sanity bound on one record

struct WalRecord {
    uint64_t seq = 0;
    WalRecordType type = WalRecordType::Mkdir;
    std::vector<uint8_t> payload;
};

// ERR_RESOURCE_LIMIT if the payload exceeds WAL_MAX_PAYLOAD.
Result<std::vector<uint8_t>> encode_wal_record(uint64_t seq, WalRecordType type,
                                               const std::vector<uint8_t>& payload);

enum class WalDecodeStatus {
    Ok,
    Incomplete,    // not enough bytes for the record the length field announces
    BadLength,     // length field impossible (too small or too large)
    BadChecksum,
    BadType,       // checksum fine but unknown record type
};

struct WalDecode {
    WalDecodeStatus status = WalDecodeStatus::Incomplete;
    WalRecord record;      // valid when status == Ok
    size_t total = 0;      // bytes the record occupies, when known (Ok, BadChecksum, BadType)
};
WalDecode decode_wal_record_ex(const uint8_t* data, size_t len);
// Convenience form: every failure is ERR_DATA_CORRUPT.
Result<WalRecord> decode_wal_record(const uint8_t* data, size_t len, size_t* consumed = nullptr);

// --- File naming ---
std::string wal_segment_name(uint64_t first_seq);
bool parse_wal_segment_name(const std::string& name, uint64_t* first_seq);

// --- Reading a segment ---
struct WalScanResult {
    ErrorCode status = ErrorCode::OK;  // OK, or ERR_DATA_CORRUPT / an I/O error / the callback's error
    std::string detail;
    uint64_t file_size = 0;
    uint64_t valid_length = 0;         // bytes up to and including the last good record
    uint64_t records = 0;
    uint64_t first_seq = 0, last_seq = 0;
    bool torn_tail = false;            // an incomplete/garbled final record was discarded
    bool zero_tail = false;            // trailing zero bytes were ignored
    uint64_t discarded_bytes() const { return file_size - valid_length; }
};

// Return OK to continue; any other value aborts the scan with that status.
using WalRecordFn = std::function<ErrorCode(const WalRecord&)>;

// Streams the records of one segment to `fn`. In the last segment an incomplete
// or checksum-failing final record (a torn tail from a crash) and trailing zero
// bytes are tolerated and reported; damage anywhere else, or any damage in a
// non-final segment, is ERR_DATA_CORRUPT.
WalScanResult scan_wal_file(IoEnv& io, const std::string& path, bool is_last_segment,
                            const WalRecordFn& fn);

// --- Appending ---
// Each append is write + sync before it returns (strict per-mutation durability).
// On a failed append the file is rolled back to its previous length; if even
// that is impossible, or a sync failed, the writer becomes `broken` and refuses
// further appends (fail-stop) until the process restarts and recovery runs.
class WalWriter {
public:
    WalWriter(IoEnv& io, std::string path) : io_(io), path_(std::move(path)) {}
    ~WalWriter();
    WalWriter(const WalWriter&) = delete;
    WalWriter& operator=(const WalWriter&) = delete;

    // Opens (creating if needed) the file. Appends continue at `resume_offset`
    // and the file is truncated to it, discarding any torn tail. The first
    // record written gets sequence number `next_seq`.
    Result<void> open(uint64_t next_seq = 1, uint64_t resume_offset = 0);
    // Returns the sequence number the record was committed under.
    Result<uint64_t> append(WalRecordType type, const std::vector<uint8_t>& payload);
    Result<void> close();

    uint64_t current_seq() const { return next_seq_ - 1; }  // last committed (0 if none)
    uint64_t next_seq() const { return next_seq_; }
    uint64_t size() const { return good_size_; }
    uint64_t first_seq() const { return first_seq_; }
    bool broken() const { return broken_; }
    const std::string& path() const { return path_; }

private:
    IoEnv& io_;
    std::string path_;
    int fd_ = -1;
    uint64_t first_seq_ = 1;
    uint64_t next_seq_ = 1;
    uint64_t good_size_ = 0;
    bool broken_ = false;
};

}  // namespace minifs
