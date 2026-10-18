#pragma once
// Benchmark harness plumbing (MFS-068). Rules the harness follows:
//   * every reported number comes from a timed run of the real code - nothing is
//     precomputed, estimated or defaulted;
//   * every workload VERIFIES afterwards that the work really happened (counts,
//     contents, state); a run that fails verification or counted errors is reported
//     as invalid rather than as a fast result;
//   * warm-up operations are executed but excluded from the figures;
//   * environment and timer overhead are recorded alongside the results.
#include <sys/resource.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

#include <cstdlib>
#include <filesystem>

#include "minifs/stats.h"

namespace bench {

using Clock = std::chrono::steady_clock;

inline uint64_t now_ns() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
}

struct Params {
    std::string workload;
    uint64_t ops = 0;          // measured operations (per client for concurrent workloads)
    uint64_t warmup = 0;       // executed first, not measured
    uint64_t files = 0;        // size of the pre-populated data set where relevant
    uint64_t clients = 1;
    uint64_t seed = 1;
    std::string sync = "none"; // none | fsync | full  (durable workloads)
    uint64_t data_bytes = 128; // file payload size
};

struct LatencySummary {
    double min_us = 0, p50_us = 0, p95_us = 0, p99_us = 0, max_us = 0, mean_us = 0;
    uint64_t samples = 0;
};

// Nearest-rank percentiles over raw samples (nanoseconds in, microseconds out).
inline LatencySummary summarize(std::vector<uint64_t>& ns) {
    LatencySummary s;
    s.samples = ns.size();
    if (ns.empty()) return s;
    std::sort(ns.begin(), ns.end());
    auto pct = [&](double p) {
        size_t rank = static_cast<size_t>(std::ceil(p * static_cast<double>(ns.size())));
        if (rank < 1) rank = 1;
        return static_cast<double>(ns[rank - 1]) / 1000.0;
    };
    double sum = 0;
    for (uint64_t v : ns) sum += static_cast<double>(v);
    s.min_us = static_cast<double>(ns.front()) / 1000.0;
    s.max_us = static_cast<double>(ns.back()) / 1000.0;
    s.p50_us = pct(0.50);
    s.p95_us = pct(0.95);
    s.p99_us = pct(0.99);
    s.mean_us = sum / static_cast<double>(ns.size()) / 1000.0;
    return s;
}

struct BenchResult {
    std::string workload;
    std::string description;
    Params params;
    uint64_t ops = 0;            // successful measured operations
    uint64_t errors = 0;         // operations that failed or returned wrong data
    double seconds = 0;          // wall time of the measured section
    LatencySummary latency;      // empty for workloads that time a single operation
    bool has_latency = false;
    bool verified = false;
    std::string verification;    // what was checked (or why it failed)
    uint64_t peak_rss_bytes = 0;
    std::vector<std::pair<std::string, double>> metrics;   // workload-specific figures
    std::vector<std::pair<std::string, std::string>> notes;

    double ops_per_sec() const { return seconds > 0 ? static_cast<double>(ops) / seconds : 0; }
    bool valid() const { return verified && errors == 0; }
};

inline std::string json_escape(const std::string& s) {
    std::string out;
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) { char b[8]; std::snprintf(b, sizeof(b), "\\u%04x", c); out += b; }
                else out += static_cast<char>(c);
        }
    }
    return out;
}

inline std::string num(double v) {
    char b[64];
    std::snprintf(b, sizeof(b), "%.3f", v);
    return b;
}

struct Env {
    std::string os, arch, cpu, compiler, optimisation;
    uint64_t cores = 0, ram_bytes = 0;
    double timer_resolution_ns = 0;   // smallest non-zero step the clock reports
    double timer_cost_ns = 0;         // average cost of one clock read
};

inline Env collect_env() {
    Env e;
    struct utsname u;
    if (::uname(&u) == 0) {
        e.os = std::string(u.sysname) + " " + u.release;
        e.arch = u.machine;
    }
    e.cores = static_cast<uint64_t>(::sysconf(_SC_NPROCESSORS_ONLN));
#if defined(__APPLE__)
    char buf[256];
    size_t len = sizeof(buf);
    if (::sysctlbyname("machdep.cpu.brand_string", buf, &len, nullptr, 0) == 0) e.cpu = buf;
    uint64_t mem = 0;
    len = sizeof(mem);
    if (::sysctlbyname("hw.memsize", &mem, &len, nullptr, 0) == 0) e.ram_bytes = mem;
#else
    std::ifstream cpuinfo("/proc/cpuinfo");
    std::string line;
    while (std::getline(cpuinfo, line)) {
        if (line.rfind("model name", 0) == 0 || line.rfind("Model", 0) == 0 || line.rfind("Hardware", 0) == 0) {
            auto p = line.find(':');
            if (p != std::string::npos) { e.cpu = line.substr(p + 2); break; }
        }
    }
    e.ram_bytes = static_cast<uint64_t>(::sysconf(_SC_PHYS_PAGES)) * static_cast<uint64_t>(::sysconf(_SC_PAGE_SIZE));
#endif
    e.compiler = __VERSION__;
#if defined(__OPTIMIZE__)
    e.optimisation = "optimised (-O2)";
#else
    e.optimisation = "UNOPTIMISED (debug build: figures are not representative)";
#endif
    // Clock quality, measured rather than assumed. Resolution: the smallest non-zero difference
    // between consecutive reads (Apple silicon's counter ticks every ~42 ns, so most back-to-back
    // reads are identical). Cost: wall time of a long run of reads divided by their number.
    uint64_t smallest = UINT64_MAX;
    for (int i = 0; i < 200000; ++i) {
        const uint64_t a = now_ns();
        uint64_t b = now_ns();
        while (b == a) b = now_ns();
        smallest = std::min(smallest, b - a);
    }
    e.timer_resolution_ns = static_cast<double>(smallest);
    constexpr int kReads = 2000000;
    volatile uint64_t sink = 0;
    const uint64_t t0 = now_ns();
    for (int i = 0; i < kReads; ++i) sink = now_ns();
    e.timer_cost_ns = static_cast<double>(now_ns() - t0) / kReads;
    (void)sink;
    return e;
}

