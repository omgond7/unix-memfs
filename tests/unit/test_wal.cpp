#include <gtest/gtest.h>

#include <fcntl.h>

#include "minifs/crc32c.h"
#include "minifs/fault_io_env.h"
#include "minifs/wal.h"
#include "test_support.h"

using namespace minifs;
using minifs_test::TempDir;
using minifs_test::bytes_of;
using minifs_test::slurp;
using E = ErrorCode;
using Bytes = std::vector<uint8_t>;

// --- Record encoding (MFS-053) ---

TEST(WalRecord, EncodeDecodeRoundTrip) {
    Bytes payload = bytes_of("some payload");
    auto enc = encode_wal_record(42, WalRecordType::Write, payload);
    ASSERT_TRUE(enc.is_ok());
    size_t consumed = 0;
    auto dec = decode_wal_record(enc.value().data(), enc.value().size(), &consumed);
    ASSERT_TRUE(dec.is_ok());
    EXPECT_EQ(dec.value().seq, 42u);
    EXPECT_EQ(dec.value().type, WalRecordType::Write);
    EXPECT_EQ(dec.value().payload, payload);
    EXPECT_EQ(consumed, enc.value().size());
}

TEST(WalRecord, LayoutMatchesSpecification) {
    // length = 14 + payload; seq u64; crc u32; type u16; payload - all little-endian.
    auto enc = encode_wal_record(0x0102030405060708ull, WalRecordType::Mkdir, Bytes{0xAA, 0xBB}).value();
    ASSERT_EQ(enc.size(), 4u + 14u + 2u);
    EXPECT_EQ((Bytes(enc.begin(), enc.begin() + 4)), (Bytes{16, 0, 0, 0}));
    EXPECT_EQ((Bytes(enc.begin() + 4, enc.begin() + 12)), (Bytes{8, 7, 6, 5, 4, 3, 2, 1}));
    EXPECT_EQ((Bytes(enc.begin() + 16, enc.begin() + 18)), (Bytes{OP_MKDIR, 0}));
    EXPECT_EQ((Bytes(enc.begin() + 18, enc.end())), (Bytes{0xAA, 0xBB}));
    // The stored checksum covers seq || type || payload.
    Bytes covered(enc.begin() + 4, enc.begin() + 12);
    covered.insert(covered.end(), enc.begin() + 16, enc.end());
    uint32_t crc = crc32c(covered);
    EXPECT_EQ((Bytes(enc.begin() + 12, enc.begin() + 16)),
              (Bytes{uint8_t(crc), uint8_t(crc >> 8), uint8_t(crc >> 16), uint8_t(crc >> 24)}));
}

TEST(WalRecord, ChecksumValidation) {
    auto enc = encode_wal_record(1, WalRecordType::Touch, bytes_of("/a")).value();
    EXPECT_EQ(decode_wal_record_ex(enc.data(), enc.size()).status, WalDecodeStatus::Ok);
}

TEST(WalRecord, ChecksumCorruption) {
    Bytes good = encode_wal_record(7, WalRecordType::Append, bytes_of("payload-bytes")).value();
    // Flip every single bit of the record: none may decode as the original record.
    for (size_t i = 0; i < good.size(); ++i) {
        for (int bit = 0; bit < 8; ++bit) {
            Bytes bad = good;
            bad[i] ^= static_cast<uint8_t>(1 << bit);
            WalDecode d = decode_wal_record_ex(bad.data(), bad.size());
            EXPECT_NE(d.status, WalDecodeStatus::Ok) << "byte " << i << " bit " << bit;
        }
    }
    // The sequence number is protected by the checksum.
    Bytes bad_seq = good;
    bad_seq[4] ^= 1;
    EXPECT_EQ(decode_wal_record_ex(bad_seq.data(), bad_seq.size()).status, WalDecodeStatus::BadChecksum);
    EXPECT_EQ(decode_wal_record(bad_seq.data(), bad_seq.size()).error(), E::ERR_DATA_CORRUPT);
}

