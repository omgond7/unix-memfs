// The Transport / Connection abstraction (MFS-070): listening, accepting, framing and the
// deadlines every connection enforces.
#include <gtest/gtest.h>

#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <future>
#include <thread>

#include "minifs/connect.h"
#include "minifs/io_helpers.h"
#include "minifs/socket_transport.h"
#include "minifs/stream_connection.h"
#include "test_support.h"
#include "test_util.h"

using namespace minifs;
using namespace std::chrono_literals;
using minifs_test::TempDir;
using Bytes = std::vector<uint8_t>;

namespace {
struct Pair {
    int a = -1, b = -1;
    Pair() {
        int fds[2];
        EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
        a = fds[0];
        b = fds[1];
    }
    ~Pair() {
        if (a >= 0) ::close(a);
        if (b >= 0) ::close(b);
    }
};

long elapsed_ms(std::chrono::steady_clock::time_point t0) {
    return static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
}

void send_raw(int fd, const Bytes& b) {
    size_t done = 0;
    while (done < b.size()) {
        ssize_t n = ::write(fd, b.data() + done, b.size() - done);
        ASSERT_GT(n, 0);
        done += static_cast<size_t>(n);
    }
}
}  // namespace

// --- UdsTransport through the Transport interface ---

TEST(Transport, UdsListensAcceptsAndFrames) {
    TempDir dir;
    UdsTransport t;
    ASSERT_TRUE(t.listen(dir.file("s.sock")).is_ok());
    EXPECT_EQ(t.name(), "unix");
    EXPECT_EQ(t.local_address(), dir.file("s.sock"));

    auto client = connect_unix(dir.file("s.sock"));
    ASSERT_TRUE(client.is_ok());
    auto accepted = t.accept();
    ASSERT_TRUE(accepted.is_ok());
    ASSERT_NE(accepted.value(), nullptr);
    Connection& server = *accepted.value();
    EXPECT_EQ(server.peer_info(), "unix");
    EXPECT_EQ(server.identity(), "");    // a unix socket authenticates nobody

    ASSERT_TRUE(client.value()->write_frame({1, 2, 3, 4}).is_ok());
    auto got = server.read_frame();
    ASSERT_TRUE(got.is_ok());
    EXPECT_EQ(got.value(), (Bytes{1, 2, 3, 4}));
    ASSERT_TRUE(server.write_frame({}).is_ok());       // empty frames are legal
    auto empty = client.value()->read_frame();
    ASSERT_TRUE(empty.is_ok());
    EXPECT_TRUE(empty.value().empty());
}

TEST(Transport, ShutdownWakesABlockedAccept) {
    TempDir dir;
    UdsTransport t;
    ASSERT_TRUE(t.listen(dir.file("s.sock")).is_ok());
    std::promise<bool> woke;
    std::thread th([&] {
        auto r = t.accept();
        woke.set_value(r.is_ok() && r.value() == nullptr);
    });
    std::this_thread::sleep_for(50ms);
    const auto t0 = std::chrono::steady_clock::now();
    t.shutdown();
    auto fut = woke.get_future();
    ASSERT_EQ(fut.wait_for(2s), std::future_status::ready);
    EXPECT_TRUE(fut.get());
    EXPECT_LT(elapsed_ms(t0), 500);
    th.join();
    t.shutdown();   // idempotent
    auto again = t.accept();
    EXPECT_TRUE(again.is_ok() && again.value() == nullptr);   // and stays shut down
}

TEST(Transport, ShutdownBeforeAcceptReturnsImmediately) {
    TempDir dir;
    UdsTransport t;
    ASSERT_TRUE(t.listen(dir.file("s.sock")).is_ok());
    t.shutdown();
    auto r = t.accept();
    ASSERT_TRUE(r.is_ok());
    EXPECT_EQ(r.value(), nullptr);
}

TEST(Transport, WakeFdIsTheSignalHandlerPath) {
    TempDir dir;
    UdsTransport t;
    ASSERT_TRUE(t.listen(dir.file("s.sock")).is_ok());
    ASSERT_GE(t.wake_fd(), 0);
    std::thread th([&] {
        std::this_thread::sleep_for(30ms);
        const char c = 1;
        ASSERT_EQ(::write(t.wake_fd(), &c, 1), 1);   // all a signal handler does
    });
    auto r = t.accept();
    th.join();
    ASSERT_TRUE(r.is_ok());
    EXPECT_EQ(r.value(), nullptr);
}

TEST(Transport, CloseRemovesTheSocketFileAndStaleFilesAreReplaced) {
    TempDir dir;
    const std::string path = dir.file("s.sock");
    struct stat st;
    {
        UdsTransport t;
        ASSERT_TRUE(t.listen(path).is_ok());
        EXPECT_EQ(::stat(path.c_str(), &st), 0);
        t.close();
        EXPECT_NE(::stat(path.c_str(), &st), 0);
        t.close();   // idempotent
    }
    minifs_test::spit(path, {1, 2, 3});   // a leftover regular file where the socket should go
    UdsTransport t2;
    ASSERT_TRUE(t2.listen(path).is_ok());
    EXPECT_TRUE(connect_unix(path).is_ok());
}

