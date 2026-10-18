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

Filesystem::Filesystem(const ResourceLimits& limits) : limits_(limits) {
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
    if (name.size() > limits_.max_name_length) {
        return Result<InodeNumber>::err(Err::ERR_NAME_TOO_LONG);
    }
    if (parent->children.count(name) != 0) {
        return Result<InodeNumber>::err(Err::ERR_ALREADY_EXISTS);
    }
    if (parent->children.size() >= limits_.max_children || table_.count() >= limits_.max_inodes) {
        return Result<InodeNumber>::err(Err::ERR_RESOURCE_LIMIT);
    }

    const InodeNumber ino = table_.allocate(type, name, parent_ino);
    parent = table_.get(parent_ino);  // re-fetch: allocate may rehash the table
    parent->children.emplace(name, ino);
    parent->metadata.size = parent->children.size();
    parent->metadata.modified_at = table_.now();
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
    release_inode(child_ino);
    parent->metadata.size = parent->children.size();
    parent->metadata.modified_at = table_.now();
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
    auto parsed = parse_path(path, limits_.max_path_length, limits_.max_name_length);
    if (parsed.is_err()) return Result<InodeNumber>::err(parsed.error());
    const ParsedPath& p = parsed.value();

    auto start = start_inode(p.is_absolute, cwd_ino);
    if (start.is_err()) return start;
    return walk(start.value(), p.components, p.components.size());
}

Result<Filesystem::ResolvedParent> Filesystem::resolve_parent(const std::string& path,
                                                              InodeNumber cwd_ino) const {
    using R = Result<ResolvedParent>;
    auto parsed = parse_path(path, limits_.max_path_length, limits_.max_name_length);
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
        table_.get(existing.value())->metadata.modified_at = table_.now();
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
    release_inode(ino);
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
    parent->metadata.modified_at = table_.now();
    return Result<void>::ok();
}

// ---------------------------------------------------------------------------
// File contents
// ---------------------------------------------------------------------------

void Filesystem::release_inode(InodeNumber ino) {
    const Inode* n = table_.get(ino);
    if (n && n->metadata.type == InodeType::File) total_bytes_ -= n->metadata.size;
    table_.deallocate(ino);
}

Inode* Filesystem::file_inode(InodeNumber ino, ErrorCode* err) {
    Inode* n = table_.get(ino);
    if (!n) { *err = Err::ERR_NOT_FOUND; return nullptr; }
    if (n->metadata.type != InodeType::File) { *err = Err::ERR_IS_A_DIRECTORY; return nullptr; }
    return n;
}

const Inode* Filesystem::file_inode(InodeNumber ino, ErrorCode* err) const {
    const Inode* n = table_.get(ino);
    if (!n) { *err = Err::ERR_NOT_FOUND; return nullptr; }
    if (n->metadata.type != InodeType::File) { *err = Err::ERR_IS_A_DIRECTORY; return nullptr; }
    return n;
}

Result<void> Filesystem::check_new_size(const Inode& file, uint64_t new_size) const {
    if (new_size > limits_.max_file_size) return Result<void>::err(Err::ERR_RESOURCE_LIMIT);
    const uint64_t old_size = file.metadata.size;
    if (new_size > old_size && total_bytes_ + (new_size - old_size) > limits_.max_total_size) {
        return Result<void>::err(Err::ERR_RESOURCE_LIMIT);
    }
    return Result<void>::ok();
}

void Filesystem::commit_size(Inode& file, uint64_t new_size) {
    total_bytes_ = total_bytes_ - file.metadata.size + new_size;
    file.metadata.size = new_size;
    file.metadata.modified_at = table_.now();
}

Result<void> Filesystem::write_file(InodeNumber ino, const std::vector<uint8_t>& data) {
    Err e = Err::OK;
    Inode* n = file_inode(ino, &e);
    if (!n) return Result<void>::err(e);
    auto ok = check_new_size(*n, data.size());
    if (ok.is_err()) return ok;
    n->content.assign(data);
    commit_size(*n, data.size());
    return Result<void>::ok();
}

