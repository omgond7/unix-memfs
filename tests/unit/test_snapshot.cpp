#include <gtest/gtest.h>

#include <fcntl.h>

#include "minifs/crc32c.h"
#include "minifs/fault_io_env.h"
#include "minifs/mutation.h"
#include "minifs/snapshot.h"
#include "storage_harness.h"

using namespace minifs;
using namespace minifs_test;
using E = ErrorCode;
using Bytes = std::vector<uint8_t>;

namespace {
Filesystem sample_fs() {
    Filesystem fs;
    fs.mkdir("/docs");
    fs.mkdir("/docs/sub");
    fs.touch("/docs/a.txt");
    fs.write_file("/docs/a.txt", bytes_of("hello"));
    fs.touch("/docs/sub/bin");
    fs.write_file("/docs/sub/bin", Bytes{0, 1, 0, 255, 0, 0, 128});
    fs.touch("/empty");
    return fs;
}
}  // namespace

// --- Serialisation (MFS-055) ---

TEST(Snapshot, SerialiseEmptyFS) {
    Filesystem fs;
    auto bytes = serialise_filesystem(fs, 0);
    ASSERT_TRUE(bytes.is_ok());
    auto back = deserialise_filesystem(bytes.value());
    ASSERT_TRUE(back.is_ok());
    EXPECT_EQ(back.value().seq, 0u);
    EXPECT_EQ(back.value().fs.inode_table().count(), 1u);
    EXPECT_EQ(shape(back.value().fs), shape(fs));
}

TEST(Snapshot, SerialiseWithDirsAndFiles) {
    Filesystem fs = sample_fs();
    auto back = deserialise_filesystem(serialise_filesystem(fs, 7).value());
    ASSERT_TRUE(back.is_ok());
    EXPECT_EQ(shape(back.value().fs), shape(fs));
    EXPECT_EQ(exact_state(back.value().fs), exact_state(fs));   // timestamps too
    EXPECT_EQ(back.value().fs.read_file("/docs/a.txt").value(), bytes_of("hello"));
    EXPECT_EQ(back.value().fs.ls("/docs").value().size(), 2u);
    EXPECT_EQ(back.value().fs.total_size(), fs.total_size());
}

TEST(Snapshot, SerialiseWithBinaryContent) {
    Filesystem fs;
    fs.touch("/b");
    Bytes data(100000);
    for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint8_t>(i % 3 == 0 ? 0 : i);
    fs.write_file("/b", data);    // spans two 64 KiB chunks, full of NULs
    auto back = deserialise_filesystem(serialise_filesystem(fs, 1).value());
    ASSERT_TRUE(back.is_ok());
    EXPECT_EQ(back.value().fs.read_file("/b").value(), data);
}

TEST(Snapshot, InvalidMagic) {
    Bytes bytes = serialise_filesystem(sample_fs(), 1).value();
    bytes[0] = 'X';
    EXPECT_EQ(deserialise_filesystem(bytes).error(), E::ERR_DATA_CORRUPT);
    EXPECT_EQ(verify_snapshot(bytes.data(), bytes.size()).error(), E::ERR_DATA_CORRUPT);
}

TEST(Snapshot, CorruptedChecksum) {
    Bytes bytes = serialise_filesystem(sample_fs(), 1).value();
    bytes.back() ^= 0xFF;
    EXPECT_EQ(deserialise_filesystem(bytes).error(), E::ERR_DATA_CORRUPT);
}

TEST(Snapshot, AnyBitFlipIsDetected) {
    Bytes good = serialise_filesystem(sample_fs(), 5).value();
    for (size_t i = 0; i < good.size(); i += 3) {     // every 3rd byte, one bit each
        Bytes bad = good;
        bad[i] ^= 0x10;
        EXPECT_TRUE(deserialise_filesystem(bad).is_err()) << "byte " << i;
    }
}

