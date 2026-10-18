// Simulated crash tests (MFS-062). FaultIoEnv "kills the process" at chosen
// points; a fresh PosixIoEnv then plays the restarted server reading what is
// left on disk.
#include <gtest/gtest.h>

#include <iostream>
#include "storage_harness.h"

using namespace minifs;
using namespace minifs_test;
using E = ErrorCode;
using Bytes = std::vector<uint8_t>;

namespace {
struct Cfx {
    TempDir dir;
    PosixIoEnv posix{SyncMode::None};
    FaultIoEnv io{posix};
    std::vector<Request> ops = sample_ops();

    StorageConfig cfg(uint64_t every = 1000) const { return config_for(dir.path(), every); }

    // "Restart": a brand-new engine on a clean env recovers whatever is on disk.
    Result<Live> restart(uint64_t every = 1000) {
        PosixIoEnv fresh(SyncMode::None);
        // Live keeps a pointer to the env, so use the long-lived `posix` here.
        return open_live(posix, cfg(every));
    }
};
}  // namespace

// 1. Crash before the mutation commits: WAL write never started.
TEST(CrashRecovery, CrashBeforeCommit) {
    Cfx x;
    auto live = open_live(x.io, x.cfg()).take_value();
    for (size_t i = 0; i < 3; ++i) ASSERT_TRUE(live.run(x.ops[i]).is_ok());
    x.io.crash_now();
    EXPECT_EQ(live.run(x.ops[3]).error(), E::ERR_IO_ERROR);    // the client never got an answer
    auto after = x.restart();
    ASSERT_TRUE(after.is_ok());
    EXPECT_EQ(shape(after.value().fs), shape(reference_after(x.ops, 3)));
}

// 2. Crash after the commit but before the response reaches the client.
TEST(CrashRecovery, CrashAfterCommitBeforeResponse) {
    Cfx x;
    auto live = open_live(x.io, x.cfg()).take_value();
    for (size_t i = 0; i < 4; ++i) ASSERT_TRUE(live.run(x.ops[i]).is_ok());
    // execute_mutation has returned (the commit is durable) when the process dies,
    // before the server can write the reply.
    x.io.crash_now();
    auto after = x.restart();
    ASSERT_TRUE(after.is_ok());
    EXPECT_EQ(shape(after.value().fs), shape(reference_after(x.ops, 4)));   // the "unanswered" op is there
    EXPECT_EQ(exact_state(after.value().fs), exact_state(live.fs));
}

// 3. Crash in the middle of writing a WAL record (torn write).
TEST(CrashRecovery, CrashDuringWalWrite) {
    for (size_t keep : {size_t{0}, size_t{1}, size_t{3}, size_t{4}, size_t{17}, size_t{20}}) {
        Cfx x;
        auto live = open_live(x.io, x.cfg()).take_value();
        for (size_t i = 0; i < 5; ++i) ASSERT_TRUE(live.run(x.ops[i]).is_ok());
        x.io.reset_counters();
        x.io.tear_write_number(1, keep);
        EXPECT_FALSE(live.run(x.ops[5]).is_ok());
        EXPECT_TRUE(x.io.crashed());

        auto after = x.restart();
        ASSERT_TRUE(after.is_ok()) << "keep=" << keep;
        EXPECT_EQ(shape(after.value().fs), shape(reference_after(x.ops, 5))) << "keep=" << keep;
        // The server is fully usable again, and the lost operation can simply be redone.
        for (size_t i = 5; i < x.ops.size(); ++i) ASSERT_TRUE(after.value().run(x.ops[i]).is_ok());
        EXPECT_EQ(shape(after.value().fs), shape(reference_after(x.ops, x.ops.size())));
    }
}

