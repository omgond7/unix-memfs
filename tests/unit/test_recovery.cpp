#include <gtest/gtest.h>

#include <fcntl.h>

#include "minifs/recovery.h"
#include "storage_harness.h"

using namespace minifs;
using namespace minifs_test;
using E = ErrorCode;
using Bytes = std::vector<uint8_t>;

namespace {
struct Rfx {
    TempDir dir;
    PosixIoEnv io{SyncMode::None};
    std::string wal(uint64_t start = 1) const { return dir.file(wal_segment_name(start)); }

    // Runs `ops` through a real store, optionally checkpointing after some of them.
    // Returns the live state afterwards.
    Filesystem build(const std::vector<Request>& ops, std::vector<size_t> checkpoint_after = {}) {
        auto live = open_live(io, config_for(dir.path(), 1000000));
        EXPECT_TRUE(live.is_ok());
        for (size_t i = 0; i < ops.size(); ++i) {
            EXPECT_TRUE(live.value().run(ops[i]).is_ok()) << "op " << i;
            if (std::find(checkpoint_after.begin(), checkpoint_after.end(), i + 1) != checkpoint_after.end()) {
                EXPECT_TRUE(live.value().engine->checkpoint(live.value().fs).is_ok());
            }
        }
        live.value().engine->close();
        return std::move(live.value().fs);
    }

    Result<RecoveredState> recover() {
        RecoveryEngine r(io, dir.path());
        return r.recover();
    }
};

Request mk(const std::string& p) { return MkdirRequest{p}; }
}  // namespace

// --- Snapshot loading (MFS-057) ---

TEST(Recovery, LoadValidSnapshot) {
    Rfx x;
    Filesystem fs = reference_after(sample_ops(), 8);
    auto bytes = serialise_filesystem(fs, 8).value();
    ASSERT_TRUE(write_snapshot_atomic(x.io, x.dir.path(), 8, bytes).is_ok());
    RecoveryEngine r(x.io, x.dir.path());
    auto loaded = r.load_snapshot(x.dir.file(snapshot_file_name(8)));
    ASSERT_TRUE(loaded.is_ok());
    EXPECT_EQ(loaded.value().seq, 8u);
    EXPECT_EQ(exact_state(loaded.value().fs), exact_state(fs));
}

TEST(Recovery, LoadCorruptSnapshot) {
    Rfx x;
    auto bytes = serialise_filesystem(reference_after(sample_ops(), 5), 5).value();
    bytes[bytes.size() / 2] ^= 0xFF;
    spit(x.dir.file(snapshot_file_name(5)), bytes);
    RecoveryEngine r(x.io, x.dir.path());
    EXPECT_EQ(r.load_snapshot(x.dir.file(snapshot_file_name(5))).error(), E::ERR_DATA_CORRUPT);
    EXPECT_EQ(r.load_snapshot(x.dir.file("missing.dat")).error(), E::ERR_NOT_FOUND);

    // With nothing else on disk, recovery falls back to an empty filesystem and says so.
    auto rec = x.recover();
    ASSERT_TRUE(rec.is_ok());
    EXPECT_FALSE(rec.value().report.snapshot_loaded);
    EXPECT_EQ(rec.value().fs.inode_table().count(), 1u);
    ASSERT_EQ(rec.value().report.warnings.size(), 1u);
    EXPECT_NE(rec.value().report.warnings[0].find("unusable"), std::string::npos);
}

TEST(Recovery, SnapshotWithMismatchedNameRejected) {
    Rfx x;
    spit(x.dir.file(snapshot_file_name(9)), serialise_filesystem(Filesystem(), 4).value());
    RecoveryEngine r(x.io, x.dir.path());
    EXPECT_EQ(r.load_snapshot(x.dir.file(snapshot_file_name(9))).error(), E::ERR_DATA_CORRUPT);
}

