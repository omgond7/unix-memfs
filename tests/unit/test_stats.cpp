#include <gtest/gtest.h>

#include <atomic>
#include <thread>

#include "minifs/protocol.h"
#include "minifs/stats.h"

using namespace minifs;

namespace {
struct FakeClock {
    std::atomic<int64_t> ms{1000000};
    ServerStats::Clock fn() { return [this] { return ms.load(); }; }
};
}  // namespace

TEST(Stats, CountersTrackRequests) {
    FakeClock c;
    ServerStats s(c.fn());
    EXPECT_EQ(s.total_requests(), 0u);
    s.record_request(false, false);
    s.record_request(false, true);    // a failed read
    s.record_request(true, false);
    s.record_request(true, true);     // a failed mutation
    EXPECT_EQ(s.total_requests(), 4u);
    EXPECT_EQ(s.read_requests(), 2u);
    EXPECT_EQ(s.mutation_requests(), 2u);
    EXPECT_EQ(s.error_responses(), 2u);
}

TEST(Stats, ConnectionGauge) {
    FakeClock c;
    ServerStats s(c.fn());
    s.connection_opened();
    s.connection_opened();
    s.connection_opened();
    s.connection_closed();
    EXPECT_EQ(s.connections_accepted(), 3u);
    EXPECT_EQ(s.active_connections(), 2u);
    s.connection_closed();
    s.connection_closed();
    s.connection_closed();            // extra close never underflows
    EXPECT_EQ(s.active_connections(), 0u);
    EXPECT_EQ(s.connections_accepted(), 3u);
}

TEST(Stats, UptimeFollowsTheClock) {
    FakeClock c;
    ServerStats s(c.fn());
    EXPECT_EQ(s.uptime_ms(), 0);
    c.ms += 2500;
    EXPECT_EQ(s.uptime_ms(), 2500);
}

TEST(Stats, RecentRateOverTheWindow) {
    FakeClock c;
    c.ms = 5000000;
    ServerStats s(c.fn());
    // 20 requests/second for 10 seconds.
    for (int sec = 0; sec < 10; ++sec) {
        for (int i = 0; i < 20; ++i) s.record_request(false, false);
        c.ms += 1000;
    }
    c.ms -= 1;   // still inside the last second of the window
    EXPECT_NEAR(s.recent_rate(), 20.0, 0.01);
    EXPECT_NEAR(s.average_rate(), 20.0, 0.1);
}

TEST(Stats, RecentRateForgetsOldTraffic) {
    FakeClock c;
    c.ms = 9000000;
    ServerStats s(c.fn());
    for (int i = 0; i < 1000; ++i) s.record_request(true, false);
    c.ms += 30000;                      // 30 s of silence
    EXPECT_DOUBLE_EQ(s.recent_rate(), 0.0);
    EXPECT_NEAR(s.average_rate(), 1000.0 / 30.0, 0.5);   // the lifetime average still remembers
    for (int i = 0; i < 50; ++i) s.record_request(true, false);
    EXPECT_NEAR(s.recent_rate(), 5.0, 0.01);             // 50 requests over the 10 s window
}

TEST(Stats, RateBeforeAFullWindowDividesByElapsedTime) {
    FakeClock c;
    c.ms = 100000;
    ServerStats s(c.fn());
    for (int i = 0; i < 40; ++i) s.record_request(false, false);
    c.ms += 4000;                       // only 4 s have passed
    EXPECT_NEAR(s.recent_rate(), 10.0, 0.01);
}

TEST(Stats, BucketReuseDoesNotLeakOldCounts) {
    FakeClock c;
    c.ms = 0;
    ServerStats s(c.fn());
    s.record_request(false, false);     // second 0
    c.ms = 10000;                       // second 10 maps to the same bucket as second 0
    s.record_request(false, false);
    s.record_request(false, false);
    EXPECT_NEAR(s.recent_rate(), 0.2, 0.001);   // 2 in the window, not 3
}

