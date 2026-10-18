// Server statistics and logging, end to end (MFS-070).
#include <gtest/gtest.h>

#include <chrono>
#include <map>
#include <sstream>
#include <thread>

#include "minifs/fault_io_env.h"
#include "test_support.h"
#include "test_util.h"

using namespace minifs;
using E = ErrorCode;
using minifs_test::Cli;
using minifs_test::LogCapture;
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

std::map<std::string, std::string> stats_of(Cli& c) {
    std::map<std::string, std::string> m;
    auto r = c.call(StatsRequest{});
    if (auto* s = std::get_if<StatsResponse>(&r)) {
        for (const auto& e : s->entries) m[e.name] = e.value;
    }
    return m;
}

uint64_t num(const std::map<std::string, std::string>& m, const std::string& key) {
    auto it = m.find(key);
    EXPECT_NE(it, m.end()) << "missing stat " << key;
    return it == m.end() ? 0 : std::stoull(it->second);
}
}  // namespace

TEST(ServerStats, CountsMatchExactlyWhatWasDone) {
    TempDir dir;
    TestServer ts(cfg(dir.path()));
    Cli c(ts);
    ASSERT_TRUE(c.connected());

    EXPECT_TRUE(c.ok(MkdirRequest{"/a"}));
    EXPECT_TRUE(c.ok(MkdirRequest{"/b"}));
    EXPECT_TRUE(c.ok(TouchRequest{"/a/f"}));
    EXPECT_TRUE(c.ok(WriteRequest{"/a/f", {1, 2, 3, 4, 5}}));
    EXPECT_EQ(c.err(MkdirRequest{"/a"}), E::ERR_ALREADY_EXISTS);     // a failed mutation
    EXPECT_TRUE(c.ok(LsRequest{"/"}));
    EXPECT_TRUE(c.ok(StatRequest{"/a/f"}));
    EXPECT_TRUE(c.ok(ReadRequest{"/a/f"}));
    EXPECT_EQ(c.err(RmRequest{"/nope"}), E::ERR_NOT_FOUND);          // another failure

    auto s = stats_of(c);
    EXPECT_EQ(num(s, "requests_total"), 9u);        // the handshake and this stats call are not counted
    EXPECT_EQ(num(s, "requests_mutation"), 6u);
    EXPECT_EQ(num(s, "requests_read"), 3u);
    EXPECT_EQ(num(s, "responses_error"), 2u);
    EXPECT_EQ(num(s, "inodes"), 4u);                // root, /a, /b, /a/f
    EXPECT_EQ(num(s, "file_bytes"), 5u);
    EXPECT_EQ(num(s, "connections_accepted"), 1u);
    EXPECT_EQ(num(s, "connections_active"), 1u);
    EXPECT_EQ(num(s, "sessions_active"), 1u);
    EXPECT_EQ(s["persistence"], "enabled");
    EXPECT_EQ(num(s, "wal_last_seq"), 6u);          // every mutation request is logged, failures included
    EXPECT_EQ(s["wal_broken"], "false");
    EXPECT_EQ(num(s, "snapshot_last_seq"), 0u);
    EXPECT_EQ(num(s, "checkpoints_completed"), 0u);
    EXPECT_EQ(num(s, "mutations_since_checkpoint"), 6u);
    EXPECT_GT(num(s, "memory_peak_rss_bytes"), 1u << 20);
    EXPECT_GE(std::stod(s["uptime_seconds"]), 0.0);
    EXPECT_EQ(s["uptime_seconds"].find('.'), s["uptime_seconds"].size() - 4);   // three decimals
    EXPECT_GE(std::stod(s["requests_per_sec_average"]), 0.0);

    // The reported log size is the size of the file on disk.
    EXPECT_EQ(num(s, "wal_segment_bytes"), minifs_test::slurp(ts.server().storage()->wal_path()).size());

    // The previous stats call is itself counted by the next one.
    auto s2 = stats_of(c);
    EXPECT_EQ(num(s2, "requests_total"), 10u);
    EXPECT_EQ(num(s2, "requests_read"), 4u);
}