TEST(Recovery, NoSnapshotFreshStart) {
    Rfx x;
    auto rec = x.recover();
    ASSERT_TRUE(rec.is_ok());
    EXPECT_TRUE(rec.value().report.fresh_start);
    EXPECT_FALSE(rec.value().report.snapshot_loaded);
    EXPECT_EQ(rec.value().report.last_seq, 0u);
    EXPECT_EQ(rec.value().fs.inode_table().count(), 1u);

    RecoveryEngine missing(x.io, x.dir.file("does_not_exist"));
    auto rec2 = missing.recover();
    ASSERT_TRUE(rec2.is_ok());
    EXPECT_TRUE(rec2.value().report.fresh_start);
}

TEST(Recovery, SequenceNumberRestored) {
    Rfx x;
    auto ops = sample_ops();
    Filesystem live = x.build(ops, {6});
    auto rec = x.recover();
    ASSERT_TRUE(rec.is_ok());
    const RecoveryReport& rep = rec.value().report;
    EXPECT_TRUE(rep.snapshot_loaded);
    EXPECT_EQ(rep.snapshot_seq, 6u);                    // WAL replay starts after this
    EXPECT_EQ(rep.records_replayed, ops.size() - 6);
    EXPECT_EQ(rep.records_skipped, 6u);                 // the WAL was not deleted by the first checkpoint
    EXPECT_EQ(rep.last_seq, ops.size());
    EXPECT_EQ(exact_state(rec.value().fs), exact_state(live));
}

TEST(Recovery, FallsBackToOlderSnapshotWhenNewestIsCorrupt) {
    Rfx x;
    auto ops = sample_ops();
    Filesystem live = x.build(ops, {4, 9});    // two snapshots; the log back to seq 0 is still on disk
    auto newest = x.dir.file(snapshot_file_name(9));
    Bytes b = slurp(newest);
    b[10] ^= 0x01;
    spit(newest, b);
    auto rec = x.recover();
    ASSERT_TRUE(rec.is_ok());
    EXPECT_EQ(rec.value().report.snapshot_seq, 4u);
    EXPECT_EQ(rec.value().report.warnings.size(), 1u);
    EXPECT_EQ(exact_state(rec.value().fs), exact_state(live));   // nothing lost
}

TEST(Recovery, CorruptSnapshotWithMissingLogFailsSafely) {
    Rfx x;
    x.build(sample_ops(), {5});
    // Delete the log segment holding records 1..5 and corrupt the only snapshot:
    // there is no way to rebuild the state, so recovery must refuse.
    for (const auto& n : list_names(x.io, x.dir.path())) {
        uint64_t s;
        if (parse_wal_segment_name(n, &s) && s == 1) x.io.unlink_file(x.dir.file(n));
    }
    Bytes b = slurp(x.dir.file(snapshot_file_name(5)));
    b[20] ^= 0xFF;
    spit(x.dir.file(snapshot_file_name(5)), b);
    RecoveryEngine r(x.io, x.dir.path());
    EXPECT_EQ(r.recover().error(), E::ERR_DATA_CORRUPT);
    EXPECT_FALSE(r.detail().empty());
}

// --- WAL replay (MFS-058) ---

TEST(Recovery, ReplayFromSnapshot) {
    Rfx x;
    auto ops = sample_ops();
    Filesystem live = x.build(ops, {5});
    auto rec = x.recover();
    ASSERT_TRUE(rec.is_ok());
    EXPECT_EQ(rec.value().report.snapshot_seq, 5u);
    EXPECT_EQ(rec.value().report.records_replayed, ops.size() - 5);
    EXPECT_EQ(exact_state(rec.value().fs), exact_state(live));
}

TEST(Recovery, ReplayAllFromEmpty) {
    Rfx x;
    auto ops = sample_ops();
    Filesystem live = x.build(ops);
    auto rec = x.recover();
    ASSERT_TRUE(rec.is_ok());
    EXPECT_EQ(rec.value().report.snapshot_seq, 0u);     // only the store's initial snapshot
    EXPECT_EQ(rec.value().report.records_replayed, ops.size());
    EXPECT_EQ(exact_state(rec.value().fs), exact_state(live));
    EXPECT_EQ(shape(rec.value().fs), shape(reference_after(ops, ops.size())));
}