Result<std::vector<uint8_t>> Filesystem::read_file(InodeNumber ino) const {
    Err e = Err::OK;
    const Inode* n = file_inode(ino, &e);
    if (!n) return Result<std::vector<uint8_t>>::err(e);
    return Result<std::vector<uint8_t>>::ok(n->content.to_vector());
}

Result<void> Filesystem::append_file(InodeNumber ino, const std::vector<uint8_t>& data) {
    Err e = Err::OK;
    Inode* n = file_inode(ino, &e);
    if (!n) return Result<void>::err(e);
    const uint64_t new_size = n->metadata.size + data.size();
    auto ok = check_new_size(*n, new_size);
    if (ok.is_err()) return ok;
    n->content.append(data);
    commit_size(*n, new_size);
    return Result<void>::ok();
}

Result<void> Filesystem::truncate_file(InodeNumber ino) {
    Err e = Err::OK;
    Inode* n = file_inode(ino, &e);
    if (!n) return Result<void>::err(e);
    n->content.clear();
    commit_size(*n, 0);
    return Result<void>::ok();
}

Result<std::vector<uint8_t>> Filesystem::read_file_at(InodeNumber ino, uint64_t offset,
                                                      uint64_t length) const {
    Err e = Err::OK;
    const Inode* n = file_inode(ino, &e);
    if (!n) return Result<std::vector<uint8_t>>::err(e);
    return Result<std::vector<uint8_t>>::ok(n->content.read(offset, length));
}

Result<void> Filesystem::write_file_at(InodeNumber ino, uint64_t offset,
                                       const std::vector<uint8_t>& data) {
    Err e = Err::OK;
    Inode* n = file_inode(ino, &e);
    if (!n) return Result<void>::err(e);
    if (data.empty()) return Result<void>::ok();
    // Guard against overflow before computing the end offset.
    if (offset > limits_.max_file_size || data.size() > limits_.max_file_size - offset) {
        return Result<void>::err(Err::ERR_RESOURCE_LIMIT);
    }
    const uint64_t new_size = std::max<uint64_t>(n->metadata.size, offset + data.size());
    auto ok = check_new_size(*n, new_size);
    if (ok.is_err()) return ok;
    n->content.write(offset, data);
    commit_size(*n, new_size);
    return Result<void>::ok();
}

Result<void> Filesystem::write_file(const std::string& path, const std::vector<uint8_t>& data,
                                    InodeNumber cwd) {
    auto ino = resolve_path(path, cwd);
    if (ino.is_err()) return Result<void>::err(ino.error());
    return write_file(ino.value(), data);
}

Result<std::vector<uint8_t>> Filesystem::read_file(const std::string& path, InodeNumber cwd) const {
    auto ino = resolve_path(path, cwd);
    if (ino.is_err()) return Result<std::vector<uint8_t>>::err(ino.error());
    return read_file(ino.value());
}

Result<void> Filesystem::append_file(const std::string& path, const std::vector<uint8_t>& data,
                                     InodeNumber cwd) {
    auto ino = resolve_path(path, cwd);
    if (ino.is_err()) return Result<void>::err(ino.error());
    return append_file(ino.value(), data);
}

Result<void> Filesystem::truncate_file(const std::string& path, InodeNumber cwd) {
    auto ino = resolve_path(path, cwd);
    if (ino.is_err()) return Result<void>::err(ino.error());
    return truncate_file(ino.value());
}

Result<std::vector<uint8_t>> Filesystem::read_file_at(const std::string& path, uint64_t offset,
                                                      uint64_t length, InodeNumber cwd) const {
    auto ino = resolve_path(path, cwd);
    if (ino.is_err()) return Result<std::vector<uint8_t>>::err(ino.error());
    return read_file_at(ino.value(), offset, length);
}