inline std::string to_json(const BenchResult& r, const Env& e) {
    std::ostringstream o;
    o << "{";
    o << "\"workload\":\"" << json_escape(r.workload) << "\",";
    o << "\"description\":\"" << json_escape(r.description) << "\",";
    o << "\"valid\":" << (r.valid() ? "true" : "false") << ",";
    o << "\"verified\":" << (r.verified ? "true" : "false") << ",";
    o << "\"verification\":\"" << json_escape(r.verification) << "\",";
    o << "\"ops\":" << r.ops << ",\"errors\":" << r.errors << ",";
    o << "\"seconds\":" << num(r.seconds) << ",";
    o << "\"ops_per_sec\":" << num(r.ops_per_sec()) << ",";
    if (r.has_latency) {
        o << "\"latency_us\":{\"samples\":" << r.latency.samples << ",\"min\":" << num(r.latency.min_us)
          << ",\"p50\":" << num(r.latency.p50_us) << ",\"p95\":" << num(r.latency.p95_us)
          << ",\"p99\":" << num(r.latency.p99_us) << ",\"max\":" << num(r.latency.max_us)
          << ",\"mean\":" << num(r.latency.mean_us) << "},";
    }
    o << "\"peak_rss_bytes\":" << r.peak_rss_bytes << ",";
    o << "\"params\":{\"ops\":" << r.params.ops << ",\"warmup\":" << r.params.warmup
      << ",\"files\":" << r.params.files << ",\"clients\":" << r.params.clients
      << ",\"seed\":" << r.params.seed << ",\"sync\":\"" << r.params.sync << "\",\"data_bytes\":"
      << r.params.data_bytes << "},";
    o << "\"metrics\":{";
    for (size_t i = 0; i < r.metrics.size(); ++i) {
        o << (i ? "," : "") << "\"" << json_escape(r.metrics[i].first) << "\":" << num(r.metrics[i].second);
    }
    o << "},\"notes\":{";
    for (size_t i = 0; i < r.notes.size(); ++i) {
        o << (i ? "," : "") << "\"" << json_escape(r.notes[i].first) << "\":\"" << json_escape(r.notes[i].second) << "\"";
    }
    o << "},";
    o << "\"env\":{\"os\":\"" << json_escape(e.os) << "\",\"arch\":\"" << e.arch << "\",\"cpu\":\""
      << json_escape(e.cpu) << "\",\"cores\":" << e.cores << ",\"ram_bytes\":" << e.ram_bytes
      << ",\"compiler\":\"" << json_escape(e.compiler) << "\",\"build\":\"" << json_escape(e.optimisation)
      << "\",\"timer_resolution_ns\":" << num(e.timer_resolution_ns)
      << ",\"timer_cost_ns\":" << num(e.timer_cost_ns) << "}";
    o << "}";
    return o.str();
}

// Deterministic payload so reads can be checked byte for byte.
inline std::vector<uint8_t> payload_for(uint64_t id, size_t bytes) {
    std::vector<uint8_t> v(bytes);
    uint64_t x = id * 0x9E3779B97F4A7C15ull + 1;
    for (auto& b : v) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        b = static_cast<uint8_t>(x);
    }
    return v;
}

// A private scratch directory, removed on destruction.
class TempDir {
public:
    TempDir() {
        char tmpl[] = "/tmp/mfsbenchXXXXXX";
        const char* d = ::mkdtemp(tmpl);
        path_ = d ? d : "";
    }
    ~TempDir() {
        std::error_code ec;
        if (!path_.empty()) std::filesystem::remove_all(path_, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    const std::string& path() const { return path_; }

private:
    std::string path_;
};

inline std::string file_path(uint64_t id, uint64_t dirs = 64) {
    return "/d" + std::to_string(id % dirs) + "/f" + std::to_string(id);
}

}  // namespace bench
