#include "minifs/mutation.h"

#include <type_traits>

#include "minifs/storage.h"

namespace minifs {

namespace {
using Err = ErrorCode;
constexpr size_t kMaxEncodablePath = 65535;
}  // namespace

bool is_mutation(const Request& req) {
    return std::visit(
        [](const auto& r) {
            using T = std::decay_t<decltype(r)>;
            return std::is_same_v<T, MkdirRequest> || std::is_same_v<T, TouchRequest> ||
                   std::is_same_v<T, RmRequest> || std::is_same_v<T, RmRfRequest> ||
                   std::is_same_v<T, WriteRequest> || std::is_same_v<T, AppendRequest> ||
                   std::is_same_v<T, TruncateRequest> || std::is_same_v<T, MvRequest>;
        },
        req);
}

Result<Request> absolutize(const Filesystem& fs, const Request& req, InodeNumber cwd) {
    // Lazily computed path of the working directory.
    std::string base;
    bool have_base = false;
    ErrorCode base_error = Err::OK;
    auto make_abs = [&](const std::string& p, std::string* out) -> ErrorCode {
        if (p.empty() || p[0] == '/') { *out = p; return Err::OK; }
        if (!have_base) {
            auto cwd_path = fs.path_of(cwd);
            if (cwd_path.is_err()) base_error = Err::ERR_CWD_DELETED; else base = cwd_path.take_value();
            have_base = true;
        }
        if (base_error != Err::OK) return base_error;
        *out = (base == "/" ? "" : base) + "/" + p;
        return out->size() > kMaxEncodablePath ? Err::ERR_PATH_TOO_LONG : Err::OK;
    };

    Request copy = req;
    ErrorCode e = Err::OK;
    std::visit(
        [&](auto& r) {
            using T = std::decay_t<decltype(r)>;
            if constexpr (std::is_same_v<T, MvRequest>) {
                std::string s, d;
                e = make_abs(r.src, &s);
                if (e == Err::OK) e = make_abs(r.dst, &d);
                if (e == Err::OK) { r.src = std::move(s); r.dst = std::move(d); }
            } else if constexpr (std::is_same_v<T, MkdirRequest> || std::is_same_v<T, TouchRequest> ||
                                 std::is_same_v<T, RmRequest> || std::is_same_v<T, RmRfRequest> ||
                                 std::is_same_v<T, WriteRequest> || std::is_same_v<T, AppendRequest> ||
                                 std::is_same_v<T, TruncateRequest>) {
                std::string p;
                e = make_abs(r.path, &p);
                if (e == Err::OK) r.path = std::move(p);
            }
        },
        copy);
    if (e != Err::OK) return Result<Request>::err(e);
    return Result<Request>::ok(std::move(copy));
}

Result<void> apply_mutation(Filesystem& fs, const Request& req) {
    return std::visit(
        [&](const auto& r) -> Result<void> {
            using T = std::decay_t<decltype(r)>;
            if constexpr (std::is_same_v<T, MkdirRequest>) return fs.mkdir(r.path);
            else if constexpr (std::is_same_v<T, TouchRequest>) return fs.touch(r.path);
            else if constexpr (std::is_same_v<T, RmRequest>) return fs.rm(r.path);
            else if constexpr (std::is_same_v<T, RmRfRequest>) return fs.rm_rf(r.path);
            else if constexpr (std::is_same_v<T, WriteRequest>) return fs.write_file(r.path, r.data);
            else if constexpr (std::is_same_v<T, AppendRequest>) return fs.append_file(r.path, r.data);
            else if constexpr (std::is_same_v<T, TruncateRequest>) return fs.truncate_file(r.path);
            else if constexpr (std::is_same_v<T, MvRequest>) return fs.mv(r.src, r.dst);
            else return Result<void>::err(Err::ERR_INTERNAL);  // not a mutation
        },
        req);
}

WalRecordType wal_type_for(const Request& mutation) {
    return static_cast<WalRecordType>(request_opcode(mutation));
}

Result<std::vector<uint8_t>> encode_wal_payload(Timestamp ts, const Request& m) {
    using R = Result<std::vector<uint8_t>>;
    if (!is_mutation(m)) return R::err(Err::ERR_INTERNAL);
    auto body = encode_request(m);
    if (body.is_err()) return R::err(body.error());
    ByteWriter w;
    w.put_i64(std::chrono::duration_cast<std::chrono::microseconds>(ts.time_since_epoch()).count());
    std::vector<uint8_t> out = w.finish();
    out.insert(out.end(), body.value().begin(), body.value().end());
    return R::ok(std::move(out));
}

Result<DecodedMutation> decode_wal_payload(WalRecordType type, const std::vector<uint8_t>& payload) {
    using R = Result<DecodedMutation>;
    ByteReader r(payload);
    auto us = r.read_i64();
    if (us.is_err()) return R::err(Err::ERR_DATA_CORRUPT);
    const size_t head = payload.size() - r.remaining();
    auto req = decode_request(static_cast<uint16_t>(type), payload.data() + head, payload.size() - head);
    if (req.is_err() || !is_mutation(req.value())) return R::err(Err::ERR_DATA_CORRUPT);
    DecodedMutation d;
    d.ts = Timestamp(std::chrono::duration_cast<Timestamp::duration>(std::chrono::microseconds(us.value())));
    d.request = req.take_value();
    return R::ok(std::move(d));
}

Result<void> execute_mutation(Filesystem& fs, StorageEngine* storage, const Request& req,
                              InodeNumber cwd) {
    auto abs = absolutize(fs, req, cwd);
    if (abs.is_err()) return Result<void>::err(abs.error());

    const Timestamp ts =
        std::chrono::time_point_cast<std::chrono::microseconds>(std::chrono::system_clock::now());

    // 1. Durably log. If this fails nothing has changed in memory.
    if (storage) {
        auto logged = storage->log_mutation(abs.value(), ts);
        if (logged.is_err()) return Result<void>::err(logged.error());
    }
    // 2. Apply, stamping exactly the time that was logged.
    fs.set_fixed_time(ts);
    Result<void> result = apply_mutation(fs, abs.value());
    fs.set_fixed_time(std::nullopt);

    // 3. Occasionally fold the log into a snapshot. A failed checkpoint is not the
    // caller's failure (the mutation is already durable in the WAL).
    if (storage && storage->checkpoint_due()) storage->checkpoint(fs);
    return result;
}

}  // namespace minifs
