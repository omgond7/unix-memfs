// Concurrency tests (MFS-044): many real client connections hammer one server.
#include <gtest/gtest.h>

#include <atomic>
#include <future>
#include <map>
#include <random>
#include <thread>

#include "test_util.h"

using namespace minifs;
using E = ErrorCode;
using Bytes = std::vector<uint8_t>;
using minifs_test::Cli;
using minifs_test::TestServer;

namespace {
// Releases all waiting threads at once so requests really overlap.
class StartGate {
public:
    void wait() { future_.wait(); }
    void open() { promise_.set_value(); }
private:
    std::promise<void> promise_;
    std::shared_future<void> future_ = promise_.get_future().share();
};

template <typename Fn>
void run_threads(int n, Fn fn) {
    StartGate gate;
    std::vector<std::thread> ts;
    for (int i = 0; i < n; ++i) ts.emplace_back([&, i] { gate.wait(); fn(i); });
    gate.open();
    for (auto& t : ts) t.join();
}

// Connects before the gate opens (connection setup is not what we are racing).
template <typename Fn>
void run_clients(TestServer& ts, int n, Fn fn) {
    std::vector<std::unique_ptr<Cli>> clients;
    for (int i = 0; i < n; ++i) clients.push_back(std::make_unique<Cli>(ts));
    for (auto& c : clients) ASSERT_TRUE(c->connected());
    run_threads(n, [&](int i) { fn(i, *clients[i]); });
}
}  // namespace

TEST(Concurrent, ConcurrentMkdirSameName) {
    TestServer ts;
    for (int round = 0; round < 5; ++round) {
        const std::string name = "/same" + std::to_string(round);
        std::atomic<int> created{0}, exists{0}, other{0};
        run_clients(ts, 8, [&](int, Cli& c) {
            E e = c.err(MkdirRequest{name});
            if (e == E::OK) created++;
            else if (e == E::ERR_ALREADY_EXISTS) exists++;
            else other++;
        });
        EXPECT_EQ(created.load(), 1) << name;
        EXPECT_EQ(exists.load(), 7) << name;
        EXPECT_EQ(other.load(), 0) << name;
    }
}

TEST(Concurrent, ConcurrentMkdirDifferentDirs) {
    TestServer ts;
    std::atomic<int> failures{0};
    run_clients(ts, 8, [&](int t, Cli& c) {
        const std::string base = "/t" + std::to_string(t);
        if (!c.ok(MkdirRequest{base})) failures++;
        for (int i = 0; i < 25; ++i) {
            if (!c.ok(MkdirRequest{base + "/d" + std::to_string(i)})) failures++;
        }
    });
    EXPECT_EQ(failures.load(), 0);
    Cli check(ts);
    EXPECT_EQ(check.ls("/").size(), 8u);
    for (int t = 0; t < 8; ++t) EXPECT_EQ(check.ls("/t" + std::to_string(t)).size(), 25u);
}

TEST(Concurrent, ConcurrentReadDuringWrite) {
    TestServer ts;
    Cli setup(ts);
    const size_t N = 200 * 1024;
    const Bytes A(N, 0xAA), B(N, 0xBB);
    setup.call(TouchRequest{"/f"});
    ASSERT_TRUE(setup.ok(WriteRequest{"/f", A}));

    std::atomic<bool> done{false};
    std::atomic<int> torn{0}, bad{0}, reads{0};
    run_clients(ts, 5, [&](int i, Cli& c) {
        if (i == 0) {  // writer
            for (int k = 0; k < 40; ++k) {
                if (!c.ok(WriteRequest{"/f", (k % 2) ? A : B})) bad++;
            }
            done = true;
            return;
        }
        while (!done.load()) {
            auto r = c.call(ReadRequest{"/f"});
            auto* rr = std::get_if<ReadResponse>(&r);
            if (!rr) { bad++; continue; }
            reads++;
            // Every read must see the file entirely before or entirely after a write.
            if (rr->data != A && rr->data != B) torn++;
        }
    });
    EXPECT_EQ(torn.load(), 0);
    EXPECT_EQ(bad.load(), 0);
    EXPECT_GT(reads.load(), 0);
}

