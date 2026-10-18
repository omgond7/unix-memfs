#pragma once
// The mutation pipeline shared by the live server and WAL replay, so a replayed
// log reproduces exactly what the server did.
#include <chrono>
#include <string>

#include "minifs/filesystem.h"
#include "minifs/protocol.h"
#include "minifs/wal.h"

namespace minifs {

class StorageEngine;

// True for requests that change filesystem state (and therefore get logged).
bool is_mutation(const Request& req);

// Copy of `req` with every path made absolute against `cwd`. The log must not
// depend on a session's working directory. ERR_CWD_DELETED if a relative path is
// used from a directory that no longer exists; ERR_PATH_TOO_LONG if the result
// cannot be encoded. Paths that are already absolute (or empty) are unchanged.
Result<Request> absolutize(const Filesystem& fs, const Request& req, InodeNumber cwd);

// Executes a mutation (paths resolved from the root).
Result<void> apply_mutation(Filesystem& fs, const Request& req);

WalRecordType wal_type_for(const Request& mutation);

// WAL payload = [i64 timestamp (microseconds since epoch)] [request payload].
// The timestamp is re-applied on replay so recovered times equal the original.
Result<std::vector<uint8_t>> encode_wal_payload(Timestamp ts, const Request& absolute_mutation);
struct DecodedMutation {
    Timestamp ts;
    Request request;
};
Result<DecodedMutation> decode_wal_payload(WalRecordType type, const std::vector<uint8_t>& payload);

// The full write path: absolutize -> log to the WAL and fsync (if `storage` is
// set) -> apply to memory -> maybe checkpoint. Nothing is applied unless the log
// write succeeded, so a failed mutation leaves no trace. Returns the mutation's
// own result (e.g. ERR_ALREADY_EXISTS); mutations that fail validation are still
// logged and fail identically on replay. Callers must hold the exclusive lock.
Result<void> execute_mutation(Filesystem& fs, StorageEngine* storage, const Request& req,
                              InodeNumber cwd);

}  // namespace minifs
