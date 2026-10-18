#pragma once
// Snapshot format (DR-008), little-endian:
//   "MFS\x01"            4  magic
//   u32 format version   (currently 1)
//   u64 sequence number  last WAL record included
//   u64 inode count
//   u64 next inode number  (so inode numbers are never reused after a restart;
//                           an addition to the layout in the task description)
//   inode entries, ascending inode number:
//     u64 ino | u8 type | string name | u64 parent | u64 size |
//     i64 created_us | i64 modified_us |
//     directory: u32 child count, then (string name, u64 ino) pairs sorted by name
//     file:      u32 length, content bytes
//   u32 CRC32C of everything above
#include <cstdint>
#include <string>
#include <vector>

#include "minifs/filesystem.h"
#include "minifs/io_env.h"

namespace minifs {

constexpr uint32_t SNAPSHOT_FORMAT_VERSION = 1;

struct SnapshotContents {
    uint64_t seq = 0;
    Filesystem fs;
};

Result<std::vector<uint8_t>> serialise_filesystem(const Filesystem& fs, uint64_t seq);

// ERR_DATA_CORRUPT for a bad magic, checksum, truncation or an inconsistent
// filesystem; ERR_VERSION_MISMATCH for an unsupported format version.
Result<SnapshotContents> deserialise_filesystem(const uint8_t* data, size_t len,
                                                const ResourceLimits& limits = ResourceLimits());
inline Result<SnapshotContents> deserialise_filesystem(const std::vector<uint8_t>& v,
                                                       const ResourceLimits& limits = ResourceLimits()) {
    return deserialise_filesystem(v.data(), v.size(), limits);
}

// Checks magic, version and checksum only; returns the sequence number.
Result<uint64_t> verify_snapshot(const uint8_t* data, size_t len);

// snapshot_<seq, 20 digits>.dat
std::string snapshot_file_name(uint64_t seq);
bool parse_snapshot_file_name(const std::string& name, uint64_t* seq);
constexpr const char* SNAPSHOT_TMP_NAME = "snapshot.tmp";

// Writes `bytes` as dir/snapshot_<seq>.dat atomically: temp file, fsync, rename,
// fsync of the directory. On any failure the temp file is removed and existing
// snapshots are untouched.
Result<void> write_snapshot_atomic(IoEnv& io, const std::string& dir, uint64_t seq,
                                   const std::vector<uint8_t>& bytes);

}  // namespace minifs