TEST(Snapshot, TruncationIsDetected) {
    Bytes good = serialise_filesystem(sample_fs(), 5).value();
    for (size_t n : {size_t{0}, size_t{3}, size_t{31}, good.size() / 2, good.size() - 1}) {
        Bytes cut(good.begin(), good.begin() + n);
        EXPECT_TRUE(deserialise_filesystem(cut).is_err()) << n;
    }
    Bytes extra = good;
    extra.push_back(0);
    EXPECT_TRUE(deserialise_filesystem(extra).is_err());
}

TEST(Snapshot, SequenceNumberPreserved) {
    Filesystem fs = sample_fs();
    for (uint64_t seq : {uint64_t{0}, uint64_t{1}, uint64_t{123456789012345}}) {
        auto bytes = serialise_filesystem(fs, seq).value();
        EXPECT_EQ(deserialise_filesystem(bytes).value().seq, seq);
        EXPECT_EQ(verify_snapshot(bytes.data(), bytes.size()).value(), seq);
    }
}

TEST(Snapshot, ExtremeTimestampsRejected) {
    // A (checksummed) snapshot whose times cannot be represented is corrupt, not UB.
    Filesystem fs;
    Bytes bytes = serialise_filesystem(fs, 0).value();
    // Root entry layout after the 32-byte header: ino(8) type(1) name(2+1) parent(8) size(8) created(8) modified(8)
    const size_t created_at = 32 + 8 + 1 + 3 + 8 + 8;
    for (int i = 0; i < 8; ++i) bytes[created_at + i] = (i == 7) ? 0x7F : 0xFF;   // INT64_MAX microseconds
    uint32_t crc = crc32c(bytes.data(), bytes.size() - 4);
    for (int i = 0; i < 4; ++i) bytes[bytes.size() - 4 + i] = static_cast<uint8_t>(crc >> (8 * i));
    EXPECT_EQ(deserialise_filesystem(bytes).error(), E::ERR_DATA_CORRUPT);
}

TEST(Snapshot, UnsupportedVersionRejected) {
    Bytes bytes = serialise_filesystem(Filesystem(), 0).value();
    bytes[4] = 99;   // version field
    // Re-seal the checksum so only the version is wrong.
    uint32_t crc = crc32c(bytes.data(), bytes.size() - 4);
    for (int i = 0; i < 4; ++i) bytes[bytes.size() - 4 + i] = static_cast<uint8_t>(crc >> (8 * i));
    EXPECT_EQ(deserialise_filesystem(bytes).error(), E::ERR_VERSION_MISMATCH);
}

TEST(Snapshot, InodeNumbersAreNeverReusedAfterRestore) {
    Filesystem fs;
    fs.mkdir("/a");                    // inode 2
    fs.mkdir("/b");                    // inode 3
    fs.rm("/b");                       // 3 is gone, but must not be handed out again
    auto back = deserialise_filesystem(serialise_filesystem(fs, 3).value());
    ASSERT_TRUE(back.is_ok());
    back.value().fs.mkdir("/c");
    EXPECT_EQ(back.value().fs.resolve_path("/c").value(), 4u);
}

TEST(Snapshot, RestoredFilesystemKeepsWorking) {
    Filesystem fs = sample_fs();
    auto back = deserialise_filesystem(serialise_filesystem(fs, 1).value());
    Filesystem& r = back.value().fs;
    EXPECT_TRUE(r.mkdir("/new").is_ok());
    EXPECT_TRUE(r.append_file("/docs/a.txt", bytes_of(" world")).is_ok());
    EXPECT_EQ(r.read_file("/docs/a.txt").value(), bytes_of("hello world"));
    EXPECT_TRUE(r.rm_rf("/docs").is_ok());
    EXPECT_EQ(r.total_size(), 0u);   // byte accounting was restored correctly
}

