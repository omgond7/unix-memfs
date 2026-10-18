// Server + storage engine integration (MFS-061).
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <thread>

#include "minifs/fault_io_env.h"
#include "minifs/mutation.h"
#include "minifs/recovery.h"
#include "minifs/snapshot.h"
#include "test_support.h"
#include "test_util.h"

using namespace minifs;
using E = ErrorCode;
using Bytes = std::vector<uint8_t>;
using minifs_test::Cli;
using minifs_test::TempDir;
using minifs_test::TestServer;

namespace {
StorageConfig cfg(const std::string& dir, uint64_t every = 1000) {
    StorageConfig c;
    c.dir = dir;
    c.checkpoint_every_mutations = every;
    c.checkpoint_every_seconds = 0;
    return c;
}

// All records currently in the WAL segments of a data directory.
std::vector<WalRecord> wal_records(const std::string& dir) {
    PosixIoEnv io(SyncMode::None);
    std::vector<WalRecord> out;
    auto names = io.list_dir(dir);
    std::vector<std::string> segs;
    for (const auto& n : names.value()) { uint64_t s; if (parse_wal_segment_name(n, &s)) segs.push_back(n); }
    std::sort(segs.begin(), segs.end());
    for (const auto& n : segs) {
        scan_wal_file(io, dir + "/" + n, true, [&](const WalRecord& r) { out.push_back(r); return E::OK; });
    }
    return out;
}

std::vector<uint64_t> snapshot_seqs(const std::string& dir) {
    PosixIoEnv io(SyncMode::None);
    std::vector<uint64_t> v;
    auto names = io.list_dir(dir);   // keep the Result alive while iterating its value
    for (const auto& n : names.value()) { uint64_t s; if (parse_snapshot_file_name(n, &s)) v.push_back(s); }
    std::sort(v.begin(), v.end());
    return v;
}
}  // namespace

TEST(ServerStorage, StartupWithNoData) {
    TempDir dir;
    TestServer ts(cfg(dir.file("data")));
    ASSERT_EQ(ts.persistence_error(), E::OK);
    ASSERT_TRUE(ts.listening());
    EXPECT_TRUE(ts.server().persistent());
    EXPECT_TRUE(ts.server().recovery_report().fresh_start);
    Cli c(ts);
    EXPECT_TRUE(c.ls("/").empty());
    EXPECT_EQ(c.pwd(), "/");
    EXPECT_TRUE(c.ok(MkdirRequest{"/works"}));
    PosixIoEnv io;
    EXPECT_TRUE(io.file_size(dir.file("data/" + wal_segment_name(1))).is_ok());   // the log exists
}

TEST(ServerStorage, StartupWithSnapshot) {
    TempDir dir;
    {
        TestServer first(cfg(dir.path(), 3));          // checkpoints after every 3 mutations
        Cli c(first);
        c.call(MkdirRequest{"/a"});
        c.call(TouchRequest{"/a/f"});
        c.call(WriteRequest{"/a/f", {1, 2, 3}});       // 3rd mutation -> snapshot
        c.call(MkdirRequest{"/b"});                    // after the snapshot: only in the log
    }
    TestServer second(cfg(dir.path(), 3));
    ASSERT_EQ(second.persistence_error(), E::OK);
    const RecoveryReport& rep = second.server().recovery_report();
    EXPECT_FALSE(rep.fresh_start);
    EXPECT_TRUE(rep.snapshot_loaded);
    Cli c(second);
    EXPECT_EQ(c.ls("/"), (std::vector<std::string>{"a", "b"}));
    auto r = c.call(ReadRequest{"/a/f"});
    EXPECT_EQ(std::get<ReadResponse>(r).data, (Bytes{1, 2, 3}));
}

TEST(ServerStorage, MutationsPersistedToWal) {
    TempDir dir;
    TestServer ts(cfg(dir.path()));
    Cli c(ts);
    EXPECT_TRUE(wal_records(dir.path()).empty());
    c.call(MkdirRequest{"/d"});
    // The record is on disk by the time the client has its answer, while the server still runs.
    auto recs = wal_records(dir.path());
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].type, WalRecordType::Mkdir);
    auto m = decode_wal_payload(recs[0].type, recs[0].payload).value();
    EXPECT_EQ(std::get<MkdirRequest>(m.request).path, "/d");

    c.call(TouchRequest{"/d/f"});
    c.call(WriteRequest{"/d/f", {7, 7}});
    c.call(AppendRequest{"/d/f", {8}});
    c.call(MvRequest{"/d/f", "/g"});
    c.call(TruncateRequest{"/g"});
    c.call(RmRequest{"/g"});
    c.call(RmRfRequest{"/d"});
    recs = wal_records(dir.path());
    ASSERT_EQ(recs.size(), 8u);
    for (size_t i = 0; i < recs.size(); ++i) EXPECT_EQ(recs[i].seq, i + 1);   // consecutive sequence numbers

    // Reads are not logged; a request that fails validation is.
    c.call(LsRequest{"/"});
    c.call(StatRequest{"/"});
    c.call(PwdRequest{});
    EXPECT_EQ(wal_records(dir.path()).size(), 8u);
    EXPECT_EQ(c.err(MkdirRequest{"/nope/x"}), E::ERR_NOT_FOUND);
    EXPECT_EQ(wal_records(dir.path()).size(), 9u);
}