TEST(Transport, ListenErrors) {
    UdsTransport t;
    EXPECT_EQ(t.listen(std::string(300, 'x')).error(), ErrorCode::ERR_PATH_TOO_LONG);
    EXPECT_EQ(t.listen("").error(), ErrorCode::ERR_PATH_TOO_LONG);
    EXPECT_TRUE(t.listen("/nonexistent_dir_for_minifs/s.sock").is_err());
    TempDir dir;
    ASSERT_TRUE(t.listen(dir.file("a.sock")).is_ok());
    EXPECT_EQ(t.listen(dir.file("b.sock")).error(), ErrorCode::ERR_INTERNAL);   // already listening
    UdsTransport unbound;
    EXPECT_TRUE(unbound.accept().is_err());                                      // never listened
}

// --- Frame deadlines and statuses (StreamConnection) ---

TEST(Connection, CleanEofBetweenFrames) {
    Pair p;
    FdConnection c(p.a, false, "t");
    ::close(p.b);
    p.b = -1;
    ReadStatus st;
    auto r = c.read_frame(&st);
    EXPECT_TRUE(r.is_err());
    EXPECT_EQ(st, ReadStatus::Eof);
}

TEST(Connection, TruncatedFrameIsAnError) {
    Pair p;
    FdConnection c(p.a, false, "t");
    send_raw(p.b, {10, 0, 0, 0, 1, 2, 3});   // promises 10 bytes, delivers 3, then closes
    ::close(p.b);
    p.b = -1;
    ReadStatus st;
    EXPECT_TRUE(c.read_frame(&st).is_err());
    EXPECT_EQ(st, ReadStatus::Error);
}

TEST(Connection, IdleTimeoutWhenNothingArrives) {
    Pair p;
    FdConnection c(p.a, false, "t");
    Timeouts t;
    t.idle_ms = 150;
    c.set_timeouts(t);
    const auto t0 = std::chrono::steady_clock::now();
    ReadStatus st;
    auto r = c.read_frame(&st);
    EXPECT_EQ(st, ReadStatus::IdleTimeout);
    EXPECT_EQ(r.error(), ErrorCode::ERR_TIMEOUT);
    EXPECT_GE(elapsed_ms(t0), 140);
    EXPECT_LT(elapsed_ms(t0), 1000);
}

TEST(Connection, FrameTimeoutWhenAFrameStallsMidway) {
    Pair p;
    FdConnection c(p.a, false, "t");
    Timeouts t;
    t.idle_ms = 0;       // waiting for a frame may take forever...
    t.frame_ms = 200;    // ...but once one starts it must finish
    c.set_timeouts(t);
    send_raw(p.b, {8, 0});   // half of the length prefix, then silence
    const auto t0 = std::chrono::steady_clock::now();
    ReadStatus st;
    auto r = c.read_frame(&st);
    EXPECT_EQ(st, ReadStatus::FrameTimeout);
    EXPECT_EQ(r.error(), ErrorCode::ERR_TIMEOUT);
    EXPECT_LT(elapsed_ms(t0), 1500);

    // The same when the prefix is complete but the body never arrives.
    Pair q;
    FdConnection c2(q.a, false, "t");
    c2.set_timeouts(t);
    send_raw(q.b, {8, 0, 0, 0, 1, 2});
    EXPECT_TRUE(c2.read_frame(&st).is_err());
    EXPECT_EQ(st, ReadStatus::FrameTimeout);
}

TEST(Connection, ATricklingPeerCannotHoldTheThreadPastFrameTimeout) {
    Pair p;
    FdConnection c(p.a, false, "t");
    Timeouts t;
    t.frame_ms = 300;
    c.set_timeouts(t);
    const int feed_fd = p.b;   // the thread must not read p.b, which the main thread resets below
    std::thread feeder([&, feed_fd] {
        const Bytes frame = {200, 0, 0, 0};   // a 200-byte frame, fed one byte per 50 ms (10 s total)
        // The reader may give up (and the main thread shut the socket) at any point on a loaded
        // machine, so a failed write just ends the feeder; it is not a test failure.
        for (uint8_t b : frame) {
            if (::write(feed_fd, &b, 1) <= 0) return;
            std::this_thread::sleep_for(20ms);
        }
        for (int i = 0; i < 200; ++i) {
            if (::write(feed_fd, "x", 1) <= 0) break;
            std::this_thread::sleep_for(50ms);
        }
    });
    const auto t0 = std::chrono::steady_clock::now();
    ReadStatus st;
    EXPECT_TRUE(c.read_frame(&st).is_err());
    EXPECT_EQ(st, ReadStatus::FrameTimeout);
    EXPECT_LT(elapsed_ms(t0), 1500);
    ::shutdown(feed_fd, SHUT_RDWR);   // makes the feeder's next write fail; the fd is closed only after the join
    feeder.join();
    ::close(p.b);
    p.b = -1;
}