Result<void> Filesystem::write_file_at(const std::string& path, uint64_t offset,
                                       const std::vector<uint8_t>& data, InodeNumber cwd) {
    auto ino = resolve_path(path, cwd);
    if (ino.is_err()) return Result<void>::err(ino.error());
    return write_file_at(ino.value(), offset, data);
}

// ---------------------------------------------------------------------------
// stat / mv
// ---------------------------------------------------------------------------

Result<InodeMetadata> Filesystem::stat(const std::string& path, InodeNumber cwd_ino) const {
    auto ino = resolve_path(path, cwd_ino);
    if (ino.is_err()) return Result<InodeMetadata>::err(ino.error());
    return Result<InodeMetadata>::ok(table_.get(ino.value())->metadata);
}

Result<std::string> Filesystem::path_of(InodeNumber ino) const {
    if (!table_.exists(ino)) return Result<std::string>::err(Err::ERR_NOT_FOUND);
    std::vector<const std::string*> parts;
    InodeNumber cur = ino;
    while (cur != INODE_ROOT) {
        const Inode* n = table_.get(cur);
        if (!n) return Result<std::string>::err(Err::ERR_INTERNAL);
        parts.push_back(&n->metadata.name);
        cur = n->metadata.parent_ino;
    }
    std::string out;
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) out += "/" + **it;
    return Result<std::string>::ok(out.empty() ? "/" : out);
}

bool Filesystem::is_ancestor(InodeNumber ancestor, InodeNumber descendant) const {
    InodeNumber cur = descendant;
    while (true) {
        if (cur == ancestor) return true;
        const Inode* n = table_.get(cur);
        if (!n || cur == INODE_ROOT) return false;
        cur = n->metadata.parent_ino;
    }
}

Result<void> Filesystem::mv(const std::string& src, const std::string& dst, InodeNumber cwd_ino) {
    using R = Result<void>;
    auto src_r = resolve_path(src, cwd_ino);
    if (src_r.is_err()) return R::err(src_r.error());
    const InodeNumber src_ino = src_r.value();
    if (src_ino == INODE_ROOT) return R::err(Err::ERR_ROOT_PROTECTED);
    const Inode* src_node = table_.get(src_ino);
    const bool src_is_dir = src_node->metadata.type == InodeType::Directory;
    const InodeNumber old_parent = src_node->metadata.parent_ino;
    const std::string old_name = src_node->metadata.name;

    InodeNumber new_parent = INODE_INVALID;
    std::string new_name;
    InodeNumber replace_ino = INODE_INVALID;  // existing file to overwrite

    auto dst_r = resolve_path(dst, cwd_ino);
    if (dst_r.is_ok()) {
        const InodeNumber dst_ino = dst_r.value();
        if (dst_ino == src_ino) return R::ok();  // moving onto itself
        const Inode* dst_node = table_.get(dst_ino);
        if (dst_node->metadata.type == InodeType::Directory) {
            new_parent = dst_ino;
            new_name = old_name;
            auto existing = lookup_child(new_parent, new_name);
            if (existing.is_ok()) {
                if (existing.value() == src_ino) return R::ok();  // already there
                const Inode* ex = table_.get(existing.value());
                if (src_is_dir || ex->metadata.type != InodeType::File) {
                    return R::err(Err::ERR_ALREADY_EXISTS);
                }
                replace_ino = existing.value();
            }
        } else {
            if (src_is_dir) return R::err(Err::ERR_NOT_A_DIRECTORY);
            new_parent = dst_node->metadata.parent_ino;
            new_name = dst_node->metadata.name;
            replace_ino = dst_ino;
        }
    } else if (dst_r.error() == Err::ERR_NOT_FOUND) {
        auto rp = resolve_parent(dst, cwd_ino);
        if (rp.is_err()) return R::err(rp.error());
        new_parent = rp.value().parent_ino;
        new_name = rp.value().child_name;
        if (!valid_entry_name(new_name)) return R::err(Err::ERR_INVALID_PATH);
        if (new_name.size() > limits_.max_name_length) return R::err(Err::ERR_NAME_TOO_LONG);
    } else {
        return R::err(dst_r.error());
    }

    // A directory cannot be moved into itself or any of its descendants.
    if (src_is_dir && is_ancestor(src_ino, new_parent)) return R::err(Err::ERR_INVALID_PATH);

    // Adding an entry to a different, full directory (not replacing one).
    if (replace_ino == INODE_INVALID && new_parent != old_parent &&
        table_.get(new_parent)->children.size() >= limits_.max_children) {
        return R::err(Err::ERR_RESOURCE_LIMIT);
    }

    // --- Commit: nothing below can fail ---
    const Timestamp now = table_.now();
    if (replace_ino != INODE_INVALID) {
        Inode* np = table_.get(new_parent);
        np->children.erase(new_name);
        release_inode(replace_ino);
    }

    Inode* op = table_.get(old_parent);
    op->children.erase(old_name);
    op->metadata.size = op->children.size();
    op->metadata.modified_at = now;

    Inode* np = table_.get(new_parent);
    np->children[new_name] = src_ino;
    np->metadata.size = np->children.size();
    np->metadata.modified_at = now;

    Inode* moved = table_.get(src_ino);
    moved->metadata.name = new_name;
    moved->metadata.parent_ino = new_parent;
    return R::ok();
}

}  // namespace minifs