// 4. Crash after the WAL append but before the in-memory application.
TEST(CrashRecovery, CrashAfterWalBeforeMemory) {
    Cfx x;
    auto live = open_live(x.io, x.cfg()).take_value();
    for (size_t i = 0; i < 4; ++i) ASSERT_TRUE(live.run(x.ops[i]).is_ok());
    // Log the 5th mutation exactly as execute_mutation would, then "die" before applying it.
    auto abs = absolutize(live.fs, x.ops[4], INODE_ROOT);
    ASSERT_TRUE(abs.is_ok());
    ASSERT_TRUE(live.engine->log_mutation(abs.value(), Timestamp(std::chrono::microseconds(1234567))).is_ok());
    x.io.crash_now();

    auto after = x.restart();
    ASSERT_TRUE(after.is_ok());
    EXPECT_EQ(shape(after.value().fs), shape(reference_after(x.ops, 5)));
    EXPECT_EQ(after.value().engine->last_seq(), 5u);
    // ...with the logged timestamp.
    EXPECT_EQ(after.value().fs.stat("/docs/a.txt").value().modified_at,
              Timestamp(std::chrono::microseconds(1234567)));
}

// 5. Crash while the snapshot is being written (every possible point).
TEST(CrashRecovery, CrashDuringSnapshot) {
    int points = 0;
    for (int n = 1; n < 40; ++n) {
        Cfx x;
        auto live = open_live(x.io, x.cfg()).take_value();
        for (size_t i = 0; i < 8; ++i) ASSERT_TRUE(live.run(x.ops[i]).is_ok());
        x.io.reset_counters();
        x.io.crash_at_operation(n);
        live.engine->checkpoint(live.fs);
        if (!x.io.crashed()) break;           // the checkpoint needs fewer than n operations
        ++points;

        auto after = x.restart();
        ASSERT_TRUE(after.is_ok()) << "crash at checkpoint op " << n;
        EXPECT_EQ(exact_state(after.value().fs), exact_state(live.fs)) << "crash at checkpoint op " << n;
        // And the store keeps working afterwards.
        ASSERT_TRUE(after.value().run(x.ops[8]).is_ok());
    }
    EXPECT_GE(points, 8);
}

// 5b. A torn snapshot file never replaces a good one.
TEST(CrashRecovery, TornSnapshotWriteKeepsOldSnapshot) {
    Cfx x;
    auto live = open_live(x.io, x.cfg(4)).take_value();
    for (size_t i = 0; i < 4; ++i) live.run(x.ops[i]);          // checkpoint at 4
    for (size_t i = 4; i < 7; ++i) live.run(x.ops[i]);
    ASSERT_EQ(live.engine->last_snapshot_seq(), 4u);
    x.io.reset_counters();
    x.io.tear_write_number(1, 30);                              // tear the snapshot body
    live.engine->checkpoint(live.fs);
    EXPECT_TRUE(x.io.crashed());

    auto after = x.restart();
    ASSERT_TRUE(after.is_ok());
    EXPECT_EQ(after.value().engine->recovery_report().snapshot_seq, 4u);
    EXPECT_EQ(exact_state(after.value().fs), exact_state(live.fs));
}

// 6. Crash around the snapshot rename.
TEST(CrashRecovery, CrashDuringSnapshotRename) {
    // Find the operation number of the rename within a checkpoint, then crash right
    // before it, and right after it (before the directory sync).
    uint64_t rename_op = 0;
    {
        Cfx x;
        auto live = open_live(x.io, x.cfg()).take_value();
        for (size_t i = 0; i < 6; ++i) live.run(x.ops[i]);
        x.io.reset_counters();
        live.engine->checkpoint(live.fs);
        // ops: open tmp, write, sync, [rename], sync_dir, ...
        rename_op = 4;
        ASSERT_GE(x.io.mutating_ops(), rename_op + 1);
    }
    for (uint64_t crash_op : {rename_op, rename_op + 1}) {
        Cfx x;
        auto live = open_live(x.io, x.cfg()).take_value();
        for (size_t i = 0; i < 6; ++i) live.run(x.ops[i]);
        x.io.reset_counters();
        x.io.crash_at_operation(crash_op);
        live.engine->checkpoint(live.fs);
        ASSERT_TRUE(x.io.crashed());

        auto after = x.restart();
        ASSERT_TRUE(after.is_ok()) << "crash op " << crash_op;
        const uint64_t used = after.value().engine->recovery_report().snapshot_seq;
        EXPECT_TRUE(used == 0 || used == 6) << "previous (0) or new (6) snapshot, got " << used;
        if (crash_op == rename_op) {
            EXPECT_EQ(used, 0u);       // rename never happened
        }
        EXPECT_EQ(exact_state(after.value().fs), exact_state(live.fs));
    }
    // A rename that fails outright (no crash) leaves the old state and the log intact.
    Cfx y;
    auto live = open_live(y.io, y.cfg()).take_value();
    for (size_t i = 0; i < 6; ++i) live.run(y.ops[i]);
    y.io.reset_counters();
    y.io.fail_rename_number(1);
    EXPECT_TRUE(live.engine->checkpoint(live.fs).is_err());
    auto after = y.restart();
    ASSERT_TRUE(after.is_ok());
    EXPECT_EQ(exact_state(after.value().fs), exact_state(live.fs));
}

