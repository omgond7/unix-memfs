#pragma once
// Startup recovery: newest valid snapshot + replay of the WAL after it.
// Recovery only reads; repairing the log tail is done by StorageEngine::open().
#include <cstdint>
#include <string>
#include <vector>

#include "minifs/filesystem.h"
#include "minifs/io_env.h"
#include "minifs/snapshot.h"
#include "minifs/wal.h"

namespace minifs {

struct WalSegmentInfo {
    std::string path;
    uint64_t start_seq = 0;      // from the file name
    uint64_t first_seq = 0;      // of the first record (0 if none)
    uint64_t last_seq = 0;
    uint64_t records = 0;
    uint64_t valid_length = 0;
    uint64_t file_size = 0;
    bool torn_tail = false;
};

struct RecoveryReport {
    bool fresh_start = true;           // nothing at all on disk
    bool snapshot_loaded = false;
    uint64_t snapshot_seq = 0;
    uint64_t records_replayed = 0;
    uint64_t records_skipped = 0;      // already covered by the snapshot
    uint64_t last_seq = 0;             // highest committed sequence number found
    bool torn_tail_discarded = false;
    uint64_t discarded_bytes = 0;
    std::vector<WalSegmentInfo> segments;   // ascending
    std::vector<std::string> warnings;      // e.g. unusable snapshots that were skipped
};

struct RecoveredState {
    Filesystem fs;
    RecoveryReport report;
};

struct LoadedSnapshot {
    uint64_t seq = 0;
    Filesystem fs;
};

class RecoveryEngine {
public:
    RecoveryEngine(IoEnv& io, std::string dir, ResourceLimits limits = ResourceLimits())
        : io_(io), dir_(std::move(dir)), limits_(limits) {}

    // Loads and validates one snapshot file (magic, checksum, structure). The
    // sequence number in the file must match its name.
    Result<LoadedSnapshot> load_snapshot(const std::string& path);

    // Replays every WAL segment in `dir` onto `fs`, which must hold the state as
    // of `snapshot_seq`. Records at or below it are skipped; the rest must
    // continue it without gaps. A torn tail on the last segment is tolerated;
    // any other damage returns ERR_DATA_CORRUPT. `detail` explains failures.
    Result<void> replay_wal(Filesystem& fs, uint64_t snapshot_seq, RecoveryReport& report);

    // The whole procedure. Fails safely (an error, never a guess) when no
    // consistent state can be established.
    Result<RecoveredState> recover();

    const std::string& detail() const { return detail_; }

private:
    IoEnv& io_;
    std::string dir_;
    ResourceLimits limits_;
    std::string detail_;
};

}  // namespace minifs
