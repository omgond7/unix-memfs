// Direct filesystem benchmarks (MFS-068): the in-memory core with no network and no disk.
#include <random>

#include "bench_workloads.h"
#include "minifs/filesystem.h"

namespace bench {

using namespace minifs;

namespace {
constexpr uint64_t kDirs = 64;

void make_dirs(Filesystem& fs) {
    for (uint64_t d = 0; d < kDirs; ++d) fs.mkdir("/d" + std::to_string(d));
}

// Pre-populates `files` files with deterministic content.
uint64_t populate(Filesystem& fs, uint64_t files, size_t bytes) {
    uint64_t errors = 0;
    for (uint64_t i = 0; i < files; ++i) {
        const std::string path = file_path(i, kDirs);
        if (fs.touch(path).is_err()) ++errors;
        if (fs.write_file(path, payload_for(i, bytes)).is_err()) ++errors;
    }
    return errors;
}
}  // namespace

BenchResult fs_create(const Params& p) {
    BenchResult r;
    r.workload = "fs_create";
    r.description = "Sequential file creation (touch) directly on the in-memory filesystem, spread over 64 directories";
    r.params = p;
    Filesystem fs;
    make_dirs(fs);

    for (uint64_t i = 0; i < p.warmup; ++i) fs.touch(file_path(i, kDirs));

    std::vector<uint64_t> lat;
    lat.reserve(p.ops);
    const uint64_t t0 = now_ns();
    for (uint64_t i = 0; i < p.ops; ++i) {
        const std::string path = file_path(p.warmup + i, kDirs);
        const uint64_t a = now_ns();
        auto res = fs.touch(path);
        const uint64_t b = now_ns();
        lat.push_back(b - a);
        if (res.is_err()) ++r.errors; else ++r.ops;
    }
    r.seconds = static_cast<double>(now_ns() - t0) / 1e9;
    r.latency = summarize(lat);
    r.has_latency = true;

    // Verify: every created file exists and the inode count matches exactly.
    const uint64_t expected_files = p.warmup + p.ops;
    const uint64_t inodes = fs.inode_table().count();
    const uint64_t expected_inodes = 1 + kDirs + expected_files;
    r.verified = inodes == expected_inodes;
    r.verification = "inode count " + std::to_string(inodes) + " == 1 root + " + std::to_string(kDirs) +
                     " dirs + " + std::to_string(expected_files) + " files";
    for (uint64_t i : {uint64_t{0}, expected_files / 2, expected_files - 1}) {
        if (!fs.resolve_path(file_path(i, kDirs)).is_ok()) { r.verified = false; r.verification += "; missing file " + std::to_string(i); }
    }
    r.peak_rss_bytes = minifs::peak_rss_bytes();
    return r;
}

BenchResult fs_read_random(const Params& p) {
    BenchResult r;
    r.workload = "fs_read_random";
    r.description = "Random whole-file reads (" + std::to_string(p.data_bytes) + " bytes) from a pre-populated in-memory filesystem";
    r.params = p;
    Filesystem fs;
    make_dirs(fs);
    r.errors += populate(fs, p.files, p.data_bytes);

    std::mt19937_64 rng(p.seed);
    for (uint64_t i = 0; i < p.warmup; ++i) fs.read_file(file_path(rng() % p.files, kDirs));

    std::vector<uint64_t> lat;
    lat.reserve(p.ops);
    uint64_t bytes_ok = 0;
    const uint64_t t0 = now_ns();
    for (uint64_t i = 0; i < p.ops; ++i) {
        const uint64_t id = rng() % p.files;
        const std::string path = file_path(id, kDirs);
        const uint64_t a = now_ns();
        auto res = fs.read_file(path);
        const uint64_t b = now_ns();
        lat.push_back(b - a);
        // Correctness is checked outside the timed section.
        if (res.is_ok() && res.value() == payload_for(id, p.data_bytes)) { ++r.ops; bytes_ok += res.value().size(); }
        else ++r.errors;
    }
    r.seconds = static_cast<double>(now_ns() - t0) / 1e9;
    r.latency = summarize(lat);
    r.has_latency = true;
    r.verified = r.errors == 0 && r.ops == p.ops;
    r.verification = "every read returned the exact bytes written (" + std::to_string(r.ops) + " of " +
                     std::to_string(p.ops) + " checked)";
    r.metrics.push_back({"mib_per_sec_payload", static_cast<double>(bytes_ok) / (1024.0 * 1024.0) / r.seconds});
    r.peak_rss_bytes = minifs::peak_rss_bytes();
    return r;
}

BenchResult fs_mixed(const Params& p) {
    BenchResult r;
    r.workload = "fs_mixed";
    r.description = "Mixed workload on the in-memory filesystem: 70% reads, 15% overwrites, 10% creates, 5% stat";
    r.params = p;
    Filesystem fs;
    make_dirs(fs);
    r.errors += populate(fs, p.files, p.data_bytes);

    std::mt19937_64 rng(p.seed);
    uint64_t next_new = p.files;
    // Expected state, tracked independently of the filesystem.
    std::vector<uint64_t> version(p.files, 0);   // 0 = original content; n = n-th overwrite
    auto content_for = [&](uint64_t id, uint64_t ver) { return payload_for(id + ver * 1000003ull, p.data_bytes); };

    auto one = [&](bool timed, std::vector<uint64_t>* lat) {
        const unsigned roll = static_cast<unsigned>(rng() % 100);
        const uint64_t a = timed ? now_ns() : 0;
        bool ok = true;
        if (roll < 70) {
            const uint64_t id = rng() % p.files;
            auto res = fs.read_file(file_path(id, kDirs));
            const uint64_t b = timed ? now_ns() : 0;
            ok = res.is_ok() && res.value() == content_for(id, version[id]);
            if (timed) lat->push_back(b - a);
        } else if (roll < 85) {
            const uint64_t id = rng() % p.files;
            auto data = content_for(id, version[id] + 1);
            const uint64_t a2 = timed ? now_ns() : 0;
            auto res = fs.write_file(file_path(id, kDirs), data);
            const uint64_t b = timed ? now_ns() : 0;
            ++version[id];
            ok = res.is_ok();
            if (timed) lat->push_back(b - a2);
        } else if (roll < 95) {
            const uint64_t id = next_new++;
            const std::string path = file_path(id, kDirs);
            const uint64_t a2 = timed ? now_ns() : 0;
            auto res = fs.touch(path);
            const uint64_t b = timed ? now_ns() : 0;
            ok = res.is_ok();
            if (timed) lat->push_back(b - a2);
        } else {
            const uint64_t id = rng() % p.files;
            const std::string path = file_path(id, kDirs);
            const uint64_t a2 = timed ? now_ns() : 0;
            auto res = fs.stat(path);
            const uint64_t b = timed ? now_ns() : 0;
            ok = res.is_ok() && res.value().size == p.data_bytes;
            if (timed) lat->push_back(b - a2);
        }
        return ok;
    };

    for (uint64_t i = 0; i < p.warmup; ++i) one(false, nullptr);
    std::vector<uint64_t> lat;
    lat.reserve(p.ops);
    const uint64_t t0 = now_ns();
    for (uint64_t i = 0; i < p.ops; ++i) {
        if (one(true, &lat)) ++r.ops; else ++r.errors;
    }
    r.seconds = static_cast<double>(now_ns() - t0) / 1e9;
    r.latency = summarize(lat);
    r.has_latency = true;

    // Verify the final state against the independently tracked expectation.
    uint64_t bad = 0;
    for (uint64_t id = 0; id < p.files; ++id) {
        auto res = fs.read_file(file_path(id, kDirs));
        if (!res.is_ok() || res.value() != content_for(id, version[id])) ++bad;
    }
    const uint64_t expected_inodes = 1 + kDirs + next_new;
    r.verified = bad == 0 && fs.inode_table().count() == expected_inodes;
    r.verification = "all " + std::to_string(p.files) + " pre-populated files hold their last-written content (" +
                     std::to_string(bad) + " wrong); inode count " + std::to_string(fs.inode_table().count()) +
                     " == " + std::to_string(expected_inodes);
    r.peak_rss_bytes = minifs::peak_rss_bytes();
    return r;
}

}  // namespace bench