TEST(ServerStorage, RelativePathsAreStoredAbsolute) {
    TempDir dir;
    {
        TestServer ts(cfg(dir.path()));
        Cli c(ts);
        c.call(MkdirRequest{"/proj"});
        c.call(CdRequest{"/proj"});
        c.call(MkdirRequest{"src"});
        c.call(TouchRequest{"src/main.c"});
        c.call(MvRequest{"src/main.c", "../top.c"});
        for (const WalRecord& r : wal_records(dir.path())) {
            auto m = decode_wal_payload(r.type, r.payload).value();
            if (auto* mk = std::get_if<MkdirRequest>(&m.request)) {
                EXPECT_EQ(mk->path[0], '/');
            }
            if (auto* mv = std::get_if<MvRequest>(&m.request)) {
                EXPECT_EQ(mv->src, "/proj/src/main.c");
            }
        }
    }
    TestServer again(cfg(dir.path()));
    Cli c(again);
    EXPECT_EQ(c.ls("/"), (std::vector<std::string>{"proj", "top.c"}));
    EXPECT_EQ(c.ls("/proj"), std::vector<std::string>{"src"});
}

TEST(ServerStorage, RestartPreservesState) {
    TempDir dir;
    Bytes before;
    {
        TestServer ts(cfg(dir.path()));
        Cli c(ts);
        c.call(MkdirRequest{"/docs"});
        c.call(TouchRequest{"/docs/readme"});
        c.call(WriteRequest{"/docs/readme", Bytes(150000, 0x42)});     // multi-chunk file
        c.call(MkdirRequest{"/docs/old"});
        c.call(RmRequest{"/docs/old"});
        c.call(TouchRequest{"/bin"});
        c.call(WriteRequest{"/bin", {0, 1, 0, 255}});
        before = ts.server().export_state().value();
    }
    for (int restart = 0; restart < 3; ++restart) {
        TestServer ts(cfg(dir.path()));
        ASSERT_EQ(ts.persistence_error(), E::OK) << restart;
        EXPECT_EQ(ts.server().export_state().value(), before) << "restart " << restart;   // byte-identical
        Cli c(ts);
        EXPECT_EQ(std::get<ReadResponse>(c.call(ReadRequest{"/bin"})).data, (Bytes{0, 1, 0, 255}));
        EXPECT_EQ(std::get<StatResponse>(c.call(StatRequest{"/docs/readme"})).size, 150000u);
        EXPECT_FALSE(c.ok(StatRequest{"/docs/old"}));
    }
}

TEST(ServerStorage, CleanShutdownLeavesAFinalSnapshot) {
    TempDir dir;
    {
        TestServer ts(cfg(dir.path()));
        Cli c(ts);
        for (int i = 0; i < 7; ++i) c.call(TouchRequest{"/f" + std::to_string(i)});
        EXPECT_EQ(snapshot_seqs(dir.path()), std::vector<uint64_t>{0});   // not yet: below the threshold
    }
    EXPECT_EQ((snapshot_seqs(dir.path())), (std::vector<uint64_t>{0, 7}));
    TestServer ts(cfg(dir.path()));
    EXPECT_EQ(ts.server().recovery_report().snapshot_seq, 7u);
    EXPECT_EQ(ts.server().recovery_report().records_replayed, 0u);   // instant start
}

TEST(ServerStorage, CheckpointDuringOperation) {
    TempDir dir;
    constexpr int T = 4, N = 40;
    Bytes state;
    {
        TestServer ts(cfg(dir.path(), 10));        // a checkpoint every 10 mutations, under load
        std::atomic<int> failures{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < T; ++t) {
            threads.emplace_back([&, t] {
                Cli c(ts);
                for (int i = 0; i < N; ++i) {
                    const std::string p = "/t" + std::to_string(t) + "_" + std::to_string(i);
                    if (!c.ok(TouchRequest{p}) || !c.ok(WriteRequest{p, Bytes(100, static_cast<uint8_t>(i))})) failures++;
                    if (!c.ok(StatRequest{p})) failures++;
                }
            });
        }
        for (auto& th : threads) th.join();
        EXPECT_EQ(failures.load(), 0);
        EXPECT_GT(ts.server().storage()->last_snapshot_seq(), 100u);       // many checkpoints happened
        state = ts.server().export_state().value();
    }
    EXPECT_LE(snapshot_seqs(dir.path()).size(), 2u + 1u);                  // rotation kept the directory small
    TestServer ts(cfg(dir.path(), 10));
    ASSERT_EQ(ts.persistence_error(), E::OK);
    EXPECT_EQ(ts.server().export_state().value(), state);
    Cli c(ts);
    EXPECT_EQ(c.ls("/").size(), static_cast<size_t>(T * N));
}