TEST(WalRecord, TruncatedRecord) {
    Bytes rec = encode_wal_record(3, WalRecordType::Rm, bytes_of("/x")).value();
    for (size_t n = 0; n < rec.size(); ++n) {
        WalDecode d = decode_wal_record_ex(rec.data(), n);
        EXPECT_EQ(d.status, WalDecodeStatus::Incomplete) << "prefix length " << n;
        EXPECT_EQ(decode_wal_record(rec.data(), n).error(), E::ERR_DATA_CORRUPT);
    }
}

TEST(WalRecord, AllMutationTypes) {
    for (WalRecordType t : {WalRecordType::Mkdir, WalRecordType::Touch, WalRecordType::Rm, WalRecordType::RmRf,
                            WalRecordType::Write, WalRecordType::Append, WalRecordType::Truncate,
                            WalRecordType::Mv}) {
        auto enc = encode_wal_record(9, t, bytes_of("x"));
        auto dec = decode_wal_record(enc.value().data(), enc.value().size());
        ASSERT_TRUE(dec.is_ok());
        EXPECT_EQ(dec.value().type, t);
        EXPECT_TRUE(is_valid_wal_type(static_cast<uint16_t>(t)));
    }
    EXPECT_FALSE(is_valid_wal_type(OP_PWD));
    EXPECT_FALSE(is_valid_wal_type(0));
    EXPECT_FALSE(is_valid_wal_type(0x77));
}

TEST(WalRecord, UnknownTypeRejectedEvenWithValidChecksum) {
    Bytes rec = encode_wal_record(1, WalRecordType::Mkdir, {}).value();
    // Rewrite the type field and fix up the checksum so only the type is wrong.
    rec[16] = 0x77;
    Bytes covered(rec.begin() + 4, rec.begin() + 12);
    covered.insert(covered.end(), rec.begin() + 16, rec.end());
    uint32_t crc = crc32c(covered);
    for (int i = 0; i < 4; ++i) rec[12 + i] = static_cast<uint8_t>(crc >> (8 * i));
    EXPECT_EQ(decode_wal_record_ex(rec.data(), rec.size()).status, WalDecodeStatus::BadType);
}

TEST(WalRecord, EmptyPayload) {
    auto enc = encode_wal_record(5, WalRecordType::Truncate, {});
    ASSERT_TRUE(enc.is_ok());
    EXPECT_EQ(enc.value().size(), 18u);
    auto dec = decode_wal_record(enc.value().data(), enc.value().size());
    ASSERT_TRUE(dec.is_ok());
    EXPECT_TRUE(dec.value().payload.empty());
}

TEST(WalRecord, LargePayload) {
    Bytes big(4 * 1024 * 1024);
    for (size_t i = 0; i < big.size(); ++i) big[i] = static_cast<uint8_t>(i * 7);
    auto enc = encode_wal_record(1, WalRecordType::Write, big);
    ASSERT_TRUE(enc.is_ok());
    auto dec = decode_wal_record(enc.value().data(), enc.value().size());
    ASSERT_TRUE(dec.is_ok());
    EXPECT_EQ(dec.value().payload, big);
    EXPECT_EQ(encode_wal_record(1, WalRecordType::Write, Bytes(WAL_MAX_PAYLOAD + 1)).error(),
              E::ERR_RESOURCE_LIMIT);
}

TEST(WalRecord, BadLengthFieldsRejected) {
    Bytes zero{0, 0, 0, 0, 1, 2, 3};
    EXPECT_EQ(decode_wal_record_ex(zero.data(), zero.size()).status, WalDecodeStatus::BadLength);
    Bytes small{5, 0, 0, 0, 1, 2, 3, 4, 5};
    EXPECT_EQ(decode_wal_record_ex(small.data(), small.size()).status, WalDecodeStatus::BadLength);
    Bytes huge{0xFF, 0xFF, 0xFF, 0xFF};
    EXPECT_EQ(decode_wal_record_ex(huge.data(), huge.size()).status, WalDecodeStatus::BadLength);
}

