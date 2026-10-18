// Deterministic mutation fuzzer: the same harness as libFuzzer, driven by a seeded PRNG,
// so it runs with any compiler (Apple clang has no libFuzzer runtime).
//
// usage: fuzz_standalone [iterations_per_target=100000] [seed=1]
//        fuzz_standalone --dump-corpus DIR     write the seed inputs as files (to seed libFuzzer)
// Exits 0 if nothing crashed or violated a property (a violation aborts).
#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "fuzz_target.h"

int main(int argc, char** argv) {
    if (argc == 3 && std::strcmp(argv[1], "--dump-corpus") == 0) {
        const auto seeds = minifs_fuzz::seed_corpus();
        for (size_t i = 0; i < seeds.size(); ++i) {
            const std::string path = std::string(argv[2]) + "/seed_" + std::to_string(i);
            int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd < 0) { std::perror(path.c_str()); return 1; }
            const ssize_t w = ::write(fd, seeds[i].data(), seeds[i].size());
            ::close(fd);
            if (w != static_cast<ssize_t>(seeds[i].size())) return 1;
        }
        std::printf("wrote %zu seed inputs to %s\n", seeds.size(), argv[2]);
        return 0;
    }
    const uint64_t per_target = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 100000;
    const uint64_t seed = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 1;

    const auto corpus = minifs_fuzz::seed_corpus();
    std::mt19937_64 rng(seed);
    minifs_fuzz::Stats stats;
    const char* names[] = {"frame decoders", "request decoder", "response decoder", "WAL record decoder",
                           "snapshot decoder"};

    // Seeds themselves must be accepted: proves each decoder is actually being reached.
    for (const auto& s : corpus) minifs_fuzz::fuzz_one(s.data(), s.size(), &stats);

    // Mutate until every target has had its share of iterations.
    uint64_t total = 0;
    bool done = false;
    while (!done) {
        auto input = minifs_fuzz::mutate(rng, corpus);
        if (input.empty()) continue;
        const int target = input[0] % minifs_fuzz::kTargets;
        if (stats.runs[target] >= per_target) {
            done = true;
            for (int t = 0; t < minifs_fuzz::kTargets; ++t) done = done && stats.runs[t] >= per_target;
            continue;
        }
        minifs_fuzz::fuzz_one(input.data(), input.size(), &stats);
        ++total;
    }

    std::printf("fuzz_standalone: seed=%llu, %llu mutated inputs, no crashes, no property violations\n",
                static_cast<unsigned long long>(seed), static_cast<unsigned long long>(total));
    for (int t = 0; t < minifs_fuzz::kTargets; ++t) {
        std::printf("  %-18s %8llu runs, %8llu fully accepted\n", names[t],
                    static_cast<unsigned long long>(stats.runs[t]), static_cast<unsigned long long>(stats.accepted[t]));
    }
    return 0;
}
