#include <gtest/gtest.h>

#include <thread>

#include "storage_harness.h"

using namespace minifs;
using namespace minifs_test;
using E = ErrorCode;
using Bytes = std::vector<uint8_t>;

namespace {
std::vector<uint64_t> snapshots_in(IoEnv& io, const std::string& dir) {
    std::vector<uint64_t> v;
    for (const auto& n : list_names(io, dir)) { uint64_t s; if (parse_snapshot_file_name(n, &s)) v.push_back(s); }
    return v;
}
std::vector<uint64_t> segments_in(IoEnv& io, const std::string& dir) {
    std::vector<uint64_t> v;
    for (const auto& n : list_names(io, dir)) { uint64_t s; if (parse_wal_segment_name(n, &s)) v.push_back(s); }
    return v;
}
Request touch(int i) { return TouchRequest{"/f" + std::to_string(i)}; }
}  // namespace

// --- Checkpoints (MFS-060) ---

TEST(Checkpoint, CheckpointAfterNMutations) {
    TempDir dir;
    PosixIoEnv io(SyncMode::None);
    auto live = open_live(io, config_for(dir.path(), 5)).take_value();
    for (int i = 0; i < 4; ++i) live.run(touch(i));
    EXPECT_EQ(snapshots_in(io, dir.path()), std::vector<uint64_t>{0});   // only the initial one
    EXPECT_FALSE(live.engine->checkpoint_due());
    EXPECT_EQ(live.engine->mutations_since_checkpoint(), 4u);
    live.run(touch(4));                                   // the 5th mutation triggers it
    EXPECT_EQ((snapshots_in(io, dir.path())), (std::vector<uint64_t>{0, 5}));
    EXPECT_EQ(live.engine->mutations_since_checkpoint(), 0u);
    EXPECT_EQ(live.engine->last_snapshot_seq(), 5u);
    for (int i = 5; i < 10; ++i) live.run(touch(i));
    EXPECT_EQ((snapshots_in(io, dir.path())), (std::vector<uint64_t>{5, 10}));   // initial one rotated out
}

TEST(Checkpoint, WalDeletedAfterCheckpoint) {
    TempDir dir;
    PosixIoEnv io(SyncMode::None);
    auto live = open_live(io, config_for(dir.path(), 4)).take_value();
    for (int i = 0; i < 4; ++i) live.run(touch(i));
    // After the first checkpoint the log is kept: it is the fallback if that snapshot is bad.
    EXPECT_EQ((segments_in(io, dir.path())), (std::vector<uint64_t>{1, 5}));
    for (int i = 4; i < 8; ++i) live.run(touch(i));
    // Two snapshots exist now (4 and 8): everything up to the older one is obsolete.
    EXPECT_EQ((snapshots_in(io, dir.path())), (std::vector<uint64_t>{4, 8}));
    EXPECT_EQ((segments_in(io, dir.path())), (std::vector<uint64_t>{5, 9}));
    for (int i = 8; i < 12; ++i) live.run(touch(i));
    EXPECT_EQ((segments_in(io, dir.path())), (std::vector<uint64_t>{9, 13}));
}

TEST(Checkpoint, SnapshotRotation) {
    TempDir dir;
    PosixIoEnv io(SyncMode::None);
    auto live = open_live(io, config_for(dir.path(), 3)).take_value();
    for (int i = 0; i < 15; ++i) live.run(touch(i));
    EXPECT_EQ((snapshots_in(io, dir.path())), (std::vector<uint64_t>{12, 15}));   // only the last 2
    // No stale temp files.
    for (const auto& n : list_names(io, dir.path())) EXPECT_NE(n, "snapshot.tmp");
}

TEST(Checkpoint, KeepSnapshotsIsConfigurable) {
    TempDir dir;
    PosixIoEnv io(SyncMode::None);
    StorageConfig cfg = config_for(dir.path(), 2);
    cfg.keep_snapshots = 3;
    auto live = open_live(io, cfg).take_value();
    for (int i = 0; i < 12; ++i) live.run(touch(i));
    EXPECT_EQ((snapshots_in(io, dir.path())), (std::vector<uint64_t>{8, 10, 12}));
}