TEST(WalRecord, SegmentNames) {
    EXPECT_EQ(wal_segment_name(1), "wal_00000000000000000001.log");
    uint64_t v = 0;
    EXPECT_TRUE(parse_wal_segment_name("wal_00000000000000012345.log", &v));
    EXPECT_EQ(v, 12345u);
    for (const char* bad : {"wal_1.log", "wal_0000000000000000000x.log", "snapshot_00000000000000000001.dat",
                            "wal_00000000000000000001.log.tmp", "", "wal_99999999999999999999.log"}) {
        EXPECT_FALSE(parse_wal_segment_name(bad, &v)) << bad;
    }
}

// --- Appending (MFS-054) ---

namespace {
struct Wfx {
    TempDir dir;
    PosixIoEnv posix{SyncMode::None};
    FaultIoEnv io{posix};
    std::string path = dir.file("wal_00000000000000000001.log");
};

std::vector<WalRecord> read_all(const Bytes& file) {
    std::vector<WalRecord> out;
    size_t off = 0;
    while (off < file.size()) {
        size_t used = 0;
        auto r = decode_wal_record(file.data() + off, file.size() - off, &used);
        if (r.is_err()) break;
        out.push_back(r.take_value());
        off += used;
    }
    return out;
}
}  // namespace

TEST(WalWriterTest, AppendSingleRecord) {
    Wfx x;
    WalWriter w(x.io, x.path);
    ASSERT_TRUE(w.open().is_ok());
    EXPECT_EQ(w.current_seq(), 0u);
    auto seq = w.append(WalRecordType::Mkdir, bytes_of("/a"));
    ASSERT_TRUE(seq.is_ok());
    EXPECT_EQ(seq.value(), 1u);
    EXPECT_EQ(w.current_seq(), 1u);
    EXPECT_EQ(w.next_seq(), 2u);
    EXPECT_EQ(w.size(), slurp(x.path).size());
}

TEST(WalWriterTest, AppendMultipleRecords) {
    Wfx x;
    WalWriter w(x.io, x.path);
    ASSERT_TRUE(w.open(10).is_ok());
    for (int i = 0; i < 5; ++i) {
        auto seq = w.append(WalRecordType::Touch, bytes_of("/f" + std::to_string(i)));
        ASSERT_TRUE(seq.is_ok());
        EXPECT_EQ(seq.value(), 10u + i);   // strictly consecutive
    }
    EXPECT_EQ(w.first_seq(), 10u);
    EXPECT_EQ(w.current_seq(), 14u);
}

TEST(WalWriterTest, AppendAndReadBack) {
    Wfx x;
    WalWriter w(x.io, x.path);
    ASSERT_TRUE(w.open().is_ok());
    w.append(WalRecordType::Mkdir, bytes_of("one"));
    w.append(WalRecordType::Write, Bytes{0, 1, 2, 255});
    w.append(WalRecordType::Rm, {});
    auto recs = read_all(slurp(x.path));
    ASSERT_EQ(recs.size(), 3u);
    EXPECT_EQ(recs[0].seq, 1u);
    EXPECT_EQ(recs[0].type, WalRecordType::Mkdir);
    EXPECT_EQ(recs[0].payload, bytes_of("one"));
    EXPECT_EQ(recs[1].payload, (Bytes{0, 1, 2, 255}));
    EXPECT_EQ(recs[2].seq, 3u);
    EXPECT_TRUE(recs[2].payload.empty());
}

TEST(WalWriterTest, AppendWithSync) {
    Wfx x;
    WalWriter w(x.io, x.path);
    ASSERT_TRUE(w.open().is_ok());
    x.io.reset_counters();
    for (int i = 0; i < 4; ++i) {
        w.append(WalRecordType::Touch, bytes_of("/x"));
        EXPECT_EQ(x.io.sync_calls(), static_cast<uint64_t>(i + 1)) << "every append must be synced";
    }
}