TEST(ServerStats, UptimeGrows) {
    TestServer ts;
    Cli c(ts);
    const double first = std::stod(stats_of(c)["uptime_seconds"]);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    const double second = std::stod(stats_of(c)["uptime_seconds"]);
    EXPECT_GE(second - first, 0.05);
}

TEST(ServerStats, ConnectionsAreTracked) {
    TestServer ts;
    Cli a(ts), b(ts), c(ts);
    auto s = stats_of(a);
    EXPECT_EQ(num(s, "connections_accepted"), 3u);
    EXPECT_EQ(num(s, "connections_active"), 3u);
    EXPECT_EQ(num(s, "sessions_active"), 3u);

    b.c.close();
    for (int i = 0; i < 200 && num(stats_of(a), "connections_active") != 2; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    s = stats_of(a);
    EXPECT_EQ(num(s, "connections_active"), 2u);
    EXPECT_EQ(num(s, "connections_accepted"), 3u);     // monotonic
}

TEST(ServerStats, MemoryOnlyServerReportsNoStorageFigures) {
    TestServer ts;
    Cli c(ts);
    c.call(MkdirRequest{"/x"});
    auto s = stats_of(c);
    EXPECT_EQ(s["persistence"], "disabled");
    EXPECT_EQ(s.count("wal_last_seq"), 0u);
    EXPECT_EQ(s.count("checkpoints_completed"), 0u);
    EXPECT_EQ(num(s, "requests_mutation"), 1u);
}

TEST(ServerStats, CheckpointFiguresAdvance) {
    TempDir dir;
    TestServer ts(cfg(dir.path(), 3));
    Cli c(ts);
    const auto before_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch()).count();
    for (int i = 0; i < 7; ++i) c.call(TouchRequest{"/f" + std::to_string(i)});
    auto s = stats_of(c);
    EXPECT_EQ(num(s, "checkpoints_completed"), 2u);                // after the 3rd and the 6th mutation
    EXPECT_EQ(num(s, "snapshot_last_seq"), 6u);
    EXPECT_EQ(num(s, "mutations_since_checkpoint"), 1u);
    EXPECT_EQ(num(s, "wal_last_seq"), 7u);
    const auto when = static_cast<int64_t>(num(s, "checkpoint_last_unix_ms"));
    EXPECT_GE(when, before_ms);
    EXPECT_LE(when, before_ms + 10000);
    // A fresh segment starts at each checkpoint, so the active one is small.
    EXPECT_LT(num(s, "wal_segment_bytes"), 200u);
}

TEST(ServerStats, ClientPrintsAnAlignedTable) {
    TestServer ts;
    Cli c(ts);
    c.call(MkdirRequest{"/x"});
    std::ostringstream out, err;
    EXPECT_EQ(c.c.run_line("stats", out, err), Client::Outcome::Continue);
    EXPECT_EQ(err.str(), "");
    const std::string t = out.str();
    EXPECT_NE(t.find("requests_total "), std::string::npos);
    EXPECT_NE(t.find(" : 1\n"), std::string::npos);
    // All names are padded to the same width, so the colons line up.
    std::istringstream in(t);
    std::string line;
    size_t colon = std::string::npos;
    while (std::getline(in, line)) {
        const size_t p = line.find(" : ");
        ASSERT_NE(p, std::string::npos) << line;
        if (colon == std::string::npos) colon = p;
        EXPECT_EQ(p, colon) << line;
    }
    EXPECT_EQ(out.str().find("wal_"), std::string::npos);    // memory-only: no storage lines
    // Usage error for stray arguments.
    std::ostringstream o2, e2;
    c.c.run_line("stats now", o2, e2);
    EXPECT_EQ(e2.str(), "usage: stats\n");
}