TEST(Concurrent, ConcurrentDeleteAndAccess) {
    TestServer ts;
    Cli setup(ts);
    setup.call(MkdirRequest{"/victim"});
    for (int i = 0; i < 20; ++i) setup.call(TouchRequest{"/victim/f" + std::to_string(i)});

    std::atomic<bool> deleted{false};
    std::atomic<int> unexpected{0}, late_found{0};
    run_clients(ts, 5, [&](int i, Cli& c) {
        if (i == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            if (!c.ok(RmRfRequest{"/victim"})) unexpected++;
            deleted = true;
            return;
        }
        for (int k = 0; k < 300; ++k) {
            const bool after = deleted.load();
            E e = c.err(StatRequest{"/victim/f" + std::to_string(k % 20)});
            if (e != E::OK && e != E::ERR_NOT_FOUND) unexpected++;
            if (after && e != E::ERR_NOT_FOUND) late_found++;  // started after rm returned
            E l = c.err(LsRequest{"/victim"});
            if (l != E::OK && l != E::ERR_NOT_FOUND) unexpected++;
            if (after && l != E::ERR_NOT_FOUND) late_found++;
        }
    });
    EXPECT_EQ(unexpected.load(), 0);
    EXPECT_EQ(late_found.load(), 0);
    EXPECT_EQ(setup.err(StatRequest{"/victim"}), E::ERR_NOT_FOUND);
}

TEST(Concurrent, ConcurrentFileWritesDifferentFiles) {
    TestServer ts;
    std::atomic<int> failures{0};
    constexpr int T = 8, W = 25;
    run_clients(ts, T, [&](int t, Cli& c) {
        const std::string path = "/file" + std::to_string(t);
        if (!c.ok(TouchRequest{path})) failures++;
        for (int w = 0; w < W; ++w) {
            Bytes data(1000 + w, static_cast<uint8_t>(t * 16 + w));
            if (!c.ok(WriteRequest{path, data})) failures++;
        }
    });
    EXPECT_EQ(failures.load(), 0);
    Cli check(ts);
    for (int t = 0; t < T; ++t) {
        auto r = check.call(ReadRequest{"/file" + std::to_string(t)});
        ASSERT_TRUE(std::holds_alternative<ReadResponse>(r));
        EXPECT_EQ(std::get<ReadResponse>(r).data, Bytes(1000 + W - 1, static_cast<uint8_t>(t * 16 + W - 1)));
    }
}

TEST(Concurrent, ConcurrentLsWhileMutating) {
    TestServer ts;
    std::atomic<int> mutators_done{0}, bad_listing{0}, failed{0};
    constexpr int MUT = 3;
    run_clients(ts, 6, [&](int i, Cli& c) {
        if (i < MUT) {
            for (int k = 0; k < 60; ++k) {
                const std::string p = "/e" + std::to_string(i) + "_" + std::to_string(k % 10);
                c.err(MkdirRequest{p});
                c.err(RmRequest{p});
            }
            mutators_done++;
            return;
        }
        while (mutators_done.load() < MUT) {
            auto r = c.call(LsRequest{"/"});
            auto* l = std::get_if<LsResponse>(&r);
            if (!l) { failed++; continue; }
            for (size_t k = 1; k < l->entries.size(); ++k) {
                if (!(l->entries[k - 1] < l->entries[k])) bad_listing++;  // unsorted or duplicate
            }
            auto ll = c.call(LsLongRequest{"/"});
            if (!std::holds_alternative<LsLongResponse>(ll)) failed++;
        }
    });
    EXPECT_EQ(bad_listing.load(), 0);
    EXPECT_EQ(failed.load(), 0);
}