TEST(Snapshot, StructurallyInconsistentContentRejected) {
    // Craft states that pass the checksum but break filesystem invariants.
    auto seal = [](InodeTable t) {
        Filesystem tmp;
        return tmp.restore(std::move(t));
    };
    auto make_root = [] {
        InodeTable t;
        t.create_root();
        t.set_next_ino(10);
        return t;
    };
    {   // child points at a missing inode
        InodeTable t = make_root();
        t.get(INODE_ROOT)->children["ghost"] = 5;
        t.get(INODE_ROOT)->metadata.size = 1;
        EXPECT_EQ(seal(std::move(t)).error(), E::ERR_DATA_CORRUPT);
    }
    {   // orphan inode (exists but nobody links to it)
        InodeTable t = make_root();
        Inode orphan;
        orphan.metadata.ino = 5;
        orphan.metadata.type = InodeType::File;
        orphan.metadata.name = "lost";
        orphan.metadata.parent_ino = INODE_ROOT;
        t.insert(std::move(orphan));
        EXPECT_EQ(seal(std::move(t)).error(), E::ERR_DATA_CORRUPT);
    }
    {   // file whose size disagrees with its content
        InodeTable t = make_root();
        Inode f;
        f.metadata.ino = 5;
        f.metadata.type = InodeType::File;
        f.metadata.name = "f";
        f.metadata.parent_ino = INODE_ROOT;
        f.metadata.size = 9;
        t.insert(std::move(f));
        t.get(INODE_ROOT)->children["f"] = 5;
        t.get(INODE_ROOT)->metadata.size = 1;
        EXPECT_EQ(seal(std::move(t)).error(), E::ERR_DATA_CORRUPT);
    }
    {   // inode number at or above next_ino
        InodeTable t = make_root();
        t.set_next_ino(2);
        Inode d;
        d.metadata.ino = 7;
        d.metadata.type = InodeType::Directory;
        d.metadata.name = "d";
        d.metadata.parent_ino = INODE_ROOT;
        t.insert(std::move(d));
        t.get(INODE_ROOT)->children["d"] = 7;
        t.get(INODE_ROOT)->metadata.size = 1;
        EXPECT_EQ(seal(std::move(t)).error(), E::ERR_DATA_CORRUPT);
    }
    {   // a directory cycle detached from the root
        InodeTable t = make_root();
        Inode a, b;
        a.metadata.ino = 5; a.metadata.type = InodeType::Directory; a.metadata.name = "a";
        a.metadata.parent_ino = 6; a.metadata.size = 1;
        b.metadata.ino = 6; b.metadata.type = InodeType::Directory; b.metadata.name = "b";
        b.metadata.parent_ino = 5; b.metadata.size = 1;
        a.children["b"] = 6;
        b.children["a"] = 5;
        t.insert(std::move(a));
        t.insert(std::move(b));
        EXPECT_EQ(seal(std::move(t)).error(), E::ERR_DATA_CORRUPT);
    }
    {   // a failed restore leaves the target filesystem untouched
        Filesystem target = sample_fs();
        const auto before = exact_state(target);
        InodeTable bad;   // no root at all
        EXPECT_EQ(target.restore(std::move(bad)).error(), E::ERR_DATA_CORRUPT);
        EXPECT_EQ(exact_state(target), before);
    }
}

// --- Atomic write (MFS-056) ---

TEST(SnapshotFile, AtomicWriteSucceeds) {
    TempDir dir;
    PosixIoEnv io(SyncMode::None);
    Bytes bytes = serialise_filesystem(sample_fs(), 12).value();
    ASSERT_TRUE(write_snapshot_atomic(io, dir.path(), 12, bytes).is_ok());
    EXPECT_EQ(list_names(io, dir.path()), std::vector<std::string>{snapshot_file_name(12)});   // no temp left behind
    EXPECT_EQ(slurp(dir.file(snapshot_file_name(12))), bytes);
    auto read = io.read_whole_file(dir.file(snapshot_file_name(12))).value();
    EXPECT_EQ(deserialise_filesystem(read).value().seq, 12u);
}

