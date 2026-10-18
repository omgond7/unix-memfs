#pragma once
#include <string>
#include <vector>

#include "minifs/error_codes.h"
#include "minifs/inode.h"

namespace minifs {

// Maximum directory nesting rm_rf will delete in one call.
constexpr int MAX_RECURSION_DEPTH = 256;

// In-memory filesystem core. Not thread-safe; callers serialise access.
// Every path operation takes the caller's current working directory as an
// inode number (used for relative paths).
class Filesystem {
public:
    Filesystem();  // Creates the root directory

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

    // --- Path resolution ---
    // Absolute paths start at root; relative paths start at cwd_ino
    // (ERR_CWD_DELETED if it no longer exists, ERR_NOT_A_DIRECTORY if a file).
    Result<InodeNumber> resolve_path(const std::string& path, InodeNumber cwd_ino = INODE_ROOT) const;
    // Resolves everything but the last component. Fails with ERR_INVALID_PATH
    // if the path has no final component (e.g. "/" or ".").
    Result<ResolvedParent> resolve_parent(const std::string& path,
                                          InodeNumber cwd_ino = INODE_ROOT) const;

    // --- Commands ---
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

private:
    Result<InodeNumber> walk(InodeNumber start, const std::vector<std::string>& components,
                             size_t count) const;
    Result<InodeNumber> start_inode(bool absolute, InodeNumber cwd_ino) const;
    bool subtree_within_depth(InodeNumber ino, int depth) const;
    void remove_subtree(InodeNumber ino);

    InodeTable table_;
};

}  // namespace minifs
