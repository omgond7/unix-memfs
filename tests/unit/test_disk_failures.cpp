// Disk-full and write-failure behaviour (MFS-064).
#include <gtest/gtest.h>

#include "storage_harness.h"

using namespace minifs;
using namespace minifs_test;
using E = ErrorCode;
using Bytes = std::vector<uint8_t>;

namespace {
struct Dfx {
    TempDir dir;
    PosixIoEnv posix{SyncMode::None};
    FaultIoEnv io{posix};
    std::vector<Request> ops = sample_ops();
    StorageConfig cfg(uint64_t every = 1000) const { return config_for(dir.path(), every); }
};
}  // namespace

TEST(DiskFailures, WalWriteFailsNoCommit) {
    Dfx x;
    auto live = open_live(x.io, x.cfg()).take_value();
    ASSERT_TRUE(live.run(x.ops[0]).is_ok());
    const auto before = exact_state(live.fs);

    x.io.reset_counters();
    x.io.fail_write_number(1);
    EXPECT_EQ(live.run(x.ops[1]).error(), E::ERR_IO_ERROR);
    EXPECT_EQ(exact_state(live.fs), before);          // not applied
    EXPECT_EQ(live.engine->last_seq(), 1u);           // sequence number not consumed
    EXPECT_FALSE(live.engine->wal_broken());

    // The very next mutation works, and the log has no hole where the failed one was.
    ASSERT_TRUE(live.run(x.ops[1]).is_ok());
    EXPECT_EQ(live.engine->last_seq(), 2u);
    PosixIoEnv reader(SyncMode::None);
    RecoveryEngine rec(reader, x.dir.path());
    auto r = rec.recover();
    ASSERT_TRUE(r.is_ok());
    EXPECT_EQ(exact_state(r.value().fs), exact_state(live.fs));
    EXPECT_FALSE(r.value().report.torn_tail_discarded);
}

TEST(DiskFailures, SnapshotWriteFailsOldPreserved) {
    Dfx x;
    auto live = open_live(x.io, x.cfg(4)).take_value();
    for (size_t i = 0; i < 4; ++i) live.run(x.ops[i]);               // snapshot at 4
    const Bytes old_snapshot = slurp(x.dir.file(snapshot_file_name(4)));
    ASSERT_FALSE(old_snapshot.empty());
    for (size_t i = 4; i < 7; ++i) live.run(x.ops[i]);

    for (int which : {0, 1}) {
        x.io.reset_counters();
        if (which == 0) x.io.fail_write_number(1); else x.io.set_disk_capacity(100);
        EXPECT_TRUE(live.engine->checkpoint(live.fs).is_err()) << which;
        x.io.clear_faults();
        EXPECT_EQ(live.engine->last_checkpoint_error(), E::ERR_IO_ERROR);
        EXPECT_EQ(slurp(x.dir.file(snapshot_file_name(4))), old_snapshot) << which;   // untouched
        for (const auto& n : list_names(x.posix, x.dir.path())) EXPECT_NE(n, SNAPSHOT_TMP_NAME) << which;
    }
    // The WAL kept everything; recovery still gets the full state.
    PosixIoEnv reader(SyncMode::None);
    RecoveryEngine rec(reader, x.dir.path());
    auto r = rec.recover();
    ASSERT_TRUE(r.is_ok());
    EXPECT_EQ(r.value().report.snapshot_seq, 4u);
    EXPECT_EQ(exact_state(r.value().fs), exact_state(live.fs));
    // And once the disk recovers, the checkpoint succeeds.
    EXPECT_TRUE(live.engine->checkpoint(live.fs).is_ok());
    EXPECT_EQ(live.engine->last_snapshot_seq(), 7u);
}