TEST(SnapshotFile, AtomicWriteSurvivesCrash) {
    // Crash at every possible point of the write sequence: the old snapshot must
    // always remain intact and valid, and no half-written snapshot may ever appear
    // under a real snapshot name.
    Bytes old_bytes = serialise_filesystem(sample_fs(), 5).value();
    Filesystem bigger = sample_fs();
    bigger.mkdir("/more");
    Bytes new_bytes = serialise_filesystem(bigger, 6).value();

    int total_ops = 0;
    for (int crash_at = 1; crash_at < 20; ++crash_at) {
        TempDir dir;
        PosixIoEnv posix(SyncMode::None);
        ASSERT_TRUE(write_snapshot_atomic(posix, dir.path(), 5, old_bytes).is_ok());

        FaultIoEnv io(posix);
        io.crash_at_operation(crash_at);
        auto r = write_snapshot_atomic(io, dir.path(), 6, new_bytes);
        if (!io.crashed()) { total_ops = crash_at - 1; EXPECT_TRUE(r.is_ok()); break; }
        EXPECT_TRUE(r.is_err());

        // The previous snapshot is untouched.
        EXPECT_EQ(slurp(dir.file(snapshot_file_name(5))), old_bytes) << "crash_at=" << crash_at;
        // The new name exists only if it is complete.
        Bytes new_file = slurp(dir.file(snapshot_file_name(6)));
        if (!new_file.empty()) {
            EXPECT_EQ(new_file, new_bytes) << "crash_at=" << crash_at;
        }
    }
    EXPECT_GE(total_ops, 5);   // open, write, sync, rename, sync_dir
}

TEST(SnapshotFile, TornSnapshotWriteLeavesOldValid) {
    Bytes old_bytes = serialise_filesystem(sample_fs(), 5).value();
    Bytes new_bytes = serialise_filesystem(Filesystem(), 6).value();
    TempDir dir;
    PosixIoEnv posix(SyncMode::None);
    write_snapshot_atomic(posix, dir.path(), 5, old_bytes);
    FaultIoEnv io(posix);
    io.tear_write_number(1, new_bytes.size() / 2);
    EXPECT_TRUE(write_snapshot_atomic(io, dir.path(), 6, new_bytes).is_err());
    EXPECT_EQ(slurp(dir.file(snapshot_file_name(5))), old_bytes);
    EXPECT_FALSE(posix.file_size(dir.file(snapshot_file_name(6))).is_ok());
}

TEST(SnapshotFile, SnapshotReplacement) {
    TempDir dir;
    PosixIoEnv io(SyncMode::None);
    Bytes a = serialise_filesystem(sample_fs(), 5).value();
    Filesystem fs2 = sample_fs();
    fs2.mkdir("/second");
    Bytes b = serialise_filesystem(fs2, 5).value();   // same sequence number: replaces the file
    ASSERT_TRUE(write_snapshot_atomic(io, dir.path(), 5, a).is_ok());
    ASSERT_TRUE(write_snapshot_atomic(io, dir.path(), 5, b).is_ok());
    EXPECT_EQ(slurp(dir.file(snapshot_file_name(5))), b);
    EXPECT_EQ(list_names(io, dir.path()).size(), 1u);
}

TEST(SnapshotFile, FailedWriteCleansTempFile) {
    TempDir dir;
    PosixIoEnv posix(SyncMode::None);
    FaultIoEnv io(posix);
    io.fail_rename_number(1);
    EXPECT_TRUE(write_snapshot_atomic(io, dir.path(), 1, serialise_filesystem(Filesystem(), 1).value()).is_err());
    EXPECT_TRUE(list_names(posix, dir.path()).empty());
}

TEST(SnapshotFile, FileNames) {
    EXPECT_EQ(snapshot_file_name(7), "snapshot_00000000000000000007.dat");
    uint64_t v;
    EXPECT_TRUE(parse_snapshot_file_name("snapshot_00000000000000000007.dat", &v));
    EXPECT_EQ(v, 7u);
    EXPECT_FALSE(parse_snapshot_file_name("snapshot.tmp", &v));
    EXPECT_FALSE(parse_snapshot_file_name("snapshot_7.dat", &v));
    EXPECT_FALSE(parse_snapshot_file_name("wal_00000000000000000007.log", &v));
}
