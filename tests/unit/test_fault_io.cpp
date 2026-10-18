#include <gtest/gtest.h>

#include <fcntl.h>

#include <algorithm>
#include "minifs/fault_io_env.h"
#include "test_support.h"

using namespace minifs;
using minifs_test::TempDir;
using minifs_test::bytes_of;
using minifs_test::slurp;
using E = ErrorCode;
using Bytes = std::vector<uint8_t>;

namespace {
struct Fx {
    TempDir dir;
    PosixIoEnv posix{SyncMode::None};
    FaultIoEnv io{posix};
    int fd = -1;
    Fx() {
        auto r = io.open_file(dir.file("f"), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        fd = r.is_ok() ? r.value() : -1;
    }
    ~Fx() { if (fd >= 0) io.close_file(fd); }
};
}  // namespace

TEST(FaultIo, NormalOpNoFault) {
    Fx x;
    ASSERT_GE(x.fd, 0);
    Bytes data = bytes_of("hello");
    EXPECT_TRUE(x.io.write_all(x.fd, data.data(), data.size()).is_ok());
    EXPECT_TRUE(x.io.sync_file(x.fd).is_ok());
    EXPECT_TRUE(x.io.rename_file(x.dir.file("f"), x.dir.file("g")).is_ok());
    EXPECT_EQ(slurp(x.dir.file("g")), data);
    EXPECT_FALSE(x.io.crashed());
    EXPECT_EQ(x.io.write_calls(), 1u);
    EXPECT_EQ(x.io.sync_calls(), 1u);
    EXPECT_EQ(x.io.rename_calls(), 1u);
    EXPECT_EQ(x.io.bytes_written(), 5u);
}

TEST(FaultIo, InjectWriteFailure) {
    Fx x;
    x.io.fail_write_number(2);
    Bytes a = bytes_of("one"), b = bytes_of("two"), c = bytes_of("three");
    EXPECT_TRUE(x.io.write_all(x.fd, a.data(), a.size()).is_ok());
    EXPECT_EQ(x.io.write_all(x.fd, b.data(), b.size()).error(), E::ERR_IO_ERROR);
    EXPECT_FALSE(x.io.crashed());   // a plain failure, the env keeps working
    EXPECT_TRUE(x.io.write_all(x.fd, c.data(), c.size()).is_ok());
    EXPECT_EQ(slurp(x.dir.file("f")), bytes_of("onethree"));
}

TEST(FaultIo, InjectTornWrite) {
    Fx x;
    x.io.tear_write_number(1, 4);
    Bytes data = bytes_of("0123456789");
    EXPECT_EQ(x.io.write_all(x.fd, data.data(), data.size()).error(), E::ERR_IO_ERROR);
    EXPECT_TRUE(x.io.crashed());    // the "process died" mid-write
    EXPECT_EQ(slurp(x.dir.file("f")), bytes_of("0123"));   // only the prefix reached the disk
}

TEST(FaultIo, InjectDiskFull) {
    Fx x;
    x.io.set_disk_capacity(10);
    Bytes data = bytes_of("0123456789ABCDEF");
    // The first call is short (what fits), the retry hits ENOSPC.
    auto first = x.io.write_file(x.fd, data.data(), data.size());
    ASSERT_TRUE(first.is_ok());
    EXPECT_EQ(first.value(), 10u);
    EXPECT_EQ(x.io.write_file(x.fd, data.data() + 10, 6).error(), E::ERR_IO_ERROR);
    EXPECT_EQ(slurp(x.dir.file("f")), bytes_of("0123456789"));
    // write_all surfaces the same failure.
    Fx y;
    y.io.set_disk_capacity(3);
    EXPECT_EQ(y.io.write_all(y.fd, data.data(), data.size()).error(), E::ERR_IO_ERROR);
    EXPECT_EQ(slurp(y.dir.file("f")), bytes_of("012"));
}

TEST(FaultIo, InjectCrash) {
    Fx x;
    Bytes a = bytes_of("before");
    ASSERT_TRUE(x.io.write_all(x.fd, a.data(), a.size()).is_ok());
    x.io.crash_now();
    Bytes b = bytes_of("after");
    EXPECT_EQ(x.io.write_all(x.fd, b.data(), b.size()).error(), E::ERR_IO_ERROR);
    EXPECT_EQ(x.io.sync_file(x.fd).error(), E::ERR_IO_ERROR);
    EXPECT_EQ(x.io.rename_file(x.dir.file("f"), x.dir.file("g")).error(), E::ERR_IO_ERROR);
    EXPECT_EQ(x.io.unlink_file(x.dir.file("f")).error(), E::ERR_IO_ERROR);
    EXPECT_EQ(x.io.open_file(x.dir.file("f"), O_RDONLY).error(), E::ERR_IO_ERROR);
    EXPECT_EQ(x.io.list_dir(x.dir.path()).error(), E::ERR_IO_ERROR);
    EXPECT_EQ(slurp(x.dir.file("f")), a);                 // nothing after the crash reached disk
    EXPECT_TRUE(x.io.close_file(x.fd).is_ok());           // close still works: no fd leaks
    x.fd = -1;
}

TEST(FaultIo, CrashAtOperationNumber) {
    Fx x;   // the open in the fixture counted as mutating op #1 before reset
    x.io.reset_counters();
    x.io.crash_at_operation(3);                  // write, sync, then the rename never happens
    Bytes d = bytes_of("data");
    EXPECT_TRUE(x.io.write_all(x.fd, d.data(), d.size()).is_ok());
    EXPECT_TRUE(x.io.sync_file(x.fd).is_ok());
    EXPECT_EQ(x.io.rename_file(x.dir.file("f"), x.dir.file("g")).error(), E::ERR_IO_ERROR);
    EXPECT_TRUE(x.io.crashed());
    EXPECT_EQ(x.posix.file_size(x.dir.file("g")).error(), E::ERR_NOT_FOUND);   // rename did not happen
    EXPECT_TRUE(x.posix.file_size(x.dir.file("f")).is_ok());
}

TEST(FaultIo, CrashAtOperationTorn) {
    Fx x;
    x.io.reset_counters();
    x.io.crash_at_operation_torn(1, 2);
    Bytes d = bytes_of("abcdef");
    EXPECT_EQ(x.io.write_all(x.fd, d.data(), d.size()).error(), E::ERR_IO_ERROR);
    EXPECT_EQ(slurp(x.dir.file("f")), bytes_of("ab"));
}

TEST(FaultIo, InjectSyncAndRenameFailure) {
    Fx x;
    x.io.fail_sync_number(1);
    EXPECT_EQ(x.io.sync_file(x.fd).error(), E::ERR_IO_ERROR);
    EXPECT_TRUE(x.io.sync_file(x.fd).is_ok());
    x.io.fail_rename_number(1);
    EXPECT_EQ(x.io.rename_file(x.dir.file("f"), x.dir.file("g")).error(), E::ERR_IO_ERROR);
    EXPECT_TRUE(x.posix.file_size(x.dir.file("f")).is_ok());   // untouched
    EXPECT_TRUE(x.io.rename_file(x.dir.file("f"), x.dir.file("g")).is_ok());
    x.io.fail_truncate_number(1);
    EXPECT_EQ(x.io.truncate_file(x.fd, 0).error(), E::ERR_IO_ERROR);
}

TEST(FaultIo, TracksWrittenData) {
    Fx x;
    x.io.track_data(true);
    x.io.write_all(x.fd, bytes_of("abc").data(), 3);
    x.io.pwrite_all(x.fd, bytes_of("de").data(), 2, 3);
    EXPECT_EQ(x.io.written_data(), bytes_of("abcde"));
    EXPECT_EQ(x.io.bytes_written(), 5u);
}

TEST(FaultIo, RandomFailuresAreDeterministicForASeed) {
    auto run = [](uint64_t seed) {
        Fx x;
        x.io.set_random_write_failures(seed, 4);
        std::vector<bool> outcome;
        Bytes b = bytes_of("x");
        for (int i = 0; i < 40; ++i) outcome.push_back(x.io.write_all(x.fd, b.data(), 1).is_ok());
        return outcome;
    };
    EXPECT_EQ(run(7), run(7));
    EXPECT_NE(run(7), run(8));
    auto o = run(7);
    EXPECT_TRUE(std::count(o.begin(), o.end(), false) > 0);
    EXPECT_TRUE(std::count(o.begin(), o.end(), true) > 0);
}

TEST(FaultIo, ClearFaultsRestoresNormalOperation) {
    Fx x;
    x.io.crash_now();
    x.io.clear_faults();
    EXPECT_FALSE(x.io.crashed());
    EXPECT_TRUE(x.io.write_all(x.fd, bytes_of("ok").data(), 2).is_ok());
}
