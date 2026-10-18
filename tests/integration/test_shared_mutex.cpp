#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <thread>

#include "test_util.h"

using namespace minifs;
using minifs_test::TestServer;
using namespace std::chrono_literals;

// These tests hold the server's lock from the outside to prove which requests
// share it and which exclude each other.

TEST(SharedMutex, ConcurrentReads) {
    Server server;
    Session a(1), b(2);
    std::shared_lock<std::shared_mutex> held(server.fs_mutex());  // a reader is "in progress"
    // Other readers are not blocked by it.
    auto f1 = std::async(std::launch::async, [&] { return server.dispatch(LsRequest{"/"}, a); });
    auto f2 = std::async(std::launch::async, [&] { return server.dispatch(PwdRequest{}, b); });
    ASSERT_EQ(f1.wait_for(2s), std::future_status::ready);
    ASSERT_EQ(f2.wait_for(2s), std::future_status::ready);
    EXPECT_TRUE(std::holds_alternative<LsResponse>(f1.get()));
    EXPECT_TRUE(std::holds_alternative<PwdResponse>(f2.get()));
}

TEST(SharedMutex, ExclusiveWrite) {
    Server server;
    Session s(1);
    std::atomic<bool> finished{false};
    std::future<Response> w;
    {
        std::shared_lock<std::shared_mutex> held(server.fs_mutex());
        w = std::async(std::launch::async, [&] {
            Response r = server.dispatch(MkdirRequest{"/d"}, s);
            finished = true;
            return r;
        });
        std::this_thread::sleep_for(150ms);
        EXPECT_FALSE(finished.load()) << "a write ran while a reader held the lock";
    }
    ASSERT_EQ(w.wait_for(2s), std::future_status::ready);
    EXPECT_TRUE(std::holds_alternative<OkResponse>(w.get()));
}

TEST(SharedMutex, ReadsWaitForWriter) {
    Server server;
    Session s(1);
    std::atomic<bool> finished{false};
    std::future<Response> r;
    {
        std::unique_lock<std::shared_mutex> held(server.fs_mutex());  // a writer is "in progress"
        r = std::async(std::launch::async, [&] {
            Response x = server.dispatch(LsRequest{"/"}, s);
            finished = true;
            return x;
        });
        std::this_thread::sleep_for(150ms);
        EXPECT_FALSE(finished.load()) << "a read ran during a write";
    }
    ASSERT_EQ(r.wait_for(2s), std::future_status::ready);
    EXPECT_TRUE(std::holds_alternative<LsResponse>(r.get()));
}

TEST(SharedMutex, ReadDuringNoWrite) {
    Server server;
    Session s(1);
    server.dispatch(MkdirRequest{"/a"}, s);
    auto r = server.dispatch(LsRequest{"/"}, s);   // no lock held by anyone: proceeds at once
    EXPECT_EQ(std::get<LsResponse>(r).entries, std::vector<std::string>{"a"});
}

TEST(SharedMutex, EveryMutationTakesTheExclusiveLock) {
    Server server;
    Session s(1);
    server.dispatch(TouchRequest{"/f"}, s);
    server.dispatch(MkdirRequest{"/d"}, s);
    const std::vector<Request> mutations = {
        MkdirRequest{"/m"}, TouchRequest{"/t"}, RmRequest{"/t"}, RmRfRequest{"/m"},
        WriteRequest{"/f", {1}}, AppendRequest{"/f", {2}}, TruncateRequest{"/f"},
        MvRequest{"/f", "/g"}};
    for (const Request& req : mutations) {
        std::atomic<bool> finished{false};
        std::future<Response> f;
        {
            std::shared_lock<std::shared_mutex> held(server.fs_mutex());
            f = std::async(std::launch::async, [&] { auto r = server.dispatch(req, s); finished = true; return r; });
            std::this_thread::sleep_for(60ms);
            EXPECT_FALSE(finished.load()) << "opcode " << request_opcode(req);
        }
        f.get();
    }
}

TEST(SharedMutex, EveryReadOnlyRequestSharesTheLock) {
    Server server;
    Session s(1);
    server.dispatch(TouchRequest{"/f"}, s);
    const std::vector<Request> reads = {
        PwdRequest{}, LsRequest{"/"}, LsLongRequest{"/"}, CdRequest{"/"}, StatRequest{"/f"},
        ReadRequest{"/f"}, HelloRequest{1}};
    std::shared_lock<std::shared_mutex> held(server.fs_mutex());
    for (const Request& req : reads) {
        auto f = std::async(std::launch::async, [&] { return server.dispatch(req, s); });
        EXPECT_EQ(f.wait_for(2s), std::future_status::ready) << "opcode " << request_opcode(req);
        f.wait();
    }
}
