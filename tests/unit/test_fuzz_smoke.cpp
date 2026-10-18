// A bounded run of the fuzz harness inside the normal test suite, so decoder robustness
// is exercised by every `make test` and, importantly, under ASan/UBSan/TSan builds.
// (The long-running fuzzing is `make fuzz`.)
#include <gtest/gtest.h>

#include "fuzz_target.h"

using namespace minifs_fuzz;

namespace {
void run_target(int target, uint64_t iterations, uint64_t seed) {
    static const auto corpus = seed_corpus();
    std::mt19937_64 rng(seed);
    Stats stats;
    uint64_t done = 0;
    while (done < iterations) {
        auto input = mutate(rng, corpus);
        if (input.empty()) continue;
        input[0] = static_cast<uint8_t>(target);   // aim every input at this decoder
        fuzz_one(input.data(), input.size(), &stats);
        ++done;
    }
    EXPECT_EQ(stats.runs[target], iterations);
    // The mutations are derived from valid messages, so a healthy share must still decode:
    // otherwise the harness would only be testing the "reject garbage" path.
    // (The snapshot decoder enforces strict whole-filesystem consistency, so most mutants are
    // legitimately rejected; it only needs to be reached and to accept some.)
    const uint64_t floor = target == 4 ? 20 : iterations / 100;
    EXPECT_GT(stats.accepted[target], floor) << "target " << target << " rarely reaches deep parsing";
}
}  // namespace

TEST(FuzzSmoke, FuzzFrameDecoder) { run_target(0, 100000, 1); }
TEST(FuzzSmoke, FuzzRequestDecoder) { run_target(1, 100000, 2); }
TEST(FuzzSmoke, FuzzResponseDecoder) { run_target(2, 100000, 3); }
TEST(FuzzSmoke, FuzzWalDecoder) { run_target(3, 100000, 4); }
TEST(FuzzSmoke, FuzzSnapshotDecoder) { run_target(4, 50000, 5); }

TEST(FuzzSmoke, SeedCorpusIsAcceptedByItsDecoder) {
    Stats stats;
    for (const auto& s : seed_corpus()) {
        EXPECT_TRUE(fuzz_one(s.data(), s.size(), &stats)) << "a seed was rejected";
    }
    for (int t = 0; t < kTargets; ++t) EXPECT_GT(stats.accepted[t], 0u) << "target " << t;
}

TEST(FuzzSmoke, EmptyAndTinyInputs) {
    EXPECT_FALSE(fuzz_one(nullptr, 0));
    for (int t = 0; t < kTargets; ++t) {
        uint8_t b[1] = {static_cast<uint8_t>(t)};
        EXPECT_FALSE(fuzz_one(b, 1));
        uint8_t c[3] = {static_cast<uint8_t>(t), 0xFF, 0xFF};
        fuzz_one(c, 3);
    }
}

TEST(FuzzSmoke, KnownHostileInputs) {
    // Length fields that claim far more data than exists must not allocate or read out of bounds.
    const Bytes hostile[] = {
        {2, 0x03, 0x80, 0xFF, 0xFF, 0xFF, 0xFF},                                  // ls -l response claiming 4G entries
        {2, 0x02, 0x80, 0xFF, 0xFF, 0xFF, 0xFF, 1, 2, 3},                         // ls response, huge count
        {1, 0x0A, 0x00, 0xFF, 0xFF, 'x'},                                         // write: path longer than the buffer
        {1, 0x0A, 0x00, 0x01, 0x00, '/', 0xFF, 0xFF, 0xFF, 0xFF},                 // write: data length 4G
        {0, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0},                      // frame length 4G
        {3, 0xFF, 0xFF, 0xFF, 0xFF},                                              // WAL record length 4G
        {3, 14, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x0E, 0},            // WAL: header only, wrong checksum
        {4, 'M', 'F', 'S', 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
         0, 0, 0, 0},                                                             // snapshot: 2^64 inodes claimed
    };
    for (const auto& h : hostile) fuzz_one(h.data(), h.size());
    SUCCEED();
}

TEST(FuzzSmoke, ExtremeTimestampsAreRejectedNotOverflowed) {
    // Regression: a microsecond count near INT64_MAX overflowed when converted to
    // nanoseconds (system_clock on Linux), which is undefined behaviour.
    using namespace minifs;
    for (int64_t us : {INT64_MAX, INT64_MIN, INT64_MAX / 1000 + 1, -(INT64_MAX / 1000) - 1}) {
        ByteWriter w;
        w.put_i64(us);
        Bytes payload = w.finish();
        Bytes req = encode_request(MkdirRequest{"/x"}).value();
        payload.insert(payload.end(), req.begin(), req.end());
        EXPECT_EQ(decode_wal_payload(WalRecordType::Mkdir, payload).error(), ErrorCode::ERR_DATA_CORRUPT) << us;
    }
    ByteWriter ok;
    ok.put_i64(1700000000123456);
    Bytes good = ok.finish();
    Bytes req = encode_request(MkdirRequest{"/x"}).value();
    good.insert(good.end(), req.begin(), req.end());
    EXPECT_TRUE(decode_wal_payload(WalRecordType::Mkdir, good).is_ok());
}
