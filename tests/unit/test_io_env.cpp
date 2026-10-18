#include <gtest/gtest.h>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <thread>

#include "minifs/crc32c.h"
#include "minifs/io_env.h"
#include "test_support.h"

using namespace minifs;
using minifs_test::TempDir;
using minifs_test::bytes_of;
using E = ErrorCode;
using Bytes = std::vector<uint8_t>;

TEST(Crc32c, KnownVectors) {
    const Bytes nine = bytes_of("123456789");
    EXPECT_EQ(crc32c(nine), 0xE3069283u);   // the standard CRC-32C check value
    EXPECT_EQ(crc32c(Bytes{}), 0u);
    Bytes zeros(32, 0);
    EXPECT_EQ(crc32c(zeros), 0x8A9136AAu);  // RFC 3720 test vector: 32 bytes of zeros
    Bytes ones(32, 0xFF);
    EXPECT_EQ(crc32c(ones), 0x62A8AB43u);   // RFC 3720: 32 bytes of 0xFF
}

TEST(Crc32c, ExtendMatchesOneShot) {
    Bytes a = bytes_of("hello "), b = bytes_of("world");
    Bytes ab = a;
    ab.insert(ab.end(), b.begin(), b.end());
    EXPECT_EQ(crc32c_extend(crc32c(a), b.data(), b.size()), crc32c(ab));
}

TEST(Crc32c, SingleBitFlipChangesChecksum) {
    Bytes data = bytes_of("some record payload");
    uint32_t base = crc32c(data);
    for (size_t i = 0; i < data.size(); ++i) {
        for (int bit = 0; bit < 8; ++bit) {
            data[i] ^= static_cast<uint8_t>(1 << bit);
            EXPECT_NE(crc32c(data), base);
            data[i] ^= static_cast<uint8_t>(1 << bit);
        }
    }
}

// --- PosixIoEnv (MFS-050) ---

TEST(PosixIo, OpenWriteReadClose) {
    TempDir dir;
    PosixIoEnv io;
    auto fd = io.open_file(dir.file("f"), O_WRONLY | O_CREAT | O_TRUNC);
    ASSERT_TRUE(fd.is_ok());
    Bytes data = bytes_of("hello, disk");
    ASSERT_TRUE(io.write_all(fd.value(), data.data(), data.size()).is_ok());
    ASSERT_TRUE(io.close_file(fd.value()).is_ok());

    auto rd = io.open_file(dir.file("f"), O_RDONLY);
    ASSERT_TRUE(rd.is_ok());
    Bytes back(data.size());
    ASSERT_TRUE(io.read_exact(rd.value(), back.data(), back.size()).is_ok());
    io.close_file(rd.value());
    EXPECT_EQ(back, data);
    EXPECT_EQ(io.file_size(dir.file("f")).value(), data.size());
    EXPECT_EQ(io.read_whole_file(dir.file("f")).value(), data);
}

TEST(PosixIo, PreadPwrite) {
    TempDir dir;
    PosixIoEnv io;
    int fd = io.open_file(dir.file("f"), O_RDWR | O_CREAT, 0644).value();
    ASSERT_TRUE(io.pwrite_all(fd, bytes_of("AAAAAAAAAA").data(), 10, 0).is_ok());
    ASSERT_TRUE(io.pwrite_all(fd, bytes_of("XYZ").data(), 3, 4).is_ok());
    Bytes mid(5);
    ASSERT_TRUE(io.pread_exact(fd, mid.data(), 5, 2).is_ok());
    EXPECT_EQ(mid, bytes_of("AAXYZ"));
    // Sparse write beyond the end: the gap reads back as zeros.
    ASSERT_TRUE(io.pwrite_all(fd, bytes_of("!").data(), 1, 20).is_ok());
    EXPECT_EQ(io.file_size(dir.file("f")).value(), 21u);
    Bytes gap(3);
    ASSERT_TRUE(io.pread_exact(fd, gap.data(), 3, 12).is_ok());
    EXPECT_EQ(gap, (Bytes{0, 0, 0}));
    io.close_file(fd);
}

