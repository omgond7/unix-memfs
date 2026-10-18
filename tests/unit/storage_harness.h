#pragma once
// Helpers for storage/crash tests: drive the same write path the server uses
// and compare filesystem states.
#include <algorithm>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "minifs/fault_io_env.h"
#include "minifs/mutation.h"
#include "minifs/snapshot.h"
#include "minifs/storage.h"
#include "test_support.h"

namespace minifs_test {

using namespace minifs;

// A filesystem plus its storage engine, wired like Server::dispatch does.
struct Live {
    std::unique_ptr<StorageEngine> engine;
    Filesystem fs;

    Result<void> run(const Request& r, InodeNumber cwd = INODE_ROOT) {
        return execute_mutation(fs, engine.get(), r, cwd);
    }
};

inline StorageConfig config_for(const std::string& dir, uint64_t every = 1000) {
    StorageConfig c;
    c.dir = dir;
    c.checkpoint_every_mutations = every;
    c.checkpoint_every_seconds = 0;
    return c;
}

// Opens (recovering) a store in cfg.dir.
inline Result<Live> open_live(IoEnv& io, const StorageConfig& cfg,
                              const ResourceLimits& limits = ResourceLimits()) {
    Live live;
    live.engine = std::make_unique<StorageEngine>(io, cfg);
    auto st = live.engine->open(limits);
    if (st.is_err()) return Result<Live>::err(st.error());
    live.fs = std::move(st.value().fs);
    return Result<Live>::ok(std::move(live));
}

// Bytes of the full snapshot encoding: equal iff the states (including
// timestamps and next inode number) are identical.
inline std::vector<uint8_t> exact_state(const Filesystem& fs) {
    return serialise_filesystem(fs, 0).value();
}

// Structure and contents only (no timestamps): for comparing against a freshly
// built reference.
inline std::string shape(const Filesystem& fs) {
    const InodeTable& t = fs.inode_table();
    std::vector<InodeNumber> inos;
    for (const auto& kv : t.all()) inos.push_back(kv.first);
    std::sort(inos.begin(), inos.end());
    std::ostringstream out;
    for (InodeNumber i : inos) {
        const Inode& n = *t.get(i);
        out << i << ' ' << (n.metadata.type == InodeType::Directory ? 'd' : 'f') << ' '
            << n.metadata.name << ' ' << n.metadata.parent_ino << ' ' << n.metadata.size;
        if (n.metadata.type == InodeType::File) {
            auto v = n.content.to_vector();
            out << ' ';
            for (uint8_t b : v) out << std::hex << int(b) << std::dec << ',';
        }
        out << '\n';
    }
    out << "next=" << t.next_ino() << '\n';
    return out.str();
}

// The state after the first n of `ops`, built in memory only.
inline Filesystem reference_after(const std::vector<Request>& ops, size_t n) {
    Filesystem fs;
    for (size_t i = 0; i < n; ++i) execute_mutation(fs, nullptr, ops[i], INODE_ROOT);
    return fs;
}

inline std::vector<std::string> list_names(IoEnv& io, const std::string& dir) {
    auto r = io.list_dir(dir);
    std::vector<std::string> v = r.is_ok() ? r.value() : std::vector<std::string>{};
    std::sort(v.begin(), v.end());
    return v;
}

inline std::vector<Request> sample_ops() {
    return {
        MkdirRequest{"/docs"},
        TouchRequest{"/docs/a.txt"},
        WriteRequest{"/docs/a.txt", {'h', 'e', 'l', 'l', 'o'}},
        MkdirRequest{"/docs/sub"},
        AppendRequest{"/docs/a.txt", {'!', 0, '?'}},
        MvRequest{"/docs/a.txt", "/docs/sub"},
        TouchRequest{"/top"},
        WriteRequest{"/top", std::vector<uint8_t>(5000, 0xAB)},
        TruncateRequest{"/top"},
        RmRequest{"/top"},
        MkdirRequest{"/tmp"},
        MkdirRequest{"/tmp/x"},
        RmRfRequest{"/tmp"},
    };
}

}  // namespace minifs_test
