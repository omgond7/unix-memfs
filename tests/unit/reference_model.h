#pragma once
// An independent, deliberately simple model of MiniFS semantics for differential
// testing (MFS-066): a tree of heap nodes with std::map children and parent
// pointers. It shares no code with minifs::Filesystem (no inode table, no
// ChunkedBuffer, no Result<>), so agreement between the two is evidence that
// both implement the specified behaviour, error codes included.
#include <cstdint>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "minifs/error_codes.h"

namespace minifs_test {

using minifs::ErrorCode;
using Bytes = std::vector<uint8_t>;

class ModelFs {
public:
    ModelFs() : root_(new Node) {
        root_->dir = true;
        root_->parent = root_.get();   // root's parent is itself
    }

    ErrorCode mkdir(const std::string& path) { return create(path, true); }
    ErrorCode touch(const std::string& path) {
        Node* n;
        ErrorCode e = resolve(path, &n);
        if (e == ErrorCode::OK) return ErrorCode::OK;            // exists: only a timestamp changes
        if (e != ErrorCode::ERR_NOT_FOUND) return e;
        return create(path, false);
    }
    ErrorCode rm(const std::string& path) {
        Node* n;
        ErrorCode e = resolve(path, &n);
        if (e != ErrorCode::OK) return e;
        if (n == root_.get()) return ErrorCode::ERR_ROOT_PROTECTED;
        if (n->dir && !n->kids.empty()) return ErrorCode::ERR_NOT_EMPTY;
        detach(n);
        return ErrorCode::OK;
    }
    ErrorCode rm_rf(const std::string& path) {
        Node* n;
        ErrorCode e = resolve(path, &n);
        if (e != ErrorCode::OK) return e;
        if (n == root_.get()) return ErrorCode::ERR_ROOT_PROTECTED;
        if (!within_depth(n, 0)) return ErrorCode::ERR_RESOURCE_LIMIT;
        detach(n);
        return ErrorCode::OK;
    }
    ErrorCode write(const std::string& path, const Bytes& data) {
        Node* n;
        ErrorCode e = file_at(path, &n);
        if (e == ErrorCode::OK) n->data = data;
        return e;
    }
    ErrorCode append(const std::string& path, const Bytes& data) {
        Node* n;
        ErrorCode e = file_at(path, &n);
        if (e == ErrorCode::OK) n->data.insert(n->data.end(), data.begin(), data.end());
        return e;
    }
    ErrorCode truncate(const std::string& path) {
        Node* n;
        ErrorCode e = file_at(path, &n);
        if (e == ErrorCode::OK) n->data.clear();
        return e;
    }
    ErrorCode read(const std::string& path, Bytes* out) const {
        Node* n;
        ErrorCode e = file_at(path, &n);
        if (e == ErrorCode::OK) *out = n->data;
        return e;
    }
    ErrorCode ls(const std::string& path, std::vector<std::string>* names) const {
        Node* n;
        // By specification an empty path lists the working directory (the root here).
        ErrorCode e = resolve(path.empty() ? "." : path, &n);
        if (e != ErrorCode::OK) return e;
        if (!n->dir) return ErrorCode::ERR_NOT_A_DIRECTORY;
        names->clear();
        for (const auto& kv : n->kids) names->push_back(kv.first);   // std::map keeps them sorted
        return ErrorCode::OK;
    }
    // Directory size is its child count, a file's its length.
    ErrorCode stat(const std::string& path, bool* is_dir, uint64_t* size) const {
        Node* n;
        ErrorCode e = resolve(path, &n);
        if (e != ErrorCode::OK) return e;
        *is_dir = n->dir;
        *size = n->dir ? n->kids.size() : n->data.size();
        return ErrorCode::OK;
    }

    ErrorCode mv(const std::string& src_path, const std::string& dst_path) {
        Node* src;
        ErrorCode e = resolve(src_path, &src);
        if (e != ErrorCode::OK) return e;
        if (src == root_.get()) return ErrorCode::ERR_ROOT_PROTECTED;

        Node* new_parent = nullptr;
        std::string new_name;
        Node* replace = nullptr;

        Node* dst;
        e = resolve(dst_path, &dst);
        if (e == ErrorCode::OK) {
            if (dst == src) return ErrorCode::OK;
            if (dst->dir) {
                new_parent = dst;
                new_name = src->name;
                auto it = dst->kids.find(new_name);
                if (it != dst->kids.end()) {
                    if (it->second.get() == src) return ErrorCode::OK;     // already there
                    if (src->dir || it->second->dir) return ErrorCode::ERR_ALREADY_EXISTS;
                    replace = it->second.get();                            // file over file
                }
            } else {
                if (src->dir) return ErrorCode::ERR_NOT_A_DIRECTORY;
                new_parent = dst->parent;
                new_name = dst->name;
                replace = dst;
            }
        } else if (e == ErrorCode::ERR_NOT_FOUND) {
            e = parent_of(dst_path, &new_parent, &new_name);
            if (e != ErrorCode::OK) return e;
        } else {
            return e;
        }

        if (src->dir && is_ancestor(src, new_parent)) return ErrorCode::ERR_INVALID_PATH;

        if (replace) new_parent->kids.erase(replace->name);                 // destroys the replaced file
        std::unique_ptr<Node> moving = std::move(src->parent->kids[src->name]);
        src->parent->kids.erase(src->name);
        moving->name = new_name;
        moving->parent = new_parent;
        new_parent->kids[new_name] = std::move(moving);
        return ErrorCode::OK;
    }