TEST(WalWriterTest, AppendLargePayload) {
    Wfx x;
    WalWriter w(x.io, x.path);
    ASSERT_TRUE(w.open().is_ok());
    Bytes big(3 * 1024 * 1024, 0x5A);
    ASSERT_TRUE(w.append(WalRecordType::Write, big).is_ok());
    auto recs = read_all(slurp(x.path));
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].payload, big);
}

TEST(WalWriterTest, ReopenResumesAndTruncatesTail) {
    Wfx x;
    uint64_t good_size;
    {
        WalWriter w(x.io, x.path);
        ASSERT_TRUE(w.open().is_ok());
        w.append(WalRecordType::Touch, bytes_of("/a"));
        w.append(WalRecordType::Touch, bytes_of("/b"));
        good_size = w.size();
    }
    // Append garbage (a torn record), as a crash would leave.
    {
        Bytes data = slurp(x.path);
        data.insert(data.end(), {9, 9, 9, 9, 9});
        minifs_test::spit(x.path, data);
    }
    WalWriter w(x.io, x.path);
    ASSERT_TRUE(w.open(3, good_size).is_ok());
    EXPECT_EQ(slurp(x.path).size(), good_size);           // garbage removed
    ASSERT_TRUE(w.append(WalRecordType::Touch, bytes_of("/c")).is_ok());
    auto recs = read_all(slurp(x.path));
    ASSERT_EQ(recs.size(), 3u);
    EXPECT_EQ(recs[2].seq, 3u);
}

TEST(WalWriterTest, NewFileSyncsDirectory) {
    Wfx x;
    x.io.reset_counters();
    WalWriter w(x.io, x.path);
    ASSERT_TRUE(w.open().is_ok());
    // open() = create(1) + truncate(2) + sync(3) + sync_dir(4): the directory entry
    // is made durable, not just the file contents.
    EXPECT_GE(x.io.mutating_ops(), 4u);
    EXPECT_GE(x.io.sync_calls(), 1u);
}

TEST(WalWriterTest, FailedAppendLeavesNoTraceAndRecovers) {
    Wfx x;
    WalWriter w(x.io, x.path);
    ASSERT_TRUE(w.open().is_ok());
    ASSERT_TRUE(w.append(WalRecordType::Touch, bytes_of("/ok1")).is_ok());
    const uint64_t size_before = w.size();

    x.io.fail_write_number(1);
    EXPECT_EQ(w.append(WalRecordType::Touch, bytes_of("/lost")).error(), E::ERR_IO_ERROR);
    EXPECT_EQ(w.current_seq(), 1u);                        // sequence not consumed
    EXPECT_EQ(slurp(x.path).size(), size_before);
    EXPECT_FALSE(w.broken());

    auto seq = w.append(WalRecordType::Touch, bytes_of("/ok2"));
    ASSERT_TRUE(seq.is_ok());
    EXPECT_EQ(seq.value(), 2u);
    auto recs = read_all(slurp(x.path));
    ASSERT_EQ(recs.size(), 2u);
    EXPECT_EQ(recs[1].payload, bytes_of("/ok2"));
}

TEST(WalWriterTest, SyncFailureBreaksTheWriter) {
    Wfx x;
    WalWriter w(x.io, x.path);
    ASSERT_TRUE(w.open().is_ok());
    x.io.reset_counters();
    x.io.fail_sync_number(1);
    EXPECT_EQ(w.append(WalRecordType::Touch, bytes_of("/a")).error(), E::ERR_IO_ERROR);
    EXPECT_TRUE(w.broken());
    EXPECT_EQ(w.append(WalRecordType::Touch, bytes_of("/b")).error(), E::ERR_IO_ERROR);  // fail-stop
    EXPECT_EQ(slurp(x.path).size(), 0u);   // the unconfirmed record was rolled back
}

TEST(WalWriterTest, AppendBeforeOpenFails) {
    Wfx x;
    WalWriter w(x.io, x.path);
    EXPECT_EQ(w.append(WalRecordType::Touch, {}).error(), E::ERR_INTERNAL);
}