TEST(Stats, ConcurrentRecordingIsExact) {
    ServerStats s;
    constexpr int T = 8, N = 5000;
    std::vector<std::thread> ts;
    for (int t = 0; t < T; ++t) {
        ts.emplace_back([&, t] {
            for (int i = 0; i < N; ++i) {
                s.record_request(t % 2 == 0, i % 10 == 0);
                if (i % 100 == 0) { s.connection_opened(); s.connection_closed(); }
            }
        });
    }
    for (auto& th : ts) th.join();
    EXPECT_EQ(s.total_requests(), static_cast<uint64_t>(T * N));
    EXPECT_EQ(s.mutation_requests(), static_cast<uint64_t>(T / 2 * N));
    EXPECT_EQ(s.read_requests(), static_cast<uint64_t>(T / 2 * N));
    EXPECT_EQ(s.error_responses(), static_cast<uint64_t>(T * N / 10));
    EXPECT_EQ(s.active_connections(), 0u);
    EXPECT_EQ(s.connections_accepted(), static_cast<uint64_t>(T * N / 100));
}

TEST(Stats, PeakRssIsPlausible) {
    const uint64_t rss = peak_rss_bytes();
    EXPECT_GT(rss, 1u << 20);              // a running test binary is more than 1 MiB
    EXPECT_LT(rss, 64ull << 30);           // ...and less than 64 GiB (catches a KB/bytes mix-up)
    std::vector<char> big(64 << 20, 1);    // touch 64 MiB: the peak can only grow
    EXPECT_GE(peak_rss_bytes(), rss);
    EXPECT_EQ(big[1000], 1);
}

// --- Protocol: the new STATS request/response ---

TEST(StatsProtocol, OpcodeIsStable) {
    EXPECT_EQ(OP_STATS, 0x0F);
    EXPECT_EQ(request_opcode(StatsRequest{}), 0x0F);
    EXPECT_EQ(response_opcode(OP_STATS, StatsResponse{}), 0x800F);
}

TEST(StatsProtocol, RequestRoundTripAndStrictness) {
    auto payload = encode_request(StatsRequest{});
    ASSERT_TRUE(payload.is_ok());
    EXPECT_TRUE(payload.value().empty());
    EXPECT_TRUE(std::holds_alternative<StatsRequest>(decode_request(OP_STATS, payload.value()).value()));
    EXPECT_TRUE(decode_request(OP_STATS, std::vector<uint8_t>{1}).is_err());   // no trailing bytes allowed
}

TEST(StatsProtocol, ResponseRoundTrip) {
    StatsResponse in;
    in.entries = {{"requests_total", "12"}, {"persistence", "enabled"}, {"empty", ""}, {"uptime_seconds", "1.250"}};
    auto payload = encode_response(in);
    ASSERT_TRUE(payload.is_ok());
    auto out = decode_response(response_opcode(OP_STATS, in), payload.value());
    ASSERT_TRUE(out.is_ok());
    const auto& e = std::get<StatsResponse>(out.value()).entries;
    ASSERT_EQ(e.size(), 4u);
    for (size_t i = 0; i < 4; ++i) {
        EXPECT_EQ(e[i].name, in.entries[i].name);
        EXPECT_EQ(e[i].value, in.entries[i].value);
    }
    // Empty list.
    auto empty = decode_response(0x800F, encode_response(StatsResponse{}).value());
    ASSERT_TRUE(empty.is_ok());
    EXPECT_TRUE(std::get<StatsResponse>(empty.value()).entries.empty());
}

TEST(StatsProtocol, MalformedResponsesRejected) {
    auto good = encode_response(StatsResponse{{{"a", "b"}, {"c", "d"}}}).value();
    for (size_t n = 0; n < good.size(); ++n) {
        std::vector<uint8_t> cut(good.begin(), good.begin() + n);
        EXPECT_TRUE(decode_response(0x800F, cut).is_err()) << n;
    }
    std::vector<uint8_t> huge{0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0};
    EXPECT_TRUE(decode_response(0x800F, huge).is_err());   // count far beyond the data: no giant allocation
}
