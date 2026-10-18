#include "minifs/filesystem.h"

#include <algorithm>

#include "minifs/path.h"

namespace minifs {

namespace {
using Err = ErrorCode;

bool valid_entry_name(const std::string& name) {
    return !name.empty() && name != "." && name != ".." &&
           name.find('/') == std::string::npos && name.find('\0') == std::string::npos;
}
}  // namespace

Filesystem::Filesystem() {
    table_.create_root();
}

// ---------------------------------------------------------------------------
// Directory entries
// ---------------------------------------------------------------------------

Result<InodeNumber> Filesystem::add_child(InodeNumber parent_ino, const std::string& name,
                                          InodeType type) {
    Inode* parent = table_.get(parent_ino);
    if (!parent) return Result<InodeNumber>::err(Err::ERR_NOT_FOUND);
    if (parent->metadata.type != InodeType::Directory) {
        return Result<InodeNumber>::err(Err::ERR_NOT_A_DIRECTORY);
    }
    if (!valid_entry_name(name)) return Result<InodeNumber>::err(Err::ERR_INVALID_PATH);
    if (name.size() > MAX_NAME_LENGTH) return Result<InodeNumber>::err(Err::ERR_NAME_TOO_LONG);
    if (parent->children.count(name) != 0) {
        return Result<InodeNumber>::err(Err::ERR_ALREADY_EXISTS);
    }

    const InodeNumber ino = table_.allocate(type, name, parent_ino);
    parent = table_.get(parent_ino);  // re-fetch: allocate may rehash the table
    parent->children.emplace(name, ino);
    parent->metadata.size = parent->children.size();
    parent->metadata.modified_at = std::chrono::system_clock::now();
    return Result<InodeNumber>::ok(ino);
}

Result<void> Filesystem::remove_child(InodeNumber parent_ino, const std::string& name) {
    Inode* parent = table_.get(parent_ino);
    if (!parent) return Result<void>::err(Err::ERR_NOT_FOUND);
    if (parent->metadata.type != InodeType::Directory) {
        return Result<void>::err(Err::ERR_NOT_A_DIRECTORY);
    }
    auto it = parent->children.find(name);
    if (it == parent->children.end()) return Result<void>::err(Err::ERR_NOT_FOUND);

    const InodeNumber child_ino = it->second;
    const Inode* child = table_.get(child_ino);
    if (child && child->metadata.type == InodeType::Directory && !child->children.empty()) {
        return Result<void>::err(Err::ERR_NOT_EMPTY);
    }

    parent->children.erase(it);
    table_.deallocate(child_ino);
    parent->metadata.size = parent->children.size();
    parent->metadata.modified_at = std::chrono::system_clock::now();
    return Result<void>::ok();
}

Result<InodeNumber> Filesystem::lookup_child(InodeNumber parent_ino, const std::string& name) const {
    const Inode* parent = table_.get(parent_ino);
    if (!parent) return Result<InodeNumber>::err(Err::ERR_NOT_FOUND);
    if (parent->metadata.type != InodeType::Directory) {
        return Result<InodeNumber>::err(Err::ERR_NOT_A_DIRECTORY);
    }
    auto it = parent->children.find(name);
    if (it == parent->children.end()) return Result<InodeNumber>::err(Err::ERR_NOT_FOUND);
    return Result<InodeNumber>::ok(it->second);
}

Result<std::vector<Filesystem::DirEntry>> Filesystem::list_children(InodeNumber ino) const {
    using R = Result<std::vector<DirEntry>>;
    const Inode* dir = table_.get(ino);
    if (!dir) return R::err(Err::ERR_NOT_FOUND);
    if (dir->metadata.type != InodeType::Directory) return R::err(Err::ERR_NOT_A_DIRECTORY);

    std::vector<DirEntry> out;
    out.reserve(dir->children.size());
    for (const auto& kv : dir->children) {
        const Inode* child = table_.get(kv.second);
        if (!child) continue;  // cannot happen while invariants hold
        out.push_back({kv.first, child->metadata.type, kv.second});
    }
    return R::ok(std::move(out));
}

// ---------------------------------------------------------------------------
// Path resolution
// ---------------------------------------------------------------------------

Result<InodeNumber> Filesystem::start_inode(bool absolute, InodeNumber cwd_ino) const {
    if (absolute) return Result<InodeNumber>::ok(INODE_ROOT);
    const Inode* cwd = table_.get(cwd_ino);
    if (!cwd) return Result<InodeNumber>::err(Err::ERR_CWD_DELETED);
    if (cwd->metadata.type != InodeType::Directory) {
        return Result<InodeNumber>::err(Err::ERR_NOT_A_DIRECTORY);
    }
    return Result<InodeNumber>::ok(cwd_ino);
}

// Walks the first `count` components starting at `start` (a directory).
Result<InodeNumber> Filesystem::walk(InodeNumber start, const std::vector<std::string>& components,
                                     size_t count) const {
    InodeNumber current = start;
    for (size_t i = 0; i < count; ++i) {
        const Inode* node = table_.get(current);
        if (!node) return Result<InodeNumber>::err(Err::ERR_NOT_FOUND);
        if (node->metadata.type != InodeType::Directory) {
            return Result<InodeNumber>::err(Err::ERR_NOT_A_DIRECTORY);
        }
        if (components[i] == "..") {
            current = node->metadata.parent_ino;  // root's parent is root
            continue;
        }
        auto it = node->children.find(components[i]);
        if (it == node->children.end()) return Result<InodeNumber>::err(Err::ERR_NOT_FOUND);
        current = it->second;
    }
    return Result<InodeNumber>::ok(current);
}

Result<InodeNumber> Filesystem::resolve_path(const std::string& path, InodeNumber cwd_ino) const {
    auto parsed = parse_path(path);
    if (parsed.is_err()) return Result<InodeNumber>::err(parsed.error());
    const ParsedPath& p = parsed.value();

    auto start = start_inode(p.is_absolute, cwd_ino);
    if (start.is_err()) return start;
    return walk(start.value(), p.components, p.components.size());
}

Result<Filesystem::ResolvedParent> Filesystem::resolve_parent(const std::string& path,
                                                              InodeNumber cwd_ino) const {
    using R = Result<ResolvedParent>;
    auto parsed = parse_path(path);
    if (parsed.is_err()) return R::err(parsed.error());
    const ParsedPath& p = parsed.value();
    if (p.components.empty()) return R::err(Err::ERR_INVALID_PATH);

    auto start = start_inode(p.is_absolute, cwd_ino);
    if (start.is_err()) return R::err(start.error());

    const size_t last = p.components.size() - 1;
    auto parent = walk(start.value(), p.components, last);
    if (parent.is_err()) return R::err(parent.error());

    const Inode* pnode = table_.get(parent.value());
    if (!pnode || pnode->metadata.type != InodeType::Directory) {
        return R::err(Err::ERR_NOT_A_DIRECTORY);
    }
    return R::ok(ResolvedParent{parent.value(), p.components[last]});
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

Result<void> Filesystem::mkdir(const std::string& path, InodeNumber cwd_ino) {
    // An existing target (including "/", ".", "..") is "already exists".
    auto existing = resolve_path(path, cwd_ino);
    if (existing.is_ok()) return Result<void>::err(Err::ERR_ALREADY_EXISTS);
    if (existing.error() != Err::ERR_NOT_FOUND) return Result<void>::err(existing.error());

    auto rp = resolve_parent(path, cwd_ino);
    if (rp.is_err()) return Result<void>::err(rp.error());
    auto added = add_child(rp.value().parent_ino, rp.value().child_name, InodeType::Directory);
    if (added.is_err()) return Result<void>::err(added.error());
    return Result<void>::ok();
}

Result<std::vector<Filesystem::LsEntry>> Filesystem::ls(const std::string& path,
                                                        InodeNumber cwd_ino) const {
    using R = Result<std::vector<LsEntry>>;
    auto ino = resolve_path(path.empty() ? "." : path, cwd_ino);
    if (ino.is_err()) return R::err(ino.error());
    auto kids = list_children(ino.value());
    if (kids.is_err()) return R::err(kids.error());

    std::vector<LsEntry> out;
    for (const auto& e : kids.value()) out.push_back({e.name});
    std::sort(out.begin(), out.end(),
              [](const LsEntry& a, const LsEntry& b) { return a.name < b.name; });
    return R::ok(std::move(out));
}

Result<std::vector<Filesystem::LsLongEntry>> Filesystem::ls_long(const std::string& path,
                                                                 InodeNumber cwd_ino) const {
    using R = Result<std::vector<LsLongEntry>>;
    auto ino = resolve_path(path.empty() ? "." : path, cwd_ino);
    if (ino.is_err()) return R::err(ino.error());
    auto kids = list_children(ino.value());
    if (kids.is_err()) return R::err(kids.error());

    std::vector<LsLongEntry> out;
    for (const auto& e : kids.value()) {
        const Inode* n = table_.get(e.ino);
        out.push_back({e.name, n->metadata.type, n->metadata.size, n->metadata.created_at,
                       n->metadata.modified_at, e.ino});
    }
    std::sort(out.begin(), out.end(),
              [](const LsLongEntry& a, const LsLongEntry& b) { return a.name < b.name; });
    return R::ok(std::move(out));
}

Result<void> Filesystem::touch(const std::string& path, InodeNumber cwd_ino) {
    auto existing = resolve_path(path, cwd_ino);
    if (existing.is_ok()) {
        table_.get(existing.value())->metadata.modified_at = std::chrono::system_clock::now();
        return Result<void>::ok();
    }
    if (existing.error() != Err::ERR_NOT_FOUND) return Result<void>::err(existing.error());

    auto rp = resolve_parent(path, cwd_ino);
    if (rp.is_err()) return Result<void>::err(rp.error());
    auto added = add_child(rp.value().parent_ino, rp.value().child_name, InodeType::File);
    if (added.is_err()) return Result<void>::err(added.error());
    return Result<void>::ok();
}

Result<void> Filesystem::rm(const std::string& path, InodeNumber cwd_ino) {
    auto ino = resolve_path(path, cwd_ino);
    if (ino.is_err()) return Result<void>::err(ino.error());
    if (ino.value() == INODE_ROOT) return Result<void>::err(Err::ERR_ROOT_PROTECTED);

    // Unlink via the inode's own parent/name so "." and ".." targets work.
    const Inode* node = table_.get(ino.value());
    return remove_child(node->metadata.parent_ino, node->metadata.name);
}

bool Filesystem::subtree_within_depth(InodeNumber ino, int depth) const {
    if (depth > MAX_RECURSION_DEPTH) return false;
    const Inode* node = table_.get(ino);
    if (!node) return true;
    for (const auto& kv : node->children) {
        if (!subtree_within_depth(kv.second, depth + 1)) return false;
    }
    return true;
}

void Filesystem::remove_subtree(InodeNumber ino) {
    Inode* node = table_.get(ino);
    if (!node) return;
    // Copy: children are removed from the table while we iterate.
    const std::vector<InodeNumber> kids = [&] {
        std::vector<InodeNumber> v;
        for (const auto& kv : node->children) v.push_back(kv.second);
        return v;
    }();
    for (InodeNumber k : kids) remove_subtree(k);
    table_.deallocate(ino);
}

Result<void> Filesystem::rm_rf(const std::string& path, InodeNumber cwd_ino) {
    auto ino = resolve_path(path, cwd_ino);
    if (ino.is_err()) return Result<void>::err(ino.error());
    if (ino.value() == INODE_ROOT) return Result<void>::err(Err::ERR_ROOT_PROTECTED);

    // Check the depth limit up front so a failure leaves the tree untouched.
    if (!subtree_within_depth(ino.value(), 0)) return Result<void>::err(Err::ERR_RESOURCE_LIMIT);

    const Inode* node = table_.get(ino.value());
    Inode* parent = table_.get(node->metadata.parent_ino);
    const std::string name = node->metadata.name;

    remove_subtree(ino.value());
    parent->children.erase(name);
    parent->metadata.size = parent->children.size();
    parent->metadata.modified_at = std::chrono::system_clock::now();
    return Result<void>::ok();
}

}  // namespace minifs