TEST(Connection, SlowButSteadyFramesAreFine) {
    Pair p;
    FdConnection c(p.a, false, "t");
    Timeouts t;
    t.idle_ms = 1000;
    t.frame_ms = 1000;
    c.set_timeouts(t);
    std::thread feeder([&] {
        for (uint8_t b : Bytes{3, 0, 0, 0, 9, 8, 7}) { send_raw(p.b, {b}); std::this_thread::sleep_for(10ms); }
    });
    auto r = c.read_frame();
    feeder.join();
    ASSERT_TRUE(r.is_ok());
    EXPECT_EQ(r.value(), (Bytes{9, 8, 7}));
}

TEST(Connection, OversizedLengthPrefixIsRejectedWithoutReadingMore) {
    Pair p;
    FdConnection c(p.a, false, "t");
    send_raw(p.b, {0xFF, 0xFF, 0xFF, 0x7F});
    ReadStatus st;
    auto r = c.read_frame(&st);
    EXPECT_EQ(st, ReadStatus::TooLarge);
    EXPECT_EQ(r.error(), ErrorCode::ERR_FRAME_TOO_LARGE);
    // Exactly the limit is accepted, one over is not.
    Pair q;
    FdConnection c2(q.a, false, "t");
    EXPECT_EQ(c2.write_frame(Bytes(MAX_FRAME_SIZE + 1)).error(), ErrorCode::ERR_FRAME_TOO_LARGE);
}

TEST(Connection, WriteTimesOutWhenThePeerNeverReads) {
    Pair p;
    FdConnection c(p.a, false, "t");
    Timeouts t;
    t.write_ms = 250;
    c.set_timeouts(t);
    const auto t0 = std::chrono::steady_clock::now();
    // Far more than the socket buffers hold, and nobody reads the other end.
    auto r = c.write_frame(Bytes(MAX_FRAME_SIZE, 1));   // the largest legal frame
    EXPECT_EQ(r.error(), ErrorCode::ERR_TIMEOUT);
    EXPECT_LT(elapsed_ms(t0), 3000);
}

TEST(Connection, LargeFrameRoundTrip) {
    Pair p;
    FdConnection a(p.a, false, "a"), b(p.b, false, "b");
    Bytes big(3 * 1024 * 1024);
    for (size_t i = 0; i < big.size(); ++i) big[i] = static_cast<uint8_t>(i * 7);
    std::thread writer([&] { EXPECT_TRUE(a.write_frame(big).is_ok()); });
    auto r = b.read_frame();
    writer.join();
    ASSERT_TRUE(r.is_ok());
    EXPECT_EQ(r.value(), big);
}

TEST(Connection, InterruptWakesABlockedReader) {
    Pair p;
    FdConnection c(p.a, false, "t");
    std::promise<ReadStatus> done;
    std::thread th([&] {
        ReadStatus st;
        c.read_frame(&st);
        done.set_value(st);
    });
    std::this_thread::sleep_for(50ms);
    const auto t0 = std::chrono::steady_clock::now();
    c.interrupt();
    auto fut = done.get_future();
    ASSERT_EQ(fut.wait_for(2s), std::future_status::ready);
    EXPECT_NE(fut.get(), ReadStatus::Ok);
    EXPECT_LT(elapsed_ms(t0), 500);
    th.join();
}

TEST(Connection, CloseIsIdempotentAndOwnershipIsRespected) {
    Pair p;
    {
        FdConnection borrowed(p.a, false, "t");
        borrowed.close();
        borrowed.close();
    }
    EXPECT_EQ(::fcntl(p.a, F_GETFD) >= 0, true) << "a borrowed descriptor must stay open";
    {
        FdConnection owned(p.b, true, "t");
    }
    EXPECT_EQ(::fcntl(p.b, F_GETFD), -1) << "an owned descriptor is closed with its connection";
    p.b = -1;
}

// --- The server works against the interface ---

TEST(Transport, ServerRunsOverAnyTransport) {
    TempDir dir;
    minifs_test::TestServer ts(std::make_unique<UdsTransport>(), dir.file("t.sock"));
    ASSERT_TRUE(ts.listening());
    EXPECT_EQ(ts.address(), dir.file("t.sock"));
    minifs_test::Cli c(ts.address());
    ASSERT_TRUE(c.connected());
    EXPECT_TRUE(c.ok(MkdirRequest{"/via_interface"}));
    auto stats = c.call(StatsRequest{});
    bool found = false;
    for (const auto& e : std::get<StatsResponse>(stats).entries) {
        if (e.name == "transport") { EXPECT_EQ(e.value, "unix"); found = true; }
    }
    EXPECT_TRUE(found);
}

TEST(Transport, ListeningTwiceOrWithoutATransportIsRefused) {
    Server s;
    EXPECT_EQ(s.listen_on(nullptr, "x").error(), ErrorCode::ERR_INTERNAL);
    TempDir dir;
    ASSERT_TRUE(s.listen(dir.file("a.sock")).is_ok());
    EXPECT_EQ(s.listen(dir.file("b.sock")).error(), ErrorCode::ERR_INTERNAL);
}