// --- Logging from the server ---

TEST(ServerLogging, LifecycleIsLogged) {
    LogCapture cap(LogLevel::Info);
    TempDir dir;
    {
        TestServer ts(cfg(dir.path(), 2));
        Cli c(ts);
        c.call(TouchRequest{"/a"});
        c.call(TouchRequest{"/b"});          // 2nd mutation -> checkpoint
    }
    const std::string log = cap.text();
    EXPECT_NE(log.find("INFO  created a new filesystem data_dir="), std::string::npos) << log;
    EXPECT_NE(log.find("INFO  listening on "), std::string::npos) << log;
    EXPECT_NE(log.find("INFO  checkpoint complete seq=2 "), std::string::npos) << log;
    EXPECT_NE(log.find("INFO  shutdown requested"), std::string::npos) << log;
    EXPECT_NE(log.find("INFO  shutdown complete"), std::string::npos) << log;

    {
        LogCapture again(LogLevel::Info);
        TestServer ts2(cfg(dir.path(), 2));
        const std::string log2 = again.text();
        EXPECT_NE(log2.find("INFO  recovered filesystem data_dir="), std::string::npos) << log2;
        EXPECT_NE(log2.find("last_seq=2"), std::string::npos) << log2;
    }
}

TEST(ServerLogging, DebugLevelAddsConnections) {
    TestServer ts;
    {
        LogCapture cap(LogLevel::Debug);
        { Cli c(ts); c.call(PwdRequest{}); }
        // The session ends asynchronously after the client disconnects.
        for (int i = 0; i < 200 && ts.server().session_count() != 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const std::string log = cap.text();
        EXPECT_NE(log.find("DEBUG client connected session="), std::string::npos) << log;
        EXPECT_NE(log.find("DEBUG client disconnected session="), std::string::npos) << log;
    }
    {
        LogCapture cap(LogLevel::Info);
        { Cli c(ts); c.call(PwdRequest{}); }
        EXPECT_EQ(cap.text().find("client connected"), std::string::npos);   // not at INFO
    }
}

TEST(ServerLogging, FailuresAreLoggedAtTheRightLevel) {
    TempDir dir;
    PosixIoEnv posix(SyncMode::None);
    FaultIoEnv io(posix);
    TestServer ts(cfg(dir.path(), 2), &io);
    Cli c(ts);
    LogCapture cap(LogLevel::Info);

    // A failed checkpoint is a warning and does not fail the mutation.
    c.call(TouchRequest{"/a"});
    io.reset_counters();
    io.fail_rename_number(1);
    EXPECT_TRUE(c.ok(TouchRequest{"/b"}));
    std::string log = cap.text();
    EXPECT_NE(log.find("WARN  checkpoint failed code="), std::string::npos) << log;

    // A failed log write is an error.
    io.reset_counters();
    io.fail_write_number(1);
    EXPECT_EQ(c.err(TouchRequest{"/c"}), E::ERR_IO_ERROR);
    log = cap.text();
    EXPECT_NE(log.find("ERROR wal append failed"), std::string::npos) << log;

    // A failed fsync breaks the log: reported once, loudly.
    io.reset_counters();
    io.fail_sync_number(1);
    EXPECT_EQ(c.err(TouchRequest{"/d"}), E::ERR_IO_ERROR);
    EXPECT_EQ(c.err(TouchRequest{"/e"}), E::ERR_IO_ERROR);
    log = cap.text();
    EXPECT_NE(log.find("ERROR wal is broken"), std::string::npos) << log;
    EXPECT_EQ(log.find("wal is broken"), log.rfind("wal is broken")) << "reported more than once";

    auto s = stats_of(c);
    EXPECT_EQ(s["wal_broken"], "true");
}

TEST(ServerLogging, QuietByDefaultInTests) {
    // The library default is Warn and the test suite silences even that.
    EXPECT_EQ(Logger::instance().level(), LogLevel::Off);
}