// 7. Invalid checksums / sequence numbers: recovery refuses to guess.
TEST(CrashRecovery, InvalidChecksums) {
    Cfx x;
    {
        auto live = open_live(x.io, x.cfg()).take_value();
        for (size_t i = 0; i < 8; ++i) live.run(x.ops[i]);
    }
    const std::string wal = x.dir.file(wal_segment_name(1));
    Bytes good = slurp(wal);

    // (a) a flipped bit inside the first record, with seven valid records after it
    Bytes bad = good;
    bad[25] ^= 0x04;
    spit(wal, bad);
    StorageEngine e1(x.posix, x.cfg());
    EXPECT_EQ(e1.open().error(), E::ERR_DATA_CORRUPT);
    EXPECT_FALSE(e1.detail().empty());

    // (b) a valid-looking record carrying the wrong sequence number
    Bytes forged = good;
    forged.resize(good.size());
    {
        auto payload = encode_wal_payload(Timestamp(), MkdirRequest{"/forged"}).value();
        auto rec = encode_wal_record(99, WalRecordType::Mkdir, payload).value();   // should be 9
        forged.insert(forged.end(), rec.begin(), rec.end());
    }
    spit(wal, forged);
    StorageEngine e2(x.posix, x.cfg());
    EXPECT_EQ(e2.open().error(), E::ERR_DATA_CORRUPT);

    // (c) the damaged server must not have modified anything while refusing to start
    EXPECT_EQ(slurp(wal), forged);

    // (d) restoring the good log makes everything work again
    spit(wal, good);
    auto fixed = x.restart();
    ASSERT_TRUE(fixed.is_ok());
    EXPECT_EQ(shape(fixed.value().fs), shape(reference_after(x.ops, 8)));
}

// 8. Disk full while writing the WAL: error returned, nothing half-committed.
TEST(CrashRecovery, DiskFullDuringWal) {
    for (uint64_t room : {uint64_t{0}, uint64_t{5}, uint64_t{19}, uint64_t{36}}) {   // the record is 37 bytes
        Cfx x;
        auto live = open_live(x.io, x.cfg()).take_value();
        for (size_t i = 0; i < 3; ++i) ASSERT_TRUE(live.run(x.ops[i]).is_ok());
        const auto before = shape(live.fs);
        x.io.set_disk_capacity(room);
        auto r = live.run(x.ops[3]);                   // mkdir /docs/sub - cannot fit completely
        EXPECT_EQ(r.error(), E::ERR_IO_ERROR) << "room " << room;
        EXPECT_EQ(shape(live.fs), before) << "memory must be unchanged";
        EXPECT_EQ(live.engine->last_seq(), 3u);

        auto after = x.restart();
        ASSERT_TRUE(after.is_ok()) << "room " << room;
        EXPECT_EQ(shape(after.value().fs), shape(reference_after(x.ops, 3)));
    }
}

// --- Exhaustive crash sweep ---

namespace {
struct Outcome {
    size_t acked = 0;       // operations whose execute_mutation returned success
    bool crashed = false;
};

// Runs the workload with a checkpoint every few mutations until the injected crash.
Outcome run_until_crash(FaultIoEnv& io, const StorageConfig& cfg, const std::vector<Request>& ops) {
    Outcome o;
    auto live = open_live(io, cfg);
    if (live.is_err()) { o.crashed = io.crashed(); return o; }
    for (const Request& r : ops) {
        auto res = live.value().run(r);
        if (res.is_err()) break;
        ++o.acked;
        if (io.crashed()) break;
    }
    o.crashed = io.crashed();
    return o;
}
}  // namespace

