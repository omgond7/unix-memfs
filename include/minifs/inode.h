#pragma once
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "minifs/chunked_buffer.h"
#include "minifs/error_codes.h"

namespace minifs {

using InodeNumber = uint64_t;
constexpr InodeNumber INODE_INVALID = 0;
constexpr InodeNumber INODE_ROOT = 1;

enum class InodeType : uint8_t {
    File = 0,
    Directory = 1,
};

using Timestamp = std::chrono::system_clock::time_point;

struct InodeMetadata {
    InodeNumber ino = INODE_INVALID;
    InodeType type = InodeType::File;
    std::string name;  // Entry name (basename, not full path)
    uint64_t size = 0;  // File: content size; Directory: number of children
    Timestamp created_at;
    Timestamp modified_at;
    InodeNumber parent_ino = INODE_INVALID;  // Root's parent is itself
};

struct Inode {
    InodeMetadata metadata;
    // Directories only: name -> child inode number.
    std::unordered_map<std::string, InodeNumber> children;
    // Files only: binary-safe contents in 64 KiB chunks.
    ChunkedBuffer content;
};

// Owns all inodes. Inode numbers are monotonically increasing and never reused.
// Not thread-safe; locking is handled at a higher level.
class InodeTable {
public:
    InodeTable() = default;

    // Allocates a new inode with the next unused number (first is 2).
    InodeNumber allocate(InodeType type, const std::string& name, InodeNumber parent);

    // Creates the root directory (INODE_ROOT, name "/", parent itself).
    // Returns false if it already exists.
    bool create_root();

    Inode* get(InodeNumber ino);
    const Inode* get(InodeNumber ino) const;
    bool exists(InodeNumber ino) const;

    // Removes the inode from the table. Does not touch children; the caller
    // must unlink/clean up first.
    void deallocate(InodeNumber ino);

    size_t count() const { return inodes_.size(); }
    InodeNumber next_ino() const { return next_ino_; }

    // Current time, truncated to whole microseconds (the persisted resolution,
    // so memory and disk always agree). While a fixed time is set, that value is
    // returned instead; WAL replay uses this to reproduce original timestamps.
    Timestamp now() const;
    void set_fixed_time(std::optional<Timestamp> t) { fixed_time_ = t; }

    // Restoring from a snapshot.
    const std::unordered_map<InodeNumber, Inode>& all() const { return inodes_; }
    Inode& insert(Inode inode);  // stored under inode.metadata.ino
    void set_next_ino(InodeNumber next) { next_ino_ = next; }

private:
    std::unordered_map<InodeNumber, Inode> inodes_;
    InodeNumber next_ino_ = INODE_ROOT + 1;
    std::optional<Timestamp> fixed_time_;
};

}  // namespace minifs