TEST(Checkpoint, RecoveryAfterCheckpoint) {
    TempDir dir;
    PosixIoEnv io(SyncMode::None);
    Filesystem live_fs;
    {
        auto live = open_live(io, config_for(dir.path(), 4)).take_value();
        for (int i = 0; i < 11; ++i) live.run(touch(i));
        live.run(MkdirRequest{"/d"});
        live.run(WriteRequest{"/f3", Bytes(70000, 9)});
        live_fs = std::move(live.fs);
    }
    auto again = open_live(io, config_for(dir.path(), 4));
    ASSERT_TRUE(again.is_ok());
    EXPECT_EQ(exact_state(again.value().fs), exact_state(live_fs));
    EXPECT_TRUE(again.value().engine->recovery_report().snapshot_loaded);
    // Keeps working and keeps checkpointing after the restart.
    for (int i = 20; i < 30; ++i) again.value().run(touch(i));
    EXPECT_GE(snapshots_in(io, dir.path()).back(), 16u);
}

TEST(Checkpoint, CheckpointRecoveredStateEqualsLiveAtEveryStep) {
    TempDir dir;
    PosixIoEnv io(SyncMode::None);
    auto live = open_live(io, config_for(dir.path(), 3)).take_value();
    auto ops = sample_ops();
    for (size_t i = 0; i < ops.size(); ++i) {
        ASSERT_TRUE(live.run(ops[i]).is_ok());
        PosixIoEnv reader(SyncMode::None);
        RecoveryEngine r(reader, dir.path());
        auto rec = r.recover();
        ASSERT_TRUE(rec.is_ok()) << "after op " << i;
        EXPECT_EQ(exact_state(rec.value().fs), exact_state(live.fs)) << "after op " << i;
    }
}

TEST(Checkpoint, NoWorkMeansNoSnapshot) {
    TempDir dir;
    PosixIoEnv io(SyncMode::None);
    auto live = open_live(io, config_for(dir.path())).take_value();
    EXPECT_TRUE(live.engine->checkpoint(live.fs).is_ok());          // nothing new: no work
    EXPECT_EQ(snapshots_in(io, dir.path()), std::vector<uint64_t>{0});
    live.run(touch(0));
    EXPECT_TRUE(live.engine->checkpoint(live.fs).is_ok());
    EXPECT_TRUE(live.engine->checkpoint(live.fs).is_ok());          // second one is a no-op
    EXPECT_EQ((snapshots_in(io, dir.path())), (std::vector<uint64_t>{0, 1}));
}

TEST(Checkpoint, TimeTrigger) {
    TempDir dir;
    PosixIoEnv io(SyncMode::None);
    StorageConfig cfg = config_for(dir.path(), 0);
    cfg.checkpoint_every_seconds = 0.05;
    auto live = open_live(io, cfg).take_value();
    live.run(touch(0));
    EXPECT_FALSE(live.engine->checkpoint_due());
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    EXPECT_TRUE(live.engine->checkpoint_due());
    live.run(touch(1));                                             // due -> checkpoint runs
    EXPECT_EQ((snapshots_in(io, dir.path())), (std::vector<uint64_t>{0, 2}));
}

TEST(Checkpoint, CountTriggerCanBeDisabled) {
    TempDir dir;
    PosixIoEnv io(SyncMode::None);
    StorageConfig cfg = config_for(dir.path(), 0);
    auto live = open_live(io, cfg).take_value();
    for (int i = 0; i < 50; ++i) live.run(touch(i));
    EXPECT_EQ(snapshots_in(io, dir.path()), std::vector<uint64_t>{0});
}

// --- Engine basics ---

TEST(StorageEngineTest, OpenCreatesDirectoryAndLog) {
    TempDir dir;
    PosixIoEnv io(SyncMode::None);
    const std::string data = dir.file("data");
    auto live = open_live(io, config_for(data));
    ASSERT_TRUE(live.is_ok());
    EXPECT_EQ(list_names(io, data), (std::vector<std::string>{snapshot_file_name(0), wal_segment_name(1)}));
    EXPECT_EQ(live.value().engine->last_seq(), 0u);
}

