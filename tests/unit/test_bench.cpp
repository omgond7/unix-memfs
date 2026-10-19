// Tests of the benchmark harness itself (MFS-068): the statistics are right, the JSON is
// well formed, and every workload produces a VALID result (its self-verification passed)
// on a tiny data set, so a broken benchmark fails the suite instead of publishing numbers.
#include <gtest/gtest.h>

#include <cmath>

#include "bench_common.h"
#include "bench_workloads.h"
#include "minifs/log.h"

using namespace bench;

namespace {
std::vector<uint64_t> micros(std::initializer_list<uint64_t> us) {
    std::vector<uint64_t> v;
    for (uint64_t u : us) v.push_back(u * 1000);   // to nanoseconds
    return v;
}
bool balanced(const std::string& s) {
    int braces = 0;
    bool in_str = false;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && in_str) { ++i; continue; }
        if (s[i] == '"') in_str = !in_str;
        else if (!in_str && s[i] == '{') ++braces;
        else if (!in_str && s[i] == '}') --braces;
        if (braces < 0) return false;
    }
    return braces == 0 && !in_str;
}
}  // namespace

TEST(BenchStats, NearestRankPercentiles) {
    std::vector<uint64_t> v;
    for (uint64_t i = 1; i <= 100; ++i) v.push_back(i * 1000);   // 1..100 us
    LatencySummary s = summarize(v);
    EXPECT_EQ(s.samples, 100u);
    EXPECT_DOUBLE_EQ(s.min_us, 1.0);
    EXPECT_DOUBLE_EQ(s.p50_us, 50.0);
    EXPECT_DOUBLE_EQ(s.p95_us, 95.0);
    EXPECT_DOUBLE_EQ(s.p99_us, 99.0);
    EXPECT_DOUBLE_EQ(s.max_us, 100.0);
    EXPECT_DOUBLE_EQ(s.mean_us, 50.5);
}

TEST(BenchStats, SmallAndUnsortedInputs) {
    auto three = micros({30, 10, 20});
    LatencySummary s = summarize(three);
    EXPECT_DOUBLE_EQ(s.p50_us, 20.0);    // rank ceil(1.5) = 2
    EXPECT_DOUBLE_EQ(s.p99_us, 30.0);    // rank ceil(2.97) = 3
    EXPECT_DOUBLE_EQ(s.min_us, 10.0);

    auto one = micros({7});
    s = summarize(one);
    EXPECT_DOUBLE_EQ(s.p50_us, 7.0);
    EXPECT_DOUBLE_EQ(s.p99_us, 7.0);
    EXPECT_DOUBLE_EQ(s.min_us, s.max_us);

    std::vector<uint64_t> none;
    s = summarize(none);
    EXPECT_EQ(s.samples, 0u);
    EXPECT_DOUBLE_EQ(s.p50_us, 0.0);
}

TEST(BenchStats, OutliersLandInTheTailNotTheMedian) {
    std::vector<uint64_t> v(1000, 1000);   // 1000 x 1 us
    v[500] = 5000000;                      // one 5 ms outlier
    LatencySummary s = summarize(v);
    EXPECT_DOUBLE_EQ(s.p50_us, 1.0);
    EXPECT_DOUBLE_EQ(s.p99_us, 1.0);       // 1 in 1000 is beyond the 99th percentile
    EXPECT_DOUBLE_EQ(s.max_us, 5000.0);
    EXPECT_GT(s.mean_us, s.p50_us);
}

TEST(BenchResultType, ValidRequiresVerificationAndNoErrors) {
    BenchResult r;
    EXPECT_FALSE(r.valid());               // unverified
    r.verified = true;
    EXPECT_TRUE(r.valid());
    r.errors = 1;
    EXPECT_FALSE(r.valid());               // any error invalidates the run
    r.errors = 0;
    r.verified = false;
    EXPECT_FALSE(r.valid());
    r.seconds = 2;
    r.ops = 10;
    EXPECT_DOUBLE_EQ(r.ops_per_sec(), 5.0);
    r.seconds = 0;
    EXPECT_DOUBLE_EQ(r.ops_per_sec(), 0.0);   // no division by zero
}

TEST(BenchJson, WellFormedAndEscaped) {
    BenchResult r;
    r.workload = "w";
    r.description = "has \"quotes\", a\nnewline and a \\ backslash";
    r.verified = true;
    r.verification = "ok";
    r.ops = 5;
    r.seconds = 0.5;
    r.has_latency = true;
    std::vector<uint64_t> lat = micros({1, 2, 3});
    r.latency = summarize(lat);
    r.metrics.push_back({"m", 1.5});
    r.notes.push_back({"k", "v \"x\""});
    Env e;
    e.cpu = "Some \"CPU\"";
    const std::string j = to_json(r, e);
    EXPECT_TRUE(balanced(j)) << j;
    EXPECT_NE(j.find("\"valid\":true"), std::string::npos);
    EXPECT_NE(j.find("\"ops_per_sec\":10.000"), std::string::npos);
    EXPECT_NE(j.find("\\n"), std::string::npos);
    EXPECT_NE(j.find("\\\"quotes\\\""), std::string::npos);
    EXPECT_EQ(j.find('\n'), std::string::npos);          // one JSON object per line
    EXPECT_EQ(j.find("nan"), std::string::npos);
    EXPECT_NE(j.find("\"timer_resolution_ns\""), std::string::npos);
    r.errors = 2;
    EXPECT_NE(to_json(r, e).find("\"valid\":false"), std::string::npos);
}