TEST(ServerStorage, MemoryOnlyServerWritesNothing) {
    TempDir dir;
    TestServer ts;                     // the plain constructor: no persistence
    Cli c(ts);
    c.call(MkdirRequest{"/volatile"});
    EXPECT_FALSE(ts.server().persistent());
    EXPECT_TRUE(c.ok(StatRequest{"/volatile"}));
}

TEST(ServerStorage, CrashLosesNothingThatWasAcknowledged) {
    TempDir dir;
    PosixIoEnv posix(SyncMode::None);
    FaultIoEnv io(posix);
    std::vector<std::string> acknowledged;
    {
        TestServer ts(cfg(dir.path(), 6), &io);
        Cli c(ts);
        for (int i = 0; i < 20; ++i) {
            if (i == 13) io.crash_at_operation(1);          // the process dies during mutation 14
            const std::string p = "/f" + std::to_string(i);
            if (c.ok(TouchRequest{p})) acknowledged.push_back(p);
        }
        EXPECT_TRUE(io.crashed());
        // Not even a read-only request is affected, but nothing more can be written.
        EXPECT_FALSE(c.ok(MkdirRequest{"/after_crash"}));
        // No orderly shutdown happens in a real crash: the checkpoint at shutdown fails here too.
    }
    EXPECT_EQ(acknowledged.size(), 13u);

    TestServer back(cfg(dir.path(), 6));
    ASSERT_EQ(back.persistence_error(), E::OK);
    Cli c(back);
    auto names = c.ls("/");
    EXPECT_EQ(names.size(), 13u);
    for (const auto& p : acknowledged) EXPECT_TRUE(c.ok(StatRequest{p})) << p;
    EXPECT_FALSE(c.ok(StatRequest{"/after_crash"}));
}

TEST(ServerStorage, WalFailureIsReportedToTheClientAndNothingChanges) {
    TempDir dir;
    PosixIoEnv posix(SyncMode::None);
    FaultIoEnv io(posix);
    TestServer ts(cfg(dir.path()), &io);
    Cli c(ts);
    EXPECT_TRUE(c.ok(MkdirRequest{"/ok"}));
    io.reset_counters();
    io.fail_write_number(1);
    EXPECT_EQ(c.err(MkdirRequest{"/lost"}), E::ERR_IO_ERROR);
    EXPECT_EQ(c.err(StatRequest{"/lost"}), E::ERR_NOT_FOUND);       // not applied in memory
    EXPECT_TRUE(c.ok(MkdirRequest{"/after"}));                      // service continues
    EXPECT_EQ(c.ls("/"), (std::vector<std::string>{"after", "ok"}));
    EXPECT_EQ(wal_records(dir.path()).size(), 2u);                  // and nothing partial is in the log
}

TEST(ServerStorage, RefusesToStartOnCorruptData) {
    TempDir dir;
    {
        TestServer ts(cfg(dir.path()));
        Cli c(ts);
        for (int i = 0; i < 6; ++i) c.call(TouchRequest{"/f" + std::to_string(i)});
    }
    // Wreck a record in the middle of the log and remove the final snapshot so the
    // log is needed.
    PosixIoEnv io(SyncMode::None);
    for (uint64_t s : snapshot_seqs(dir.path())) {
        if (s != 0) io.unlink_file(dir.file(snapshot_file_name(s)));
    }
    const std::string wal = dir.file(wal_segment_name(1));
    Bytes data = minifs_test::slurp(wal);
    ASSERT_GT(data.size(), 40u);
    data[22] ^= 0xFF;
    minifs_test::spit(wal, data);

    Server server;
    auto r = server.enable_persistence(cfg(dir.path()), nullptr, SyncMode::None);
    EXPECT_EQ(r.error(), E::ERR_DATA_CORRUPT);
    EXPECT_FALSE(server.persistent());
    EXPECT_FALSE(server.persistence_detail().empty());
    EXPECT_EQ(minifs_test::slurp(wal), data);          // the evidence is left untouched
}

TEST(ServerStorage, PersistenceMustBeEnabledBeforeServing) {
    TempDir dir;
    TestServer ts;
    EXPECT_EQ(ts.server().enable_persistence(cfg(dir.path())).error(), E::ERR_INTERNAL);
}

TEST(ServerStorage, SessionsStillWorkAcrossRestartWithFreshCwd) {
    TempDir dir;
    {
        TestServer ts(cfg(dir.path()));
        Cli c(ts);
        c.call(MkdirRequest{"/a"});
        c.call(CdRequest{"/a"});
    }
    TestServer ts(cfg(dir.path()));
    Cli c(ts);
    EXPECT_EQ(c.pwd(), "/");               // sessions are per connection, not persisted
    EXPECT_TRUE(c.ok(CdRequest{"/a"}));
}