TEST(StorageEngineTest, StaleSnapshotTempFileIsRemoved) {
    TempDir dir;
    PosixIoEnv io(SyncMode::None);
    spit(dir.file(SNAPSHOT_TMP_NAME), bytes_of("half a snapshot"));
    auto live = open_live(io, config_for(dir.path()));
    ASSERT_TRUE(live.is_ok());
    for (const auto& n : list_names(io, dir.path())) EXPECT_NE(n, SNAPSHOT_TMP_NAME);
}

TEST(StorageEngineTest, OpenFailsSafelyOnCorruptState) {
    TempDir dir;
    PosixIoEnv io(SyncMode::None);
    {
        auto live = open_live(io, config_for(dir.path())).take_value();
        for (int i = 0; i < 5; ++i) live.run(touch(i));
    }
    Bytes wal = slurp(dir.file(wal_segment_name(1)));
    wal[30] ^= 0xFF;
    spit(dir.file(wal_segment_name(1)), wal);
    StorageEngine engine(io, config_for(dir.path()));
    auto r = engine.open();
    EXPECT_EQ(r.error(), E::ERR_DATA_CORRUPT);
    EXPECT_FALSE(engine.detail().empty());
    // The engine refuses to log anything after a failed open.
    EXPECT_TRUE(engine.log_mutation(MkdirRequest{"/x"}, Timestamp()).is_err());
}

TEST(StorageEngineTest, SequenceContinuesAcrossRestarts) {
    TempDir dir;
    PosixIoEnv io(SyncMode::None);
    for (int round = 0; round < 4; ++round) {
        auto live = open_live(io, config_for(dir.path(), 1000)).take_value();
        EXPECT_EQ(live.engine->last_seq(), static_cast<uint64_t>(round * 3));
        for (int i = 0; i < 3; ++i) ASSERT_TRUE(live.run(touch(round * 3 + i)).is_ok());
    }
    auto live = open_live(io, config_for(dir.path())).take_value();
    EXPECT_EQ(live.fs.ls("/").value().size(), 12u);
    EXPECT_EQ(live.engine->last_seq(), 12u);
}

TEST(StorageEngineTest, InodeNumbersNeverReusedAcrossRestart) {
    TempDir dir;
    PosixIoEnv io(SyncMode::None);
    InodeNumber removed;
    {
        auto live = open_live(io, config_for(dir.path(), 2)).take_value();
        live.run(MkdirRequest{"/a"});
        live.run(MkdirRequest{"/b"});                 // checkpoint here
        removed = live.fs.resolve_path("/b").value();
        live.run(RmRequest{"/b"});
    }
    auto live = open_live(io, config_for(dir.path())).take_value();
    live.run(MkdirRequest{"/c"});
    EXPECT_GT(live.fs.resolve_path("/c").value(), removed);
}

TEST(StorageEngineTest, LimitsAppliedOnRecovery) {
    TempDir dir;
    PosixIoEnv io(SyncMode::None);
    { auto live = open_live(io, config_for(dir.path())).take_value(); live.run(touch(0)); }
    ResourceLimits tight;
    tight.max_children = 1;
    auto live = open_live(io, config_for(dir.path()), tight).take_value();
    EXPECT_EQ(live.run(touch(1)).error(), E::ERR_RESOURCE_LIMIT);
    EXPECT_EQ(live.fs.limits().max_children, 1u);
}

TEST(StorageEngineTest, CheckpointFailureDoesNotFailTheMutation) {
    TempDir dir;
    PosixIoEnv posix(SyncMode::None);
    FaultIoEnv io(posix);
    auto live = open_live(io, config_for(dir.path(), 2)).take_value();
    live.run(touch(0));
    io.reset_counters();
    io.fail_rename_number(1);                          // the snapshot rename will fail
    EXPECT_TRUE(live.run(touch(1)).is_ok());           // the mutation itself is durable in the WAL
    EXPECT_EQ(live.engine->last_checkpoint_error(), E::ERR_IO_ERROR);
    EXPECT_TRUE(live.engine->mutations_since_checkpoint() >= 2);   // will be retried
    EXPECT_TRUE(live.run(touch(2)).is_ok());           // ...and the retry succeeds
    EXPECT_EQ(live.engine->last_checkpoint_error(), E::OK);
    EXPECT_EQ((snapshots_in(posix, dir.path())), (std::vector<uint64_t>{0, 3}));
}