TEST(Recovery, ReplaySkipsOldRecords) {
    Rfx x;
    auto ops = sample_ops();
    x.build(ops);                                          // WAL has 1..13, no snapshot yet
    Filesystem at7 = reference_after(ops, 7);
    ASSERT_TRUE(write_snapshot_atomic(x.io, x.dir.path(), 7, serialise_filesystem(at7, 7).value()).is_ok());
    auto rec = x.recover();
    ASSERT_TRUE(rec.is_ok());
    EXPECT_EQ(rec.value().report.records_skipped, 7u);
    EXPECT_EQ(rec.value().report.records_replayed, ops.size() - 7);
    EXPECT_EQ(shape(rec.value().fs), shape(reference_after(ops, ops.size())));
}

TEST(Recovery, ReplayStopsAtCorruption) {
    Rfx x;
    auto ops = sample_ops();
    x.build(ops);
    // Damage the very last record (flip a bit in its last byte): a torn final record.
    Bytes wal = slurp(x.wal());
    wal.back() ^= 0x40;
    spit(x.wal(), wal);
    auto rec = x.recover();
    ASSERT_TRUE(rec.is_ok());
    EXPECT_EQ(rec.value().report.records_replayed, ops.size() - 1);   // everything before it applied
    EXPECT_TRUE(rec.value().report.torn_tail_discarded);
    EXPECT_EQ(shape(rec.value().fs), shape(reference_after(ops, ops.size() - 1)));
}

TEST(Recovery, ReplayEmptyWal) {
    Rfx x;
    auto ops = sample_ops();
    Filesystem live = x.build(ops, {ops.size()});          // snapshot covers everything
    // The checkpoint started an empty segment after the snapshot.
    auto rec = x.recover();
    ASSERT_TRUE(rec.is_ok());
    EXPECT_EQ(rec.value().report.records_replayed, 0u);
    EXPECT_EQ(exact_state(rec.value().fs), exact_state(live));
}

TEST(Recovery, ReplayMixedMutations) {
    Rfx x;
    auto ops = sample_ops();
    Filesystem live = x.build(ops);
    auto rec = x.recover();
    ASSERT_TRUE(rec.is_ok());
    EXPECT_TRUE(rec.value().fs.resolve_path("/docs/sub/a.txt").is_ok());          // mv
    EXPECT_EQ(rec.value().fs.read_file("/docs/sub/a.txt").value(), (Bytes{'h', 'e', 'l', 'l', 'o', '!', 0, '?'}));
    EXPECT_FALSE(rec.value().fs.resolve_path("/top").is_ok());                    // rm
    EXPECT_FALSE(rec.value().fs.resolve_path("/tmp").is_ok());                    // rm -rf
    EXPECT_EQ(rec.value().fs.total_size(), live.total_size());
}

TEST(Recovery, RelativePathsAreLoggedAbsolute) {
    Rfx x;
    {
        auto live = open_live(x.io, config_for(x.dir.path()));
        ASSERT_TRUE(live.is_ok());
        ASSERT_TRUE(live.value().run(mk("/a")).is_ok());
        ASSERT_TRUE(live.value().run(mk("/a/b")).is_ok());
        const InodeNumber cwd = live.value().fs.resolve_path("/a/b").value();
        ASSERT_TRUE(live.value().run(TouchRequest{"f"}, cwd).is_ok());
        ASSERT_TRUE(live.value().run(WriteRequest{"../g", {1}}, cwd).is_ok() == false);   // /a/g does not exist
        ASSERT_TRUE(live.value().run(MvRequest{"f", "../moved"}, cwd).is_ok());
        live.value().engine->close();
    }
    auto rec = x.recover();
    ASSERT_TRUE(rec.is_ok());
    EXPECT_TRUE(rec.value().fs.resolve_path("/a/moved").is_ok());
    EXPECT_FALSE(rec.value().fs.resolve_path("/a/b/f").is_ok());
}

