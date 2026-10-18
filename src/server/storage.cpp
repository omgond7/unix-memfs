#include "minifs/storage.h"

#include <algorithm>

#include "minifs/log.h"
#include "minifs/mutation.h"
#include "minifs/snapshot.h"

namespace minifs {

namespace {
using Err = ErrorCode;
}

StorageEngine::~StorageEngine() {
    if (writer_) writer_->close();
}

Result<RecoveredState> StorageEngine::open(const ResourceLimits& limits) {
    using R = Result<RecoveredState>;
    detail_.clear();

    auto mk = io_.make_dir(config_.dir);
    if (mk.is_ok()) {
        // Make the new directory entry durable in its parent.
        const size_t slash = config_.dir.find_last_of('/');
        const std::string parent = slash == std::string::npos ? "." : (slash == 0 ? "/" : config_.dir.substr(0, slash));
        io_.sync_dir(parent);
    } else if (mk.error() != Err::ERR_ALREADY_EXISTS) {
        detail_ = "cannot create data directory " + config_.dir;
        return R::err(mk.error());
    }

    // A leftover temp file is an interrupted snapshot; the real ones are intact.
    io_.unlink_file(config_.dir + "/" + SNAPSHOT_TMP_NAME);

    RecoveryEngine recovery(io_, config_.dir, limits);
    auto recovered = recovery.recover();
    if (recovered.is_err()) {
        detail_ = recovery.detail();
        return R::err(recovered.error());
    }
    report_ = recovered.value().report;

    last_seq_ = report_.last_seq;
    have_snapshot_ = report_.snapshot_loaded;
    last_snapshot_seq_ = report_.snapshot_seq;
    mutations_since_checkpoint_ = report_.records_replayed;
    last_checkpoint_time_ = std::chrono::steady_clock::now();

    // A brand-new store gets a snapshot at sequence 0. The root directory's
    // creation time is not part of any logged mutation, so without this a store
    // rebuilt purely from its log would invent a new one on every restart.
    if (!report_.snapshot_loaded && report_.last_seq == 0) {
        auto bytes = serialise_filesystem(recovered.value().fs, 0);
        if (bytes.is_err()) { detail_ = "cannot serialise the new filesystem"; return R::err(bytes.error()); }
        auto wrote = write_snapshot_atomic(io_, config_.dir, 0, bytes.value());
        if (wrote.is_err()) { detail_ = "cannot write the initial snapshot"; return R::err(wrote.error()); }
        have_snapshot_ = true;
        last_snapshot_seq_ = 0;
    }

    // Continue in the last log segment when it ends exactly where the sequence
    // does (dropping any torn tail); otherwise start a fresh segment.
    const uint64_t next_seq = last_seq_ + 1;
    std::string path;
    uint64_t resume = 0;
    if (!report_.segments.empty()) {
        const WalSegmentInfo& last = report_.segments.back();
        if (last.start_seq + last.records == next_seq) {
            path = last.path;
            resume = last.valid_length;
        }
    }
    if (path.empty()) path = config_.dir + "/" + wal_segment_name(next_seq);

    writer_ = std::make_unique<WalWriter>(io_, path);
    auto opened = writer_->open(next_seq, resume);
    if (opened.is_err()) {
        detail_ = "cannot open log " + path;
        writer_.reset();
        return R::err(opened.error());
    }
    return R::ok(std::move(recovered.value()));
}

Result<uint64_t> StorageEngine::log_mutation(const Request& absolute_mutation, Timestamp ts) {
    using R = Result<uint64_t>;
    if (!writer_) return R::err(Err::ERR_INTERNAL);
    auto payload = encode_wal_payload(ts, absolute_mutation);
    if (payload.is_err()) return R::err(payload.error());
    auto seq = writer_->append(wal_type_for(absolute_mutation), payload.value());
    if (seq.is_err()) {
        log_error("wal append failed", {{"code", error_to_string(seq.error())},
                                        {"next_seq", std::to_string(writer_->next_seq())}});
        if (writer_->broken() && !reported_broken_) {
            reported_broken_ = true;   // once: the log now refuses writes until restart
            log_error("wal is broken; refusing further mutations until the server restarts",
                      {{"path", writer_->path()}});
        }
        return R::err(seq.error());
    }
    last_seq_ = seq.value();
    ++mutations_since_checkpoint_;
    return seq;
}

bool StorageEngine::checkpoint_due() const {
    if (!writer_ || mutations_since_checkpoint_ == 0) return false;
    if (config_.checkpoint_every_mutations != 0 &&
        mutations_since_checkpoint_ >= config_.checkpoint_every_mutations) {
        return true;
    }
    if (config_.checkpoint_every_seconds > 0) {
        const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - last_checkpoint_time_;
        if (elapsed.count() >= config_.checkpoint_every_seconds) return true;
    }
    return false;
}

Result<void> StorageEngine::checkpoint(const Filesystem& fs) {
    using R = Result<void>;
    last_checkpoint_error_ = Err::OK;
    const auto started = std::chrono::steady_clock::now();
    auto fail = [&](ErrorCode code) {
        last_checkpoint_error_ = code;
        log_warn("checkpoint failed", {{"code", error_to_string(code)},
                                       {"seq", std::to_string(last_seq_)},
                                       {"note", "the WAL still holds every mutation; will retry"}});
        return R::err(code);
    };
    if (!writer_) return fail(Err::ERR_INTERNAL);

    const uint64_t seq = last_seq_;
    if ((have_snapshot_ && seq == last_snapshot_seq_) || (!have_snapshot_ && seq == 0)) {
        // Nothing new since the last snapshot.
        mutations_since_checkpoint_ = 0;
        last_checkpoint_time_ = std::chrono::steady_clock::now();
        return R::ok();
    }

    // 1. Snapshot, written atomically and then read back to prove it is good.
    auto bytes = serialise_filesystem(fs, seq);
    if (bytes.is_err()) return fail(bytes.error());
    auto written = write_snapshot_atomic(io_, config_.dir, seq, bytes.value());
    if (written.is_err()) return fail(written.error());
    auto back = io_.read_whole_file(config_.dir + "/" + snapshot_file_name(seq));
    if (back.is_err()) return fail(back.error());
    auto verified = verify_snapshot(back.value().data(), back.value().size());
    if (verified.is_err() || verified.value() != seq) {
        io_.unlink_file(config_.dir + "/" + snapshot_file_name(seq));
        return fail(Err::ERR_DATA_CORRUPT);
    }
    have_snapshot_ = true;
    last_snapshot_seq_ = seq;
    mutations_since_checkpoint_ = 0;
    last_checkpoint_time_ = std::chrono::steady_clock::now();
    ++checkpoints_completed_;
    last_checkpoint_unix_ms_ = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::system_clock::now().time_since_epoch()).count();