namespace minifs {

Result<void> Filesystem::restore(InodeTable table) {
    using R = Result<void>;
    const auto& all = table.all();
    const Inode* root = table.get(INODE_ROOT);
    if (!root || root->metadata.type != InodeType::Directory || root->metadata.parent_ino != INODE_ROOT) {
        return R::err(Err::ERR_DATA_CORRUPT);
    }

    uint64_t total_bytes = 0;
    for (const auto& kv : all) {
        const Inode& n = kv.second;
        const InodeNumber ino = kv.first;
        if (ino == INODE_INVALID || n.metadata.ino != ino || ino >= table.next_ino()) {
            return R::err(Err::ERR_DATA_CORRUPT);
        }
        if (ino != INODE_ROOT) {
            // Every non-root inode must be linked from its parent under its own name.
            const Inode* parent = table.get(n.metadata.parent_ino);
            if (!parent || parent->metadata.type != InodeType::Directory ||
                !valid_entry_name(n.metadata.name)) {
                return R::err(Err::ERR_DATA_CORRUPT);
            }
            auto link = parent->children.find(n.metadata.name);
            if (link == parent->children.end() || link->second != ino) return R::err(Err::ERR_DATA_CORRUPT);
        }
        if (n.metadata.type == InodeType::Directory) {
            if (!n.content.empty() || n.metadata.size != n.children.size()) return R::err(Err::ERR_DATA_CORRUPT);
            for (const auto& child : n.children) {
                const Inode* c = table.get(child.second);
                if (!c || c->metadata.parent_ino != ino || c->metadata.name != child.first) {
                    return R::err(Err::ERR_DATA_CORRUPT);
                }
            }
        } else if (n.metadata.type == InodeType::File) {
            if (!n.children.empty() || n.metadata.size != n.content.size()) return R::err(Err::ERR_DATA_CORRUPT);
            total_bytes += n.content.size();
        } else {
            return R::err(Err::ERR_DATA_CORRUPT);
        }
    }

    // Everything must be reachable from the root (rules out detached cycles).
    std::vector<InodeNumber> stack{INODE_ROOT};
    size_t visited = 0;
    while (!stack.empty()) {
        const Inode* n = table.get(stack.back());
        stack.pop_back();
        ++visited;
        if (visited > all.size()) return R::err(Err::ERR_DATA_CORRUPT);
        for (const auto& child : n->children) stack.push_back(child.second);
    }
    if (visited != all.size()) return R::err(Err::ERR_DATA_CORRUPT);

    table_ = std::move(table);
    total_bytes_ = total_bytes;
    return R::ok();
}

}  // namespace minifs