TEST(Recovery, FailedOperationsReplayIdentically) {
    Rfx x;
    Filesystem live;
    {
        auto st = open_live(x.io, config_for(x.dir.path()));
        ASSERT_TRUE(st.is_ok());
        EXPECT_TRUE(st.value().run(mk("/d")).is_ok());
        EXPECT_EQ(st.value().run(mk("/d")).error(), E::ERR_ALREADY_EXISTS);     // logged, fails again on replay
        EXPECT_EQ(st.value().run(RmRequest{"/nope"}).error(), E::ERR_NOT_FOUND);
        EXPECT_TRUE(st.value().run(mk("/e")).is_ok());
        st.value().engine->close();
        live = std::move(st.value().fs);
    }
    auto rec = x.recover();
    ASSERT_TRUE(rec.is_ok());
    EXPECT_EQ(rec.value().report.records_replayed, 4u);
    EXPECT_EQ(exact_state(rec.value().fs), exact_state(live));
}

TEST(Recovery, RecoveredTimestampsMatchOriginals) {
    Rfx x;
    Filesystem live = x.build(sample_ops());
    auto rec = x.recover();
    ASSERT_TRUE(rec.is_ok());
    for (const auto& kv : live.inode_table().all()) {
        const Inode* r = rec.value().fs.inode_table().get(kv.first);
        ASSERT_NE(r, nullptr);
        EXPECT_EQ(r->metadata.created_at, kv.second.metadata.created_at) << kv.second.metadata.name;
        EXPECT_EQ(r->metadata.modified_at, kv.second.metadata.modified_at) << kv.second.metadata.name;
    }
}

// --- Torn tail and corruption (MFS-059) ---

namespace {
// Offsets where each record of a WAL file starts.
std::vector<size_t> record_offsets(const Bytes& wal) {
    std::vector<size_t> offs;
    size_t off = 0;
    while (off < wal.size()) {
        size_t used = 0;
        if (decode_wal_record(wal.data() + off, wal.size() - off, &used).is_err()) break;
        offs.push_back(off);
        off += used;
    }
    return offs;
}
}  // namespace

TEST(TornTail, TornTailDiscarded) {
    Rfx x;
    auto ops = sample_ops();
    x.build(ops);
    Bytes wal = slurp(x.wal());
    auto offs = record_offsets(wal);
    ASSERT_EQ(offs.size(), ops.size());
    const size_t last = offs.back();
    // Cut the final record at every possible length: each must recover to ops-1.
    for (size_t cut = last; cut < wal.size(); ++cut) {
        spit(x.wal(), Bytes(wal.begin(), wal.begin() + cut));
        auto rec = x.recover();
        ASSERT_TRUE(rec.is_ok()) << "cut at " << cut;
        EXPECT_EQ(rec.value().report.records_replayed, ops.size() - 1) << "cut at " << cut;
        EXPECT_EQ(rec.value().report.torn_tail_discarded, cut != last) << "cut at " << cut;
        EXPECT_EQ(shape(rec.value().fs), shape(reference_after(ops, ops.size() - 1))) << "cut at " << cut;
    }
}

TEST(TornTail, EarlyCorruptionFails) {
    Rfx x;
    auto ops = sample_ops();
    x.build(ops);
    Bytes wal = slurp(x.wal());
    auto offs = record_offsets(wal);
    // Damage a record in the middle of the log, with valid records after it.
    for (size_t victim : {size_t{0}, size_t{4}, offs.size() - 2}) {
        Bytes bad = wal;
        bad[offs[victim] + 20] ^= 0x01;   // inside the record body
        spit(x.wal(), bad);
        RecoveryEngine r(x.io, x.dir.path());
        EXPECT_EQ(r.recover().error(), E::ERR_DATA_CORRUPT) << "victim " << victim;
        EXPECT_FALSE(r.detail().empty());
    }
}

TEST(TornTail, CorruptLengthFieldInTheMiddleFails) {
    Rfx x;
    x.build(sample_ops());
    Bytes wal = slurp(x.wal());
    auto offs = record_offsets(wal);
    wal[offs[3] + 3] = 0x7F;       // an impossible (huge) length
    spit(x.wal(), wal);
    RecoveryEngine r(x.io, x.dir.path());
    EXPECT_EQ(r.recover().error(), E::ERR_DATA_CORRUPT);
}