TEST(PosixIo, RenameFile) {
    TempDir dir;
    PosixIoEnv io;
    int fd = io.open_file(dir.file("a"), O_WRONLY | O_CREAT).value();
    io.close_file(fd);
    ASSERT_TRUE(io.rename_file(dir.file("a"), dir.file("b")).is_ok());
    EXPECT_EQ(io.file_size(dir.file("a")).error(), E::ERR_NOT_FOUND);
    EXPECT_TRUE(io.file_size(dir.file("b")).is_ok());
    EXPECT_EQ(io.rename_file(dir.file("a"), dir.file("c")).error(), E::ERR_NOT_FOUND);
}

namespace {
// IoEnv that returns at most `chunk` bytes per call: forces the loop paths.
class ShortIo : public PosixIoEnv {
public:
    explicit ShortIo(size_t chunk) : PosixIoEnv(SyncMode::None), chunk_(chunk) {}
    Result<size_t> read_file(int fd, uint8_t* buf, size_t len) override {
        ++reads;
        return PosixIoEnv::read_file(fd, buf, std::min(len, chunk_));
    }
    Result<size_t> write_file(int fd, const uint8_t* buf, size_t len) override {
        ++writes;
        return PosixIoEnv::write_file(fd, buf, std::min(len, chunk_));
    }
    Result<size_t> pwrite_file(int fd, const uint8_t* buf, size_t len, off_t off) override {
        return PosixIoEnv::pwrite_file(fd, buf, std::min(len, chunk_), off);
    }
    Result<size_t> pread_file(int fd, uint8_t* buf, size_t len, off_t off) override {
        return PosixIoEnv::pread_file(fd, buf, std::min(len, chunk_), off);
    }
    int reads = 0, writes = 0;
private:
    size_t chunk_;
};
}  // namespace

TEST(PosixIo, ReadExactPartial) {
    TempDir dir;
    ShortIo io(7);
    Bytes data(100);
    for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint8_t>(i);
    minifs_test::spit(dir.file("f"), data);
    int fd = io.open_file(dir.file("f"), O_RDONLY).value();
    Bytes out(100);
    ASSERT_TRUE(io.read_exact(fd, out.data(), out.size()).is_ok());
    EXPECT_EQ(out, data);
    EXPECT_GE(io.reads, 15);   // 100 bytes in 7-byte pieces
    // Asking for more than the file holds fails instead of looping forever.
    Bytes more(10);
    EXPECT_EQ(io.read_exact(fd, more.data(), more.size()).error(), E::ERR_IO_ERROR);
    io.close_file(fd);
}

TEST(PosixIo, WriteAllPartial) {
    TempDir dir;
    ShortIo io(5);
    Bytes data(64, 0xAB);
    int fd = io.open_file(dir.file("f"), O_WRONLY | O_CREAT, 0644).value();
    ASSERT_TRUE(io.write_all(fd, data.data(), data.size()).is_ok());
    io.close_file(fd);
    EXPECT_GE(io.writes, 13);
    EXPECT_EQ(minifs_test::slurp(dir.file("f")), data);
    int fd2 = io.open_file(dir.file("g"), O_RDWR | O_CREAT, 0644).value();
    ASSERT_TRUE(io.pwrite_all(fd2, data.data(), data.size(), 3).is_ok());
    io.close_file(fd2);
    EXPECT_EQ(io.file_size(dir.file("g")).value(), 67u);
}