    size_t node_count() const { return count(root_.get()); }
    uint64_t total_bytes() const { return bytes(root_.get()); }

    // Canonical text form of the whole tree (paths, kinds, sizes, contents).
    std::string dump() const {
        std::ostringstream out;
        dump_node(root_.get(), "", out);
        return out.str();
    }

private:
    struct Node {
        bool dir = false;
        Bytes data;
        std::map<std::string, std::unique_ptr<Node>> kids;
        Node* parent = nullptr;
        std::string name;
    };

    static constexpr size_t kMaxPath = 4096, kMaxName = 255;
    static constexpr int kMaxDepth = 256;

    // Splits and lexically normalises: "." dropped, ".." pops (dropped at the root),
    // repeated and trailing slashes ignored.
    static ErrorCode parse(const std::string& path, std::vector<std::string>* comps) {
        if (path.empty()) return ErrorCode::ERR_INVALID_PATH;
        if (path.size() > kMaxPath) return ErrorCode::ERR_PATH_TOO_LONG;
        if (path.find('\0') != std::string::npos) return ErrorCode::ERR_INVALID_PATH;
        comps->clear();
        std::string cur;
        for (size_t i = 0; i <= path.size(); ++i) {
            if (i < path.size() && path[i] != '/') { cur.push_back(path[i]); continue; }
            if (cur.empty() || cur == ".") { cur.clear(); continue; }
            if (cur.size() > kMaxName) return ErrorCode::ERR_NAME_TOO_LONG;
            if (cur == "..") {
                if (!comps->empty()) comps->pop_back();
            } else {
                comps->push_back(cur);
            }
            cur.clear();
        }
        return ErrorCode::OK;
    }

    ErrorCode walk(const std::vector<std::string>& comps, size_t count, Node** out) const {
        Node* cur = root_.get();
        for (size_t i = 0; i < count; ++i) {
            if (!cur->dir) return ErrorCode::ERR_NOT_A_DIRECTORY;
            auto it = cur->kids.find(comps[i]);
            if (it == cur->kids.end()) return ErrorCode::ERR_NOT_FOUND;
            cur = it->second.get();
        }
        *out = cur;
        return ErrorCode::OK;
    }

    ErrorCode resolve(const std::string& path, Node** out) const {
        std::vector<std::string> comps;
        ErrorCode e = parse(path, &comps);
        if (e != ErrorCode::OK) return e;
        return walk(comps, comps.size(), out);
    }

    ErrorCode parent_of(const std::string& path, Node** parent, std::string* name) const {
        std::vector<std::string> comps;
        ErrorCode e = parse(path, &comps);
        if (e != ErrorCode::OK) return e;
        if (comps.empty()) return ErrorCode::ERR_INVALID_PATH;
        e = walk(comps, comps.size() - 1, parent);
        if (e != ErrorCode::OK) return e;
        if (!(*parent)->dir) return ErrorCode::ERR_NOT_A_DIRECTORY;
        *name = comps.back();
        return ErrorCode::OK;
    }

    ErrorCode file_at(const std::string& path, Node** out) const {
        ErrorCode e = resolve(path, out);
        if (e != ErrorCode::OK) return e;
        return (*out)->dir ? ErrorCode::ERR_IS_A_DIRECTORY : ErrorCode::OK;
    }

    ErrorCode create(const std::string& path, bool dir) {
        Node* existing;
        ErrorCode e = resolve(path, &existing);
        if (e == ErrorCode::OK) return ErrorCode::ERR_ALREADY_EXISTS;
        if (e != ErrorCode::ERR_NOT_FOUND) return e;
        Node* parent;
        std::string name;
        e = parent_of(path, &parent, &name);
        if (e != ErrorCode::OK) return e;
        auto n = std::make_unique<Node>();
        n->dir = dir;
        n->parent = parent;
        n->name = name;
        parent->kids[name] = std::move(n);
        return ErrorCode::OK;
    }

    void detach(Node* n) { n->parent->kids.erase(n->name); }

    static bool is_ancestor(const Node* ancestor, const Node* node) {
        for (const Node* cur = node;; cur = cur->parent) {
            if (cur == ancestor) return true;
            if (cur->parent == cur) return false;   // reached the root
        }
    }

    static bool within_depth(const Node* n, int depth) {
        if (depth > kMaxDepth) return false;
        for (const auto& kv : n->kids) if (!within_depth(kv.second.get(), depth + 1)) return false;
        return true;
    }

    static size_t count(const Node* n) {
        size_t c = 1;
        for (const auto& kv : n->kids) c += count(kv.second.get());
        return c;
    }

    static uint64_t bytes(const Node* n) {
        uint64_t b = n->data.size();
        for (const auto& kv : n->kids) b += bytes(kv.second.get());
        return b;
    }

    static void dump_node(const Node* n, const std::string& path, std::ostringstream& out) {
        out << (path.empty() ? "/" : path) << (n->dir ? " d " : " f ");
        if (n->dir) {
            out << n->kids.size();
        } else {
            out << n->data.size() << ' ';
            for (uint8_t b : n->data) out << std::hex << int(b) << std::dec << ',';
        }
        out << '\n';
        for (const auto& kv : n->kids) dump_node(kv.second.get(), path + "/" + kv.first, out);
    }

    std::unique_ptr<Node> root_;
};

}  // namespace minifs_test