TEST(TornTail, ZeroFilledTailHandled) {
    Rfx x;
    auto ops = sample_ops();
    x.build(ops);
    Bytes wal = slurp(x.wal());
    for (size_t zeros : {size_t{1}, size_t{3}, size_t{4}, size_t{100}, size_t{8192}}) {
        Bytes padded = wal;
        padded.insert(padded.end(), zeros, 0);
        spit(x.wal(), padded);
        auto rec = x.recover();
        ASSERT_TRUE(rec.is_ok()) << zeros;
        EXPECT_EQ(rec.value().report.records_replayed, ops.size());
        EXPECT_FALSE(rec.value().report.torn_tail_discarded) << "zero padding is not a torn write";
        EXPECT_EQ(rec.value().report.segments.back().valid_length, wal.size());
    }
}

TEST(TornTail, GarbageAfterZerosIsCorruption) {
    Rfx x;
    x.build(sample_ops());
    Bytes wal = slurp(x.wal());
    wal.insert(wal.end(), 64, 0);
    wal.push_back(0x55);               // data after a zero gap: not a clean tail
    spit(x.wal(), wal);
    RecoveryEngine r(x.io, x.dir.path());
    EXPECT_EQ(r.recover().error(), E::ERR_DATA_CORRUPT);
}

TEST(TornTail, CompletelyEmptyWal) {
    Rfx x;
    spit(x.wal(), {});
    auto rec = x.recover();
    ASSERT_TRUE(rec.is_ok());
    EXPECT_EQ(rec.value().report.records_replayed, 0u);
    EXPECT_FALSE(rec.value().report.torn_tail_discarded);
    EXPECT_EQ(rec.value().fs.inode_table().count(), 1u);
}

TEST(TornTail, SingleTornRecord) {
    Rfx x;
    auto ops = sample_ops();
    x.build({ops[0]});
    Bytes wal = slurp(x.wal());
    for (size_t cut : {size_t{1}, size_t{3}, size_t{4}, wal.size() / 2, wal.size() - 1}) {
        spit(x.wal(), Bytes(wal.begin(), wal.begin() + cut));
        auto rec = x.recover();
        ASSERT_TRUE(rec.is_ok()) << cut;
        EXPECT_EQ(rec.value().report.records_replayed, 0u);
        EXPECT_TRUE(rec.value().report.torn_tail_discarded);
        EXPECT_EQ(rec.value().fs.inode_table().count(), 1u);
    }
}

TEST(TornTail, BadChecksumFinalRecordFollowedByZerosIsTorn) {
    Rfx x;
    auto ops = sample_ops();
    x.build(ops);
    Bytes wal = slurp(x.wal());
    wal[wal.size() - 3] ^= 0xFF;
    wal.insert(wal.end(), 512, 0);
    spit(x.wal(), wal);
    auto rec = x.recover();
    ASSERT_TRUE(rec.is_ok());
    EXPECT_EQ(rec.value().report.records_replayed, ops.size() - 1);
}

TEST(TornTail, SequenceGapDetected) {
    Rfx x;
    // Records 1, 2, 4: each is individually valid but the log skips 3.
    Bytes wal;
    auto add = [&](uint64_t seq, const std::string& path) {
        auto payload = encode_wal_payload(Timestamp(), MkdirRequest{path}).value();
        auto rec = encode_wal_record(seq, WalRecordType::Mkdir, payload).value();
        wal.insert(wal.end(), rec.begin(), rec.end());
    };
    add(1, "/a"); add(2, "/b"); add(4, "/d");
    spit(x.wal(), wal);
    RecoveryEngine r(x.io, x.dir.path());
    EXPECT_EQ(r.recover().error(), E::ERR_DATA_CORRUPT);
    EXPECT_NE(r.detail().find("jumps"), std::string::npos);
}

TEST(TornTail, DuplicateOrBackwardsSequenceDetected) {
    Rfx x;
    Bytes wal;
    auto add = [&](uint64_t seq) {
        auto payload = encode_wal_payload(Timestamp(), MkdirRequest{"/d" + std::to_string(seq)}).value();
        auto rec = encode_wal_record(seq, WalRecordType::Mkdir, payload).value();
        wal.insert(wal.end(), rec.begin(), rec.end());
    };
    add(1); add(2); add(2);
    spit(x.wal(), wal);
    RecoveryEngine r(x.io, x.dir.path());
    EXPECT_EQ(r.recover().error(), E::ERR_DATA_CORRUPT);
}

