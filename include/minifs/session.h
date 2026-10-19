#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include "minifs/inode.h"

namespace minifs {

// Server-side state of one connected client (DR-005). The working directory is
// an inode number, so it survives renames of the directory and deletion is
// detectable. A Session is only touched by its connection's handler thread.
class Session {
public:
    explicit Session(uint64_t id)
        : id_(id), cwd_(INODE_ROOT), connected_at_(std::chrono::system_clock::now()) {}

    uint64_t id() const { return id_; }
    InodeNumber cwd() const { return cwd_; }
    void set_cwd(InodeNumber ino) { cwd_ = ino; }
    Timestamp connected_at() const { return connected_at_; }
    // Authenticated identity (client certificate name); empty for unauthenticated transports.
    const std::string& identity() const { return identity_; }
    void set_identity(std::string identity) { identity_ = std::move(identity); }

private:
    uint64_t id_;
    InodeNumber cwd_;
    Timestamp connected_at_;
    std::string identity_;
};

// Creates, finds and destroys sessions. Thread-safe (its own mutex, separate
// from the filesystem lock). Ids start at 1 and are never reused.
class SessionManager {
public:
    // The returned reference stays valid until destroy_session(id).
    Session& create_session();
    void destroy_session(uint64_t session_id);
    // nullptr if unknown. The pointer is only valid while the session exists.
    Session* get_session(uint64_t session_id);
    size_t active_count() const;

private:
    mutable std::mutex mutex_;
    std::unordered_map<uint64_t, std::unique_ptr<Session>> sessions_;
    uint64_t next_id_ = 1;
};

}  // namespace minifs
