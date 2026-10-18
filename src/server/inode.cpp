#include "minifs/inode.h"

namespace minifs {

InodeNumber InodeTable::allocate(InodeType type, const std::string& name, InodeNumber parent) {
    const InodeNumber ino = next_ino_++;
    const Timestamp now_ts = now();

    Inode node;
    node.metadata.ino = ino;
    node.metadata.type = type;
    node.metadata.name = name;
    node.metadata.size = 0;
    node.metadata.created_at = now_ts;
    node.metadata.modified_at = now_ts;
    node.metadata.parent_ino = parent;
    inodes_.emplace(ino, std::move(node));
    return ino;
}

bool InodeTable::create_root() {
    if (inodes_.count(INODE_ROOT) != 0) return false;
    const Timestamp now_ts = now();

    Inode node;
    node.metadata.ino = INODE_ROOT;
    node.metadata.type = InodeType::Directory;
    node.metadata.name = "/";
    node.metadata.created_at = now_ts;
    node.metadata.modified_at = now_ts;
    node.metadata.parent_ino = INODE_ROOT;
    inodes_.emplace(INODE_ROOT, std::move(node));
    return true;
}

Timestamp InodeTable::now() const {
    if (fixed_time_) return *fixed_time_;
    return std::chrono::time_point_cast<std::chrono::microseconds>(std::chrono::system_clock::now());
}

Inode& InodeTable::insert(Inode inode) {
    const InodeNumber ino = inode.metadata.ino;
    return inodes_[ino] = std::move(inode);
}

Inode* InodeTable::get(InodeNumber ino) {
    auto it = inodes_.find(ino);
    return it == inodes_.end() ? nullptr : &it->second;
}

const Inode* InodeTable::get(InodeNumber ino) const {
    auto it = inodes_.find(ino);
    return it == inodes_.end() ? nullptr : &it->second;
}

bool InodeTable::exists(InodeNumber ino) const {
    return inodes_.count(ino) != 0;
}

void InodeTable::deallocate(InodeNumber ino) {
    inodes_.erase(ino);
}

}  // namespace minifs