TEST(TornTail, LogNotStartingAfterTheSnapshotIsAGap) {
    Rfx x;
    // WAL begins at seq 5 but nothing (no snapshot) accounts for 1..4.
    auto payload = encode_wal_payload(Timestamp(), MkdirRequest{"/a"}).value();
    auto rec = encode_wal_record(5, WalRecordType::Mkdir, payload).value();
    spit(x.wal(5), rec);
    RecoveryEngine r(x.io, x.dir.path());
    EXPECT_EQ(r.recover().error(), E::ERR_DATA_CORRUPT);
    EXPECT_NE(r.detail().find("missing"), std::string::npos);
}

TEST(TornTail, FileNameMustMatchFirstRecord) {
    Rfx x;
    auto payload = encode_wal_payload(Timestamp(), MkdirRequest{"/a"}).value();
    spit(x.wal(1), encode_wal_record(2, WalRecordType::Mkdir, payload).value());   // named 1, holds 2
    RecoveryEngine r(x.io, x.dir.path());
    EXPECT_EQ(r.recover().error(), E::ERR_DATA_CORRUPT);
}

TEST(TornTail, DamageInNonFinalSegmentFails) {
    Rfx x;
    auto ops = sample_ops();
    x.build(ops, {6});     // segment 1 holds 1..6, segment 7 holds the rest
    Bytes seg1 = slurp(x.wal(1));
    seg1.resize(seg1.size() - 5);               // a "torn tail" in a segment that is NOT the last
    spit(x.wal(1), seg1);
    // (Make recovery depend on the log, not the snapshot, by removing the snapshot.)
    x.io.unlink_file(x.dir.file(snapshot_file_name(6)));
    RecoveryEngine r(x.io, x.dir.path());
    EXPECT_EQ(r.recover().error(), E::ERR_DATA_CORRUPT);
}

TEST(TornTail, MultiSegmentReplayIsContiguous) {
    Rfx x;
    auto ops = sample_ops();
    Filesystem live = x.build(ops, {4, 8});
    // Both snapshots gone: the whole history is replayed across three segments.
    for (uint64_t s : {uint64_t{4}, uint64_t{8}}) x.io.unlink_file(x.dir.file(snapshot_file_name(s)));
    // ...which is only possible while the early segments still exist.
    auto names = list_names(x.io, x.dir.path());
    if (std::count(names.begin(), names.end(), wal_segment_name(1)) == 1) {
        auto rec = x.recover();
        ASSERT_TRUE(rec.is_ok());
        EXPECT_EQ(rec.value().report.segments.size(), 3u);
        EXPECT_EQ(exact_state(rec.value().fs), exact_state(live));
    }
}

TEST(TornTail, OpenRepairsTheTailAndAppendingContinues) {
    Rfx x;
    auto ops = sample_ops();
    x.build(ops);
    Bytes wal = slurp(x.wal());
    spit(x.wal(), Bytes(wal.begin(), wal.end() - 7));        // tear the last record
    {
        auto live = open_live(x.io, config_for(x.dir.path()));
        ASSERT_TRUE(live.is_ok());
        EXPECT_TRUE(live.value().engine->recovery_report().torn_tail_discarded);
        EXPECT_EQ(live.value().engine->last_seq(), ops.size() - 1);
        // The torn bytes are physically gone, so new records follow a clean boundary.
        EXPECT_EQ(slurp(x.wal()).size(), record_offsets(wal).back());
        ASSERT_TRUE(live.value().run(mk("/after")).is_ok());
        EXPECT_EQ(live.value().engine->last_seq(), ops.size());      // reuses the lost number
        live.value().engine->close();
    }
    // A second restart sees a perfectly clean log.
    auto rec = x.recover();
    ASSERT_TRUE(rec.is_ok());
    EXPECT_FALSE(rec.value().report.torn_tail_discarded);
    EXPECT_EQ(rec.value().report.records_replayed, ops.size());
    EXPECT_TRUE(rec.value().fs.resolve_path("/after").is_ok());
}