    // 2. Start a new log segment after the snapshot (unless the current one is
    // already empty and starts there).
    const std::string new_path = config_.dir + "/" + wal_segment_name(seq + 1);
    if (writer_->path() != new_path) {
        auto next = std::make_unique<WalWriter>(io_, new_path);
        auto opened = next->open(seq + 1, 0);
        if (opened.is_err()) return fail(opened.error());   // snapshot is durable; keep using the old segment
        writer_->close();
        writer_ = std::move(next);
    }

    // 3. Drop what the snapshots made obsolete. Failures here only waste space.
    cleanup_old_files();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - started).count();
    log_info("checkpoint complete", {{"seq", std::to_string(seq)},
                                     {"snapshot_bytes", std::to_string(bytes.value().size())},
                                     {"ms", std::to_string(ms)}});
    return R::ok();
}

void StorageEngine::cleanup_old_files() {
    auto names = io_.list_dir(config_.dir);
    if (names.is_err()) return;

    std::vector<uint64_t> snaps;
    std::vector<uint64_t> segs;
    for (const std::string& n : names.value()) {
        uint64_t v;
        if (parse_snapshot_file_name(n, &v)) snaps.push_back(v);
        else if (parse_wal_segment_name(n, &v)) segs.push_back(v);
    }
    std::sort(snaps.rbegin(), snaps.rend());   // newest first
    std::sort(segs.begin(), segs.end());

    const size_t keep = std::max<size_t>(1, config_.keep_snapshots);
    for (size_t i = keep; i < snaps.size(); ++i) io_.unlink_file(config_.dir + "/" + snapshot_file_name(snaps[i]));

    // A log segment is needed until every retained snapshot is newer than it. Only
    // once the full complement of snapshots exists is the oldest of them a safe
    // cutoff; before that the whole log is kept as the fallback for a bad snapshot.
    if (snaps.size() < keep) return;
    const uint64_t cutoff = snaps[keep - 1];   // oldest retained snapshot
    for (size_t i = 0; i + 1 < segs.size(); ++i) {   // never the newest (active) segment
        const uint64_t last_seq_in_segment = segs[i + 1] - 1;
        if (last_seq_in_segment <= cutoff) io_.unlink_file(config_.dir + "/" + wal_segment_name(segs[i]));
    }
}

Result<void> StorageEngine::close() {
    if (!writer_) return Result<void>::ok();
    auto r = writer_->close();
    writer_.reset();
    return r;
}

}  // namespace minifs
