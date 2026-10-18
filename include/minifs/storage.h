#pragma once
// Durable storage engine: WAL + snapshots + recovery for one data directory.
//
// Directory layout:
//   wal_<first seq>.log      log segments (ascending, contiguous sequence numbers)
//   snapshot_<seq>.dat       checkpoints (the newest `keep_snapshots` are kept)
//   snapshot.tmp             in-flight snapshot (ignored/removed by recovery)
//
// Not thread-safe: the caller (the server) holds its exclusive filesystem lock
// around every call, which is also what orders log records.
#include <chrono>
#include <memory>
#include <string>

#include "minifs/filesystem.h"
#include "minifs/io_env.h"
#include "minifs/protocol.h"
#include "minifs/recovery.h"
#include "minifs/wal.h"

namespace minifs {

struct StorageConfig {
    std::string dir = "minifs_data";
    uint64_t checkpoint_every_mutations = 1000;   // 0 disables the count trigger
    double checkpoint_every_seconds = 60.0;       // 0 disables the time trigger
    size_t keep_snapshots = 2;
};

class StorageEngine {
public:
    StorageEngine(IoEnv& io, StorageConfig config) : io_(io), config_(std::move(config)) {}
    ~StorageEngine();
    StorageEngine(const StorageEngine&) = delete;
    StorageEngine& operator=(const StorageEngine&) = delete;

    // Creates the directory if needed, recovers the last committed state, repairs
    // a torn log tail and opens the log for appending. On any error the engine is
    // unusable and the caller must not serve requests (fail safely); detail()
    // explains why.
    Result<RecoveredState> open(const ResourceLimits& limits = ResourceLimits());

    // Appends a mutation (already made absolute) to the WAL and syncs it. Returns
    // the sequence number it was committed under.
    Result<uint64_t> log_mutation(const Request& absolute_mutation, Timestamp ts);

    bool checkpoint_due() const;
    // Writes and verifies a snapshot of `fs` (which must reflect every logged
    // mutation), starts a new WAL segment, then removes snapshots and log
    // segments that are no longer needed. If it fails the WAL keeps growing and
    // nothing already durable is touched.
    Result<void> checkpoint(const Filesystem& fs);

    Result<void> close();

    uint64_t last_seq() const { return last_seq_; }
    // Bytes in the active log segment.
    uint64_t wal_size() const { return writer_ ? writer_->size() : 0; }
    uint64_t checkpoints_completed() const { return checkpoints_completed_; }
    // Wall-clock time of the last successful checkpoint, ms since the epoch (0 if none).
    int64_t last_checkpoint_unix_ms() const { return last_checkpoint_unix_ms_; }
    uint64_t last_snapshot_seq() const { return last_snapshot_seq_; }
    uint64_t mutations_since_checkpoint() const { return mutations_since_checkpoint_; }
    const std::string& dir() const { return config_.dir; }
    std::string wal_path() const { return writer_ ? writer_->path() : std::string(); }
    bool wal_broken() const { return writer_ && writer_->broken(); }
    ErrorCode last_checkpoint_error() const { return last_checkpoint_error_; }
    const std::string& detail() const { return detail_; }
    const RecoveryReport& recovery_report() const { return report_; }

private:
    void cleanup_old_files();

    IoEnv& io_;
    StorageConfig config_;
    std::unique_ptr<WalWriter> writer_;
    RecoveryReport report_;
    std::string detail_;
    uint64_t last_seq_ = 0;
    uint64_t last_snapshot_seq_ = 0;
    bool have_snapshot_ = false;
    uint64_t mutations_since_checkpoint_ = 0;
    std::chrono::steady_clock::time_point last_checkpoint_time_ = std::chrono::steady_clock::now();
    ErrorCode last_checkpoint_error_ = ErrorCode::OK;
    uint64_t checkpoints_completed_ = 0;
    int64_t last_checkpoint_unix_ms_ = 0;
    bool reported_broken_ = false;
};

}  // namespace minifs