TEST(DiskFailures, SyncFailsReturnsError) {
    Dfx x;
    auto live = open_live(x.io, x.cfg()).take_value();
    live.run(x.ops[0]);
    const auto before = exact_state(live.fs);

    x.io.reset_counters();
    x.io.fail_sync_number(1);
    EXPECT_EQ(live.run(x.ops[1]).error(), E::ERR_IO_ERROR);         // propagated to the caller
    EXPECT_EQ(exact_state(live.fs), before);                         // and not applied

    // After a failed fsync the kernel's view of the file is unknowable, so the log
    // fails-stop: nothing more is accepted until a restart re-validates it.
    EXPECT_TRUE(live.engine->wal_broken());
    EXPECT_EQ(live.run(x.ops[2]).error(), E::ERR_IO_ERROR);
    EXPECT_EQ(exact_state(live.fs), before);

    auto after = open_live(x.posix, x.cfg());
    ASSERT_TRUE(after.is_ok());
    EXPECT_EQ(shape(after.value().fs), shape(reference_after(x.ops, 1)));
    EXPECT_TRUE(after.value().run(x.ops[1]).is_ok());                // healthy again
}

TEST(DiskFailures, DiskFullDuringAppend) {
    Dfx x;
    auto live = open_live(x.io, x.cfg()).take_value();
    live.run(x.ops[0]);
    live.run(x.ops[1]);
    const uint64_t good_size = slurp(live.engine->wal_path()).size();

    // Only part of the next record fits: a short write, then ENOSPC.
    x.io.reset_counters();
    x.io.set_disk_capacity(11);
    EXPECT_EQ(live.run(x.ops[2]).error(), E::ERR_IO_ERROR);
    x.io.clear_faults();

    // The partial record was rolled back: the file is byte-for-byte what it was.
    EXPECT_EQ(slurp(live.engine->wal_path()).size(), good_size);
    EXPECT_FALSE(live.engine->wal_broken());

    // Space is available again; the operation retried and everything lines up.
    ASSERT_TRUE(live.run(x.ops[2]).is_ok());
    PosixIoEnv reader(SyncMode::None);
    RecoveryEngine rec(reader, x.dir.path());
    auto r = rec.recover();
    ASSERT_TRUE(r.is_ok());
    EXPECT_FALSE(r.value().report.torn_tail_discarded);
    EXPECT_EQ(exact_state(r.value().fs), exact_state(live.fs));
}

TEST(DiskFailures, DiskFullAndRollbackFailsThenRestartRepairs) {
    Dfx x;
    auto live = open_live(x.io, x.cfg()).take_value();
    live.run(x.ops[0]);
    x.io.reset_counters();
    x.io.set_disk_capacity(9);
    x.io.fail_truncate_number(1);                       // even the clean-up fails
    EXPECT_FALSE(live.run(x.ops[1]).is_ok());
    EXPECT_TRUE(live.engine->wal_broken());             // so the writer stops accepting data
    x.io.clear_faults();
    EXPECT_FALSE(live.run(x.ops[2]).is_ok());

    // The garbage tail is cut off by recovery at the next start.
    auto after = open_live(x.posix, x.cfg());
    ASSERT_TRUE(after.is_ok());
    EXPECT_TRUE(after.value().engine->recovery_report().torn_tail_discarded);
    EXPECT_EQ(shape(after.value().fs), shape(reference_after(x.ops, 1)));
}

TEST(DiskFailures, FailedMutationStillAnswersCleanlyForValidationErrors) {
    Dfx x;
    auto live = open_live(x.io, x.cfg()).take_value();
    live.run(MkdirRequest{"/d"});
    EXPECT_EQ(live.run(MkdirRequest{"/d"}).error(), E::ERR_ALREADY_EXISTS);   // not an I/O error
    x.io.fail_write_number(1);
    EXPECT_EQ(live.run(MkdirRequest{"/e"}).error(), E::ERR_IO_ERROR);          // an I/O error
    EXPECT_FALSE(live.fs.resolve_path("/e").is_ok());
}

TEST(DiskFailures, OpenFailsWhenTheDirectoryCannotBeCreated) {
    Dfx x;
    x.io.crash_now();
    StorageEngine e(x.io, x.cfg());
    EXPECT_TRUE(e.open().is_err());
    EXPECT_FALSE(e.detail().empty());
}

TEST(DiskFailures, ReadOnlyViewOfUnreadableFilesFailsSafely) {
    Dfx x;
    { auto live = open_live(x.posix, x.cfg()).take_value(); live.run(x.ops[0]); }
    FaultIoEnv io(x.posix);
    io.crash_now();      // every read fails
    StorageEngine e(io, x.cfg());
    EXPECT_TRUE(e.open().is_err());                      // must not pretend the state is empty
}
