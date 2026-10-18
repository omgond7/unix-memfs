#include <gtest/gtest.h>

#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <thread>

#include "minifs/io_helpers.h"
#include "minifs/protocol.h"

using namespace minifs;
using E = ErrorCode;
using Bytes = std::vector<uint8_t>;

namespace {
struct Pair {
    int a = -1, b = -1;
    Pair() {
        int fds[2];
        EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
        a = fds[0];
        b = fds[1];
        ignore_sigpipe();
    }
    ~Pair() {
        if (a >= 0) ::close(a);
        if (b >= 0) ::close(b);
    }
    void close_a() { ::close(a); a = -1; }
};

std::atomic<int> g_signals{0};
void on_usr1(int) { g_signals++; }
}  // namespace

TEST(IoHelpers, ReadExactFullData) {
    Pair p;
    Bytes in{1, 2, 3, 4, 5};
    ASSERT_TRUE(write_all(p.a, in.data(), in.size()).is_ok());
    Bytes out(5);
    ASSERT_TRUE(read_exact(p.b, out.data(), out.size()).is_ok());
    EXPECT_EQ(out, in);
}

TEST(IoHelpers, WriteAllFullData) {
    Pair p;
    // Bigger than the socket buffer: the writer must loop over short writes
    // while a reader drains concurrently.
    Bytes in(1 << 20);
    for (size_t i = 0; i < in.size(); ++i) in[i] = static_cast<uint8_t>(i * 13);
    Bytes out(in.size());
    std::thread reader([&] { EXPECT_TRUE(read_exact(p.b, out.data(), out.size()).is_ok()); });
    EXPECT_TRUE(write_all(p.a, in.data(), in.size()).is_ok());
    reader.join();
    EXPECT_EQ(out, in);
}

TEST(IoHelpers, ReadExactShortReads) {
    Pair p;
    std::thread writer([&] {
        for (uint8_t i = 0; i < 6; ++i) {
            ASSERT_TRUE(write_all(p.a, &i, 1).is_ok());
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });
    Bytes out(6);
    ASSERT_TRUE(read_exact(p.b, out.data(), out.size()).is_ok());
    writer.join();
    EXPECT_EQ(out, (Bytes{0, 1, 2, 3, 4, 5}));
}

TEST(IoHelpers, ReadExactEOF) {
    Pair p;
    p.close_a();
    uint8_t buf[4];
    bool eof = false;
    EXPECT_EQ(read_exact(p.b, buf, 4, &eof).error(), E::ERR_IO_ERROR);
    EXPECT_TRUE(eof);
}

TEST(IoHelpers, ReadExactEOFMidwayIsNotCleanEof) {
    Pair p;
    uint8_t two[2] = {1, 2};
    write_all(p.a, two, 2);
    p.close_a();
    uint8_t buf[4];
    bool eof = true;
    EXPECT_EQ(read_exact(p.b, buf, 4, &eof).error(), E::ERR_IO_ERROR);
    EXPECT_FALSE(eof);
}

TEST(IoHelpers, ReadExactRetriesOnEintr) {
    // A signal delivered while read() blocks interrupts it (no SA_RESTART);
    // read_exact must carry on and still get the data.
    struct sigaction sa {};
    sa.sa_handler = on_usr1;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    struct sigaction old {};
    ASSERT_EQ(sigaction(SIGUSR1, &sa, &old), 0);

    Pair p;
    g_signals = 0;
    pthread_t self = pthread_self();
    std::thread helper([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        pthread_kill(self, SIGUSR1);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        uint8_t v[3] = {7, 8, 9};
        write_all(p.a, v, 3);
    });
    Bytes out(3);
    EXPECT_TRUE(read_exact(p.b, out.data(), 3).is_ok());
    helper.join();
    sigaction(SIGUSR1, &old, nullptr);
    EXPECT_EQ(out, (Bytes{7, 8, 9}));
    EXPECT_GE(g_signals.load(), 1);
}

TEST(IoHelpers, WriteToClosedPeerFailsWithoutSigpipe) {
    Pair p;
    p.close_a();
    Bytes data(1000, 1);
    EXPECT_EQ(write_all(p.b, data.data(), data.size()).error(), E::ERR_IO_ERROR);
}

TEST(IoHelpers, ReadWriteFrame) {
    Pair p;
    Bytes body{9, 8, 7, 6, 5, 4, 3, 2, 1};
    ASSERT_TRUE(write_frame(p.a, body).is_ok());
    auto got = read_frame(p.b);
    ASSERT_TRUE(got.is_ok());
    EXPECT_EQ(got.value(), body);
}

TEST(IoHelpers, FrameOnTheWireIsLengthPrefixedLittleEndian) {
    Pair p;
    ASSERT_TRUE(write_frame(p.a, Bytes{0xAA, 0xBB}).is_ok());
    uint8_t raw[6];
    ASSERT_TRUE(read_exact(p.b, raw, 6).is_ok());
    EXPECT_EQ((Bytes(raw, raw + 6)), (Bytes{2, 0, 0, 0, 0xAA, 0xBB}));
}

TEST(IoHelpers, EmptyFrame) {
    Pair p;
    ASSERT_TRUE(write_frame(p.a, Bytes{}).is_ok());
    auto got = read_frame(p.b);
    ASSERT_TRUE(got.is_ok());
    EXPECT_TRUE(got.value().empty());
}

TEST(IoHelpers, FrameTooLarge) {
    Pair p;
    // Reader rejects an oversized length prefix without reading further.
    uint8_t forged[4] = {0xFF, 0xFF, 0xFF, 0x7F};
    write_all(p.a, forged, 4);
    EXPECT_EQ(read_frame(p.b).error(), E::ERR_FRAME_TOO_LARGE);
    // Writer refuses to send one.
    Bytes huge(MAX_FRAME_SIZE + 1);
    EXPECT_EQ(write_frame(p.a, huge).error(), E::ERR_FRAME_TOO_LARGE);
}

TEST(IoHelpers, LargeFrame) {
    Pair p;
    Bytes body(MAX_FRAME_SIZE);  // exactly the limit
    for (size_t i = 0; i < body.size(); i += 4093) body[i] = static_cast<uint8_t>(i);
    Result<std::vector<uint8_t>> got = Result<std::vector<uint8_t>>::err(E::ERR_INTERNAL);
    std::thread reader([&] { got = read_frame(p.b); });
    ASSERT_TRUE(write_frame(p.a, body).is_ok());
    reader.join();
    ASSERT_TRUE(got.is_ok());
    EXPECT_EQ(got.value(), body);
}

TEST(IoHelpers, FrameEofCleanVersusTruncated) {
    {
        Pair p;
        p.close_a();
        bool eof = false;
        EXPECT_TRUE(read_frame(p.b, &eof).is_err());
        EXPECT_TRUE(eof);  // peer closed between frames
    }
    {
        Pair p;
        uint8_t partial[6] = {10, 0, 0, 0, 1, 2};  // promises 10 bytes, sends 2
        write_all(p.a, partial, 6);
        p.close_a();
        bool eof = true;
        EXPECT_EQ(read_frame(p.b, &eof).error(), E::ERR_IO_ERROR);
        EXPECT_FALSE(eof);
    }
}