namespace {
// Walks the tree through the protocol, checking per-directory invariants.
// Returns the number of entries visited, or -1 on an invariant violation.
int walk_and_check(Cli& c, const std::string& dir, int depth, std::string* why) {
    if (depth > 64) { *why = "tree too deep at " + dir; return -1; }
    auto r = c.call(LsLongRequest{dir});
    auto* l = std::get_if<LsLongResponse>(&r);
    if (!l) { *why = "ls -l failed at " + dir; return -1; }
    int count = 0;
    std::string prev;
    for (size_t i = 0; i < l->entries.size(); ++i) {
        const auto& e = l->entries[i];
        if (i > 0 && !(prev < e.name)) { *why = "unsorted/duplicate in " + dir; return -1; }
        prev = e.name;
        ++count;
        const std::string child = (dir == "/" ? "" : dir) + "/" + e.name;
        if (e.type == InodeType::Directory) {
            auto sub = c.call(LsRequest{child});
            auto* sl = std::get_if<LsResponse>(&sub);
            if (!sl) { *why = "ls failed at " + child; return -1; }
            if (e.size != sl->entries.size()) { *why = "child count mismatch at " + child; return -1; }
            int n = walk_and_check(c, child, depth + 1, why);
            if (n < 0) return -1;
            count += n;
        } else {
            auto rd = c.call(ReadRequest{child});
            auto* rr = std::get_if<ReadResponse>(&rd);
            if (!rr || rr->data.size() != e.size) { *why = "file size mismatch at " + child; return -1; }
        }
    }
    return count;
}
}  // namespace

TEST(Concurrent, StressTestRandomOps) {
    TestServer ts;
    const std::vector<std::string> names = {"a", "b", "c", "d"};
    std::atomic<int> disallowed{0};
    std::atomic<int> total{0};

    run_clients(ts, 6, [&](int t, Cli& c) {
        std::mt19937 rng(1000 + t);
        auto pick = [&](size_t n) { return static_cast<size_t>(rng() % n); };
        auto path = [&] {
            std::string p = rng() % 3 == 0 ? "" : "/";
            int depth = 1 + static_cast<int>(rng() % 3);
            for (int i = 0; i < depth; ++i) p += (i ? "/" : "") + names[pick(names.size())];
            return p;
        };
        for (int i = 0; i < 250; ++i) {
            Request req;
            switch (rng() % 11) {
                case 0: req = MkdirRequest{path()}; break;
                case 1: req = TouchRequest{path()}; break;
                case 2: req = RmRequest{path()}; break;
                case 3: req = RmRfRequest{path()}; break;
                case 4: req = WriteRequest{path(), Bytes(rng() % 300, static_cast<uint8_t>(rng()))}; break;
                case 5: req = ReadRequest{path()}; break;
                case 6: req = MvRequest{path(), path()}; break;
                case 7: req = LsRequest{rng() % 2 ? path() : ""}; break;
                case 8: req = StatRequest{path()}; break;
                case 9: req = CdRequest{rng() % 4 ? path() : "/"}; break;
                default: req = AppendRequest{path(), Bytes(rng() % 50, 7)}; break;
            }
            total++;
            E e = c.err(req);
            switch (e) {
                case E::OK: case E::ERR_NOT_FOUND: case E::ERR_ALREADY_EXISTS:
                case E::ERR_NOT_A_DIRECTORY: case E::ERR_IS_A_DIRECTORY: case E::ERR_NOT_EMPTY:
                case E::ERR_INVALID_PATH: case E::ERR_CWD_DELETED: case E::ERR_ROOT_PROTECTED:
                    break;  // legitimate outcomes of racing operations
                default:
                    disallowed++;
            }
        }
    });
    EXPECT_EQ(total.load(), 6 * 250);
    EXPECT_EQ(disallowed.load(), 0);

    Cli check(ts);
    std::string why;
    EXPECT_GE(walk_and_check(check, "/", 0, &why), 0) << why;
}

TEST(Concurrent, SessionsAreCleanedUpAfterStress) {
    TestServer ts;
    run_clients(ts, 6, [&](int t, Cli& c) {
        for (int i = 0; i < 20; ++i) c.err(TouchRequest{"/s" + std::to_string(t) + "_" + std::to_string(i)});
    });
    for (int i = 0; i < 200 && ts.server().session_count() != 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(ts.server().session_count(), 0u);
}