TEST(BenchEnv, MeasuresTheClockInsteadOfAssumingIt) {
    Env e = collect_env();
    EXPECT_GT(e.timer_resolution_ns, 0.0);
    EXPECT_LT(e.timer_resolution_ns, 1e6);    // finer than a millisecond
    EXPECT_GT(e.timer_cost_ns, 0.0);
    EXPECT_LT(e.timer_cost_ns, 1e5);
    EXPECT_GT(e.cores, 0u);
    EXPECT_GT(e.ram_bytes, 0u);
    EXPECT_FALSE(e.os.empty());
    EXPECT_FALSE(e.compiler.empty());
    // The string states what this build actually is, so a debug build cannot pass as a benchmark build.
#if defined(__OPTIMIZE__)
    EXPECT_EQ(e.optimisation.rfind("optimised", 0), 0u);
#else
    EXPECT_EQ(e.optimisation.rfind("UNOPTIMISED", 0), 0u);
#endif
}

TEST(BenchData, PayloadsAreDeterministicAndDistinct) {
    EXPECT_EQ(payload_for(5, 64), payload_for(5, 64));
    EXPECT_NE(payload_for(5, 64), payload_for(6, 64));
    EXPECT_EQ(payload_for(5, 64).size(), 64u);
    EXPECT_TRUE(payload_for(5, 0).empty());
    EXPECT_EQ(file_path(130, 64), "/d2/f130");
}

// --- Every workload, tiny, must verify itself ---

namespace {
Params tiny(uint64_t ops, uint64_t files = 0) {
    Params p;
    p.ops = ops;
    p.warmup = 5;
    p.files = files;
    p.seed = 3;
    return p;
}
void expect_valid(const BenchResult& r, uint64_t expected_ops) {
    EXPECT_TRUE(r.verified) << r.workload << ": " << r.verification;
    EXPECT_EQ(r.errors, 0u) << r.workload;
    EXPECT_EQ(r.ops, expected_ops) << r.workload;
    EXPECT_TRUE(r.valid()) << r.workload;
    EXPECT_GT(r.seconds, 0.0) << r.workload;
    EXPECT_FALSE(r.verification.empty()) << r.workload;
    EXPECT_GT(r.peak_rss_bytes, 0u) << r.workload;
    if (r.has_latency) {
        EXPECT_EQ(r.latency.samples, expected_ops) << r.workload;
        EXPECT_LE(r.latency.p50_us, r.latency.p95_us) << r.workload;
        EXPECT_LE(r.latency.p95_us, r.latency.p99_us) << r.workload;
        EXPECT_LE(r.latency.p99_us, r.latency.max_us) << r.workload;
        EXPECT_LE(r.latency.min_us, r.latency.p50_us) << r.workload;
    }
}
}  // namespace

TEST(BenchWorkloads, DirectFilesystem) {
    expect_valid(fs_create(tiny(300)), 300);
    expect_valid(fs_read_random(tiny(300, 100)), 300);
    expect_valid(fs_mixed(tiny(300, 100)), 300);
}

TEST(BenchWorkloads, ThroughTheProtocol) {
    expect_valid(srv_create(tiny(100)), 100);
    expect_valid(srv_read_random(tiny(100, 50)), 100);
    expect_valid(srv_read_tcp(tiny(100, 50)), 100);
    expect_valid(srv_read_tls(tiny(100, 50)), 100);
    expect_valid(srv_mixed(tiny(100, 50)), 100);
    Params d = tiny(50);
    d.sync = "none";
    expect_valid(srv_create_durable(d), 50);
}

TEST(BenchWorkloads, Concurrent) {
    Params p = tiny(60, 50);
    p.clients = 3;
    expect_valid(srv_concurrent_read(p), 180);
    expect_valid(srv_concurrent_create(p), 180);
}

TEST(BenchWorkloads, Recovery) {
    Params p = tiny(40, 60);
    BenchResult w = recovery_wal(p);
    EXPECT_TRUE(w.valid()) << w.verification;
    BenchResult s = recovery_snapshot(p);
    EXPECT_TRUE(s.valid()) << s.verification;
    BenchResult sw = recovery_snapshot_plus_wal(p);
    EXPECT_TRUE(sw.valid()) << sw.verification;
    // The replayed record counts are what distinguishes the three scenarios.
    auto metric = [](const BenchResult& r, const std::string& k) {
        for (const auto& m : r.metrics) if (m.first == k) return m.second;
        return -1.0;
    };
    EXPECT_GT(metric(w, "log_records_replayed"), 0.0);
    EXPECT_EQ(metric(s, "log_records_replayed"), 0.0);
    EXPECT_EQ(metric(sw, "log_records_replayed"), 40.0);
}

TEST(BenchWorkloads, ResultsReflectWhatHappened) {
    // A different amount of work must give different counts, not canned figures.
    BenchResult a = fs_create(tiny(100));
    BenchResult b = fs_create(tiny(400));
    EXPECT_EQ(a.ops, 100u);
    EXPECT_EQ(b.ops, 400u);
    EXPECT_NE(a.verification, b.verification);
    EXPECT_EQ(a.latency.samples, 100u);
    EXPECT_EQ(b.latency.samples, 400u);
}
