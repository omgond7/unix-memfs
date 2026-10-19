// MiniFS benchmark driver (MFS-068).
//
//   bench --list
//   bench --workload NAME [--ops N] [--warmup W] [--files F] [--clients C] [--sync none|fsync|full]
//         [--bytes B] [--seed S]
//
// Runs ONE workload in this process (so peak memory is that workload's alone), prints one
// JSON object on stdout and a one-line summary on stderr. Exit status: 0 = valid result,
// 3 = the run completed but is INVALID (errors or failed verification), 2 = usage error.
// scripts/run_benchmarks.py runs the full matrix and records the results.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>

#include "bench_workloads.h"
#include "minifs/log.h"

namespace {
using namespace bench;

struct Entry {
    std::function<BenchResult(const Params&)> fn;
    uint64_t ops, warmup, files;   // defaults
};

const std::map<std::string, Entry>& registry() {
    static const std::map<std::string, Entry> r = {
        {"fs_create", {fs_create, 200000, 5000, 0}},
        {"fs_read_random", {fs_read_random, 500000, 5000, 20000}},
        {"fs_mixed", {fs_mixed, 300000, 5000, 10000}},
        {"srv_create", {srv_create, 20000, 500, 0}},
        {"srv_create_durable", {srv_create_durable, 5000, 100, 0}},
        {"srv_read_random", {srv_read_random, 50000, 1000, 5000}},
        {"srv_read_tcp", {srv_read_tcp, 50000, 1000, 5000}},
        {"srv_read_tls", {srv_read_tls, 50000, 1000, 5000}},
        {"srv_mixed", {srv_mixed, 30000, 1000, 5000}},
        {"srv_concurrent_read", {srv_concurrent_read, 20000, 0, 5000}},
        {"srv_concurrent_create", {srv_concurrent_create, 5000, 0, 0}},
        {"recovery_wal", {recovery_wal, 0, 0, 10000}},
        {"recovery_snapshot", {recovery_snapshot, 0, 0, 20000}},
        {"recovery_snapshot_plus_wal", {recovery_snapshot_plus_wal, 2000, 0, 20000}},
    };
    return r;
}

void usage() {
    std::fprintf(stderr,
                 "usage: bench --list | --workload NAME [--ops N] [--warmup W] [--files F] [--clients C]\n"
                 "             [--sync none|fsync|full] [--bytes B] [--seed S]\n");
}

bool parse_u64(const char* s, uint64_t* out) {
    char* end = nullptr;
    errno = 0;
    unsigned long long v = std::strtoull(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') return false;
    *out = v;
    return true;
}
}  // namespace

int main(int argc, char** argv) {
    minifs::Logger::instance().set_level(minifs::LogLevel::Off);

    Params p;
    bool ops_set = false, warmup_set = false, files_set = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto value = [&]() -> const char* {
            if (i + 1 >= argc) { usage(); std::exit(2); }
            return argv[++i];
        };
        uint64_t v;
        if (a == "--list") {
            for (const auto& kv : registry()) std::printf("%s\n", kv.first.c_str());
            return 0;
        } else if (a == "--workload") p.workload = value();
        else if (a == "--ops" && parse_u64(value(), &v)) { p.ops = v; ops_set = true; }
        else if (a == "--warmup" && parse_u64(value(), &v)) { p.warmup = v; warmup_set = true; }
        else if (a == "--files" && parse_u64(value(), &v)) { p.files = v; files_set = true; }
        else if (a == "--clients" && parse_u64(value(), &v)) p.clients = v;
        else if (a == "--bytes" && parse_u64(value(), &v)) p.data_bytes = v;
        else if (a == "--seed" && parse_u64(value(), &v)) p.seed = v;
        else if (a == "--sync") p.sync = value();
        else { usage(); return 2; }
    }
    auto it = registry().find(p.workload);
    if (it == registry().end()) { usage(); return 2; }
    if (p.sync != "none" && p.sync != "fsync" && p.sync != "full") { usage(); return 2; }
    if (p.clients == 0) { usage(); return 2; }
    if (!ops_set) p.ops = it->second.ops;
    if (!warmup_set) p.warmup = it->second.warmup;
    if (!files_set) p.files = it->second.files;
    if (p.files == 0 && (p.workload.find("read") != std::string::npos || p.workload.find("mixed") != std::string::npos)) {
        std::fprintf(stderr, "bench: %s needs --files > 0\n", p.workload.c_str());
        return 2;
    }

    const Env env = collect_env();
    BenchResult r = it->second.fn(p);
    r.peak_rss_bytes = r.peak_rss_bytes ? r.peak_rss_bytes : minifs::peak_rss_bytes();

    std::printf("%s\n", to_json(r, env).c_str());
    std::fprintf(stderr, "%-28s %s  ops=%llu errors=%llu %.3fs %.0f ops/s  [%s]\n", r.workload.c_str(),
                 r.valid() ? "valid  " : "INVALID", static_cast<unsigned long long>(r.ops),
                 static_cast<unsigned long long>(r.errors), r.seconds, r.ops_per_sec(), r.verification.c_str());
    return r.valid() ? 0 : 3;
}
