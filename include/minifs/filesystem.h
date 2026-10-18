#pragma once
#include <optional>
#include <string>
#include <vector>

#include "minifs/error_codes.h"
#include "minifs/inode.h"
#include "minifs/limits.h"

namespace minifs {

// Maximum directory nesting rm_rf will delete in one call.
constexpr int MAX_RECURSION_DEPTH = 256;

// In-memory filesystem core. Not thread-safe; callers serialise access.
// Every path operation takes the caller's current working directory as an
// inode number (used for relative paths).
class Filesystem {
public:
    // Creates the root directory.
    explicit Filesystem(const ResourceLimits& limits = ResourceLimits());

    struct DirEntry {
        std::string name;
        InodeType type;
        InodeNumber ino;
    };

    struct ResolvedParent {
        InodeNumber parent_ino;
        std::string child_name;
    };

    struct LsEntry {
        std::string name;
    };

    struct LsLongEntry {
        std::string name;
        InodeType type;
        uint64_t size;
        Timestamp created_at;
        Timestamp modified_at;
        InodeNumber ino;
    };

    // --- Directory entry management (no path resolution) ---
    Result<InodeNumber> add_child(InodeNumber parent_ino, const std::string& name, InodeType type);
    // Unlinks and deallocates a file or empty directory.
    Result<void> remove_child(InodeNumber parent_ino, const std::string& name);
    Result<InodeNumber> lookup_child(InodeNumber parent_ino, const std::string& name) const;
    // Unspecified order.
    Result<std::vector<DirEntry>> list_children(InodeNumber ino) const;

    // --- Inode access ---
    const Inode* get_inode(InodeNumber ino) const { return table_.get(ino); }
    Inode* get_inode(InodeNumber ino) { return table_.get(ino); }
    InodeNumber root_ino() const { return INODE_ROOT; }

    // --- Persistence support ---
    const InodeTable& inode_table() const { return table_; }
    // While set, every timestamp the filesystem generates is `t` (WAL replay and
    // logged mutations use this so recovered state is identical to live state).
    void set_fixed_time(std::optional<Timestamp> t) { table_.set_fixed_time(t); }
    // Replaces the whole state with `table` (from a snapshot) after checking its
    // structural invariants; ERR_DATA_CORRUPT if they do not hold, in which case
    // the filesystem is left unchanged.
    Result<void> restore(InodeTable table);

    // --- Path resolution ---
    // Absolute paths start at root; relative paths start at cwd_ino
    // (ERR_CWD_DELETED if it no longer exists, ERR_NOT_A_DIRECTORY if a file).
    Result<InodeNumber> resolve_path(const std::string& path, InodeNumber cwd_ino = INODE_ROOT) const;
    // Resolves everything but the last component. Fails with ERR_INVALID_PATH
    // if the path has no final component (e.g. "/" or ".").
    Result<ResolvedParent> resolve_parent(const std::string& path,
                                          InodeNumber cwd_ino = INODE_ROOT) const;

    // --- File contents (inode-based; binary-safe) ---
    // Errors: ERR_NOT_FOUND, ERR_IS_A_DIRECTORY, ERR_RESOURCE_LIMIT.
    Result<void> write_file(InodeNumber ino, const std::vector<uint8_t>& data);
    Result<std::vector<uint8_t>> read_file(InodeNumber ino) const;
    Result<void> append_file(InodeNumber ino, const std::vector<uint8_t>& data);
    Result<void> truncate_file(InodeNumber ino);
    // Offset-based I/O. Reads are clamped to the end of file; writes past the
    // end extend the file, zero-filling the gap.
    Result<std::vector<uint8_t>> read_file_at(InodeNumber ino, uint64_t offset, uint64_t length) const;
    Result<void> write_file_at(InodeNumber ino, uint64_t offset, const std::vector<uint8_t>& data);

    // --- File contents (path-based wrappers) ---
    Result<void> write_file(const std::string& path, const std::vector<uint8_t>& data,
                            InodeNumber cwd = INODE_ROOT);
    Result<std::vector<uint8_t>> read_file(const std::string& path, InodeNumber cwd = INODE_ROOT) const;
    Result<void> append_file(const std::string& path, const std::vector<uint8_t>& data,
                             InodeNumber cwd = INODE_ROOT);
    Result<void> truncate_file(const std::string& path, InodeNumber cwd = INODE_ROOT);
    Result<std::vector<uint8_t>> read_file_at(const std::string& path, uint64_t offset,
                                              uint64_t length, InodeNumber cwd = INODE_ROOT) const;
    Result<void> write_file_at(const std::string& path, uint64_t offset,
                               const std::vector<uint8_t>& data, InodeNumber cwd = INODE_ROOT);

    // Absolute path of an inode ('/' for root). ERR_NOT_FOUND if it no longer exists.
    Result<std::string> path_of(InodeNumber ino) const;

    // --- Commands ---
    // Metadata copy for any entry (directory size = number of children).
    Result<InodeMetadata> stat(const std::string& path, InodeNumber cwd_ino = INODE_ROOT) const;
    // Moves/renames. If dst is an existing directory, src moves into it; if dst
    // is an existing file and src a file, dst is replaced. Inode numbers are
    // preserved. A directory cannot move into itself or a descendant
    // (ERR_INVALID_PATH).
    Result<void> mv(const std::string& src, const std::string& dst, InodeNumber cwd_ino = INODE_ROOT);
    Result<void> mkdir(const std::string& path, InodeNumber cwd_ino = INODE_ROOT);
    // Empty path lists cwd_ino. Results sorted by name.
    Result<std::vector<LsEntry>> ls(const std::string& path, InodeNumber cwd_ino = INODE_ROOT) const;
    Result<std::vector<LsLongEntry>> ls_long(const std::string& path,
                                             InodeNumber cwd_ino = INODE_ROOT) const;
    Result<void> touch(const std::string& path, InodeNumber cwd_ino = INODE_ROOT);
    // Removes a file or empty directory.
    Result<void> rm(const std::string& path, InodeNumber cwd_ino = INODE_ROOT);
    // Removes a file or a whole directory tree. All-or-nothing with respect to
    // the depth limit: nothing is deleted if the tree is deeper than
    // MAX_RECURSION_DEPTH.
    Result<void> rm_rf(const std::string& path, InodeNumber cwd_ino = INODE_ROOT);

    // True if `ancestor` is `descendant` or lies on its parent chain.
    bool is_ancestor(InodeNumber ancestor, InodeNumber descendant) const;
    const ResourceLimits& limits() const { return limits_; }
    // Sum of all file sizes, in bytes.
    uint64_t total_size() const { return total_bytes_; }

private:
    Inode* file_inode(InodeNumber ino, ErrorCode* err);
    const Inode* file_inode(InodeNumber ino, ErrorCode* err) const;
    Result<void> check_new_size(const Inode& file, uint64_t new_size) const;
    void commit_size(Inode& file, uint64_t new_size);
    // Deallocates one inode, releasing its bytes from the total.
    void release_inode(InodeNumber ino);
    Result<InodeNumber> walk(InodeNumber start, const std::vector<std::string>& components,
                             size_t count) const;
    Result<InodeNumber> start_inode(bool absolute, InodeNumber cwd_ino) const;
    bool subtree_within_depth(InodeNumber ino, int depth) const;
    void remove_subtree(InodeNumber ino);

    InodeTable table_;
    ResourceLimits limits_;
    uint64_t total_bytes_ = 0;
};

}  // namespace minifs