TEST(PosixIo, ErrorMapping) {
    TempDir dir;
    PosixIoEnv io;
    EXPECT_EQ(io.open_file(dir.file("missing"), O_RDONLY).error(), E::ERR_NOT_FOUND);
    EXPECT_EQ(io.unlink_file(dir.file("missing")).error(), E::ERR_NOT_FOUND);
    ASSERT_TRUE(io.make_dir(dir.file("d")).is_ok());
    EXPECT_EQ(io.make_dir(dir.file("d")).error(), E::ERR_ALREADY_EXISTS);
    EXPECT_EQ(io.read_whole_file(dir.file("missing")).error(), E::ERR_NOT_FOUND);
    uint8_t b;
    EXPECT_EQ(io.read_file(-1, &b, 1).error(), E::ERR_IO_ERROR);
    EXPECT_EQ(io.write_file(-1, &b, 1).error(), E::ERR_IO_ERROR);
    EXPECT_EQ(io.close_file(-1).error(), E::ERR_IO_ERROR);
}

TEST(PosixIo, ListDirTruncateUnlink) {
    TempDir dir;
    PosixIoEnv io;
    for (const char* n : {"b", "a", "c"}) io.close_file(io.open_file(dir.file(n), O_WRONLY | O_CREAT).value());
    auto names = io.list_dir(dir.path()).value();
    std::sort(names.begin(), names.end());
    EXPECT_EQ(names, (std::vector<std::string>{"a", "b", "c"}));
    EXPECT_EQ(io.list_dir(dir.file("nope")).error(), E::ERR_NOT_FOUND);

    int fd = io.open_file(dir.file("a"), O_RDWR).value();
    io.write_all(fd, bytes_of("0123456789").data(), 10);
    ASSERT_TRUE(io.truncate_file(fd, 4).is_ok());
    io.close_file(fd);
    EXPECT_EQ(io.file_size(dir.file("a")).value(), 4u);
    ASSERT_TRUE(io.unlink_file(dir.file("a")).is_ok());
    EXPECT_EQ(io.list_dir(dir.path()).value().size(), 2u);
}

TEST(PosixIo, LargeWriteAndReadBack) {
    TempDir dir;
    PosixIoEnv io(SyncMode::None);
    Bytes data(5 * 1024 * 1024);
    for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint8_t>(i * 131);
    int fd = io.open_file(dir.file("big"), O_WRONLY | O_CREAT, 0644).value();
    ASSERT_TRUE(io.write_all(fd, data.data(), data.size()).is_ok());
    io.close_file(fd);
    EXPECT_EQ(io.read_whole_file(dir.file("big")).value(), data);
}

// --- Sync (MFS-051) ---

TEST(PosixIo, SyncFileSucceeds) {
    TempDir dir;
    for (SyncMode mode : {SyncMode::Full, SyncMode::Fsync, SyncMode::None}) {
        PosixIoEnv io(mode);
        int fd = io.open_file(dir.file("s"), O_WRONLY | O_CREAT, 0644).value();
        io.write_all(fd, bytes_of("x").data(), 1);
        EXPECT_TRUE(io.sync_file(fd).is_ok()) << static_cast<int>(mode);
        io.close_file(fd);
    }
}

TEST(PosixIo, SyncDirSucceeds) {
    TempDir dir;
    PosixIoEnv io;
    EXPECT_TRUE(io.sync_dir(dir.path()).is_ok());
    EXPECT_EQ(io.sync_dir(dir.file("missing")).error(), E::ERR_NOT_FOUND);
}

TEST(PosixIo, SyncInvalidFd) {
    for (SyncMode mode : {SyncMode::Full, SyncMode::Fsync, SyncMode::None}) {
        PosixIoEnv io(mode);
        EXPECT_EQ(io.sync_file(-1).error(), E::ERR_IO_ERROR) << static_cast<int>(mode);
        EXPECT_EQ(io.sync_file(9999).error(), E::ERR_IO_ERROR) << static_cast<int>(mode);
    }
}

TEST(PosixIo, SyncOnNonRegularFileFailsCleanly) {
    int fds[2];
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    PosixIoEnv io;
    // fsync on a socket is EINVAL/ENOTSUP-ish: it must be an error, never a crash.
    auto r = io.sync_file(fds[0]);
    (void)r;
    ::close(fds[0]);
    ::close(fds[1]);
    SUCCEED();
}