TEST(CrashSweep, EveryCrashPointRecoversToACommittedPrefix) {
    const auto ops = sample_ops();
    int crash_points = 0;
    for (int n = 1; n < 400; ++n) {
        for (int torn : {-1, 0, 5, 40}) {                 // -1: clean crash; otherwise tear a write
            TempDir dir;
            PosixIoEnv posix(SyncMode::None);
            FaultIoEnv io(posix);
            StorageConfig cfg = config_for(dir.path(), 4);   // frequent checkpoints: snapshots + rotation
            if (torn < 0) io.crash_at_operation(n); else io.crash_at_operation_torn(n, torn);
            Outcome o = run_until_crash(io, cfg, ops);
            if (!o.crashed) { n = 400; break; }          // workload finished without reaching op n
            ++crash_points;

            // Restart on the untouched files.
            auto restarted = open_live(posix, cfg);
            ASSERT_TRUE(restarted.is_ok()) << "crash op " << n << " torn " << torn
                                           << ": recovery failed: " << error_to_string(restarted.error());
            Live& st = restarted.value();

            // It must be exactly the acknowledged prefix, optionally plus the one in-flight op.
            const std::string got = shape(st.fs);
            size_t matched = SIZE_MAX;
            for (size_t k : {o.acked, o.acked + 1}) {
                if (k <= ops.size() && got == shape(reference_after(ops, k))) { matched = k; break; }
            }
            ASSERT_NE(matched, SIZE_MAX) << "crash op " << n << " torn " << torn << " acked " << o.acked
                                         << ": recovered state is not a committed prefix";

            // The recovered server is fully functional: finish the workload.
            for (size_t i = matched; i < ops.size(); ++i) {
                ASSERT_TRUE(st.run(ops[i]).is_ok()) << "crash op " << n << " continuing op " << i;
            }
            ASSERT_EQ(shape(st.fs), shape(reference_after(ops, ops.size()))) << "crash op " << n;

            // And a second restart agrees byte for byte with what it was serving.
            st.engine->close();
            auto again = open_live(posix, cfg);
            ASSERT_TRUE(again.is_ok()) << "crash op " << n << " (second restart)";
            ASSERT_EQ(exact_state(again.value().fs), exact_state(st.fs)) << "crash op " << n;
        }
    }
    std::cout << "[sweep] crash scenarios exercised: " << crash_points << std::endl;
    EXPECT_GT(crash_points, 100);   // the sweep really exercised many distinct crash points
}

TEST(CrashSweep, RandomWriteFailuresNeverLoseOrInventData) {
    const auto ops = sample_ops();
    for (uint64_t seed = 1; seed <= 25; ++seed) {
        TempDir dir;
        PosixIoEnv posix(SyncMode::None);
        FaultIoEnv io(posix);
        auto live = open_live(posix, config_for(dir.path(), 5));   // open cleanly, then misbehave
        ASSERT_TRUE(live.is_ok());
        Live st = std::move(live.value());
        st.engine.reset();
        st.engine = std::make_unique<StorageEngine>(io, config_for(dir.path(), 5));
        auto reopened = st.engine->open();
        ASSERT_TRUE(reopened.is_ok());
        st.fs = std::move(reopened.value().fs);

        io.set_random_write_failures(seed, 4);
        std::vector<Request> succeeded;
        for (int round = 0; round < 3; ++round) {
            for (const Request& r : ops) {
                auto res = st.run(r);
                if (res.is_ok()) succeeded.push_back(r);   // failed writes must leave no trace
            }
        }
        io.clear_faults();
        st.engine->close();

        PosixIoEnv reader(SyncMode::None);
        auto rec = open_live(reader, config_for(dir.path(), 5));
        ASSERT_TRUE(rec.is_ok()) << "seed " << seed;
        EXPECT_EQ(exact_state(rec.value().fs), exact_state(st.fs)) << "seed " << seed;
    }
}
