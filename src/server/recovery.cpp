#include "minifs/recovery.h"

#include <algorithm>

#include "minifs/mutation.h"

namespace minifs {

namespace {
using Err = ErrorCode;
}

Result<LoadedSnapshot> RecoveryEngine::load_snapshot(const std::string& path) {
    using R = Result<LoadedSnapshot>;
    auto bytes = io_.read_whole_file(path);
    if (bytes.is_err()) return R::err(bytes.error());
    auto contents = deserialise_filesystem(bytes.value(), limits_);
    if (contents.is_err()) return R::err(contents.error());

    const size_t slash = path.find_last_of('/');
    const std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
    uint64_t named_seq = 0;
    if (parse_snapshot_file_name(name, &named_seq) && named_seq != contents.value().seq) {
        return R::err(Err::ERR_DATA_CORRUPT);   // file name and contents disagree
    }
    LoadedSnapshot out;
    out.seq = contents.value().seq;
    out.fs = std::move(contents.value().fs);
    return R::ok(std::move(out));
}

Result<void> RecoveryEngine::replay_wal(Filesystem& fs, uint64_t snapshot_seq, RecoveryReport& report) {
    using R = Result<void>;
    auto names = io_.list_dir(dir_);
    if (names.is_err()) {
        if (names.error() == Err::ERR_NOT_FOUND) return R::ok();
        detail_ = "cannot list " + dir_;
        return R::err(names.error());
    }

    std::vector<std::pair<uint64_t, std::string>> segments;
    for (const std::string& n : names.value()) {
        uint64_t start;
        if (parse_wal_segment_name(n, &start)) segments.emplace_back(start, n);
    }
    std::sort(segments.begin(), segments.end());

    report.segments.clear();
    bool have_prev = false;
    uint64_t prev_seq = 0;
    uint64_t applied = 0;

    for (size_t i = 0; i < segments.size(); ++i) {
        const bool is_last = (i + 1 == segments.size());
        WalSegmentInfo info;
        info.start_seq = segments[i].first;
        info.path = dir_ + "/" + segments[i].second;

        bool first_in_segment = true;
        std::string replay_detail;

        WalScanResult scan = scan_wal_file(io_, info.path, is_last, [&](const WalRecord& rec) -> ErrorCode {
            if (first_in_segment && rec.seq != info.start_seq) {
                replay_detail = info.path + ": first record is " + std::to_string(rec.seq) +
                                " but the file name says " + std::to_string(info.start_seq);
                return Err::ERR_DATA_CORRUPT;
            }
            first_in_segment = false;
            if (have_prev && rec.seq != prev_seq + 1) {
                replay_detail = info.path + ": sequence jumps from " + std::to_string(prev_seq) + " to " +
                                std::to_string(rec.seq);
                return Err::ERR_DATA_CORRUPT;
            }
            have_prev = true;
            prev_seq = rec.seq;

            if (rec.seq <= snapshot_seq) {
                ++report.records_skipped;
                return Err::OK;
            }
            if (applied == 0 && rec.seq != snapshot_seq + 1) {
                replay_detail = info.path + ": log resumes at " + std::to_string(rec.seq) +
                                " but state is only complete through " + std::to_string(snapshot_seq) +
                                " (missing log records)";
                return Err::ERR_DATA_CORRUPT;
            }
            auto m = decode_wal_payload(rec.type, rec.payload);
            if (m.is_err()) {
                replay_detail = info.path + ": record " + std::to_string(rec.seq) + " has an undecodable payload";
                return Err::ERR_DATA_CORRUPT;
            }
            // Re-execute with the original timestamp. The result is ignored on purpose:
            // an operation that failed when it was first run (e.g. mkdir of an existing
            // directory) fails identically now and changes nothing.
            fs.set_fixed_time(m.value().ts);
            apply_mutation(fs, m.value().request);
            fs.set_fixed_time(std::nullopt);
            ++applied;
            ++report.records_replayed;
            return Err::OK;
        });

        info.first_seq = scan.first_seq;
        info.last_seq = scan.last_seq;
        info.records = scan.records;
        info.valid_length = scan.valid_length;
        info.file_size = scan.file_size;
        info.torn_tail = scan.torn_tail;
        report.segments.push_back(info);

        if (scan.status != Err::OK) {
            detail_ = replay_detail.empty() ? scan.detail : replay_detail;
            return R::err(scan.status);
        }
        if (scan.torn_tail || scan.zero_tail) {
            report.torn_tail_discarded = report.torn_tail_discarded || scan.torn_tail;
            report.discarded_bytes += scan.discarded_bytes();
            if (scan.torn_tail) {
                report.warnings.push_back("discarded " + std::to_string(scan.discarded_bytes()) +
                                          " bytes of incomplete record at the end of " + info.path);
            }
        }
    }
    report.last_seq = std::max(snapshot_seq, have_prev ? prev_seq : uint64_t{0});
    return R::ok();
}

Result<RecoveredState> RecoveryEngine::recover() {
    using R = Result<RecoveredState>;
    detail_.clear();

    RecoveredState state;
    state.fs = Filesystem(limits_);

    auto names = io_.list_dir(dir_);
    if (names.is_err()) {
        if (names.error() == Err::ERR_NOT_FOUND) return R::ok(std::move(state));   // nothing yet
        detail_ = "cannot list " + dir_;
        return R::err(names.error());
    }

    std::vector<uint64_t> snapshot_seqs;
    bool any_wal = false;
    for (const std::string& n : names.value()) {
        uint64_t seq;
        if (parse_snapshot_file_name(n, &seq)) snapshot_seqs.push_back(seq);
        else if (parse_wal_segment_name(n, &seq)) any_wal = true;
    }
    std::sort(snapshot_seqs.rbegin(), snapshot_seqs.rend());   // newest first
    state.report.fresh_start = snapshot_seqs.empty() && !any_wal;

    uint64_t snap_seq = 0;
    for (uint64_t seq : snapshot_seqs) {
        const std::string path = dir_ + "/" + snapshot_file_name(seq);
        auto loaded = load_snapshot(path);
        if (loaded.is_ok()) {
            state.fs = std::move(loaded.value().fs);
            snap_seq = loaded.value().seq;
            state.report.snapshot_loaded = true;
            state.report.snapshot_seq = snap_seq;
            break;
        }
        state.report.warnings.push_back("snapshot " + snapshot_file_name(seq) + " is unusable (" +
                                        error_to_string(loaded.error()) + "); trying an older state");
    }

    auto replayed = replay_wal(state.fs, snap_seq, state.report);
    if (replayed.is_err()) {
        if (!snapshot_seqs.empty() && !state.report.snapshot_loaded) {
            detail_ += " (no usable snapshot was found either)";
        }
        return R::err(replayed.error());
    }
    state.report.last_seq = std::max(state.report.last_seq, snap_seq);
    return R::ok(std::move(state));
}

}  // namespace minifs
