// Differential testing (MFS-066): random operation sequences run against both the
// real Filesystem and an independent reference model; every result, every
// returned payload and (periodically) the entire tree must agree. Failures print
// the seed and operation index so they can be replayed exactly.
#include <gtest/gtest.h>

#include <map>
#include <random>
#include <sstream>

#include "minifs/filesystem.h"
#include "reference_model.h"
#include "storage_harness.h"

using namespace minifs;
using namespace minifs_test;
using E = ErrorCode;

namespace {

enum class Kind { Mkdir, Touch, Write, Append, Truncate, Rm, RmRf, Mv, Read, Ls, Stat };
constexpr Kind kAllKinds[] = {Kind::Mkdir, Kind::Touch, Kind::Write, Kind::Append, Kind::Truncate, Kind::Rm,
                              Kind::RmRf, Kind::Mv, Kind::Read, Kind::Ls, Kind::Stat};

const char* kind_name(Kind k) {
    switch (k) {
        case Kind::Mkdir: return "mkdir";    case Kind::Touch: return "touch";
        case Kind::Write: return "write";    case Kind::Append: return "append";
        case Kind::Truncate: return "truncate"; case Kind::Rm: return "rm";
        case Kind::RmRf: return "rm_rf";     case Kind::Mv: return "mv";
        case Kind::Read: return "read";      case Kind::Ls: return "ls";
        case Kind::Stat: return "stat";
    }
    return "?";
}

struct Op {
    Kind kind;
    std::string p1, p2;
    Bytes data;

    std::string str() const {
        std::ostringstream o;
        o << kind_name(kind) << " '" << p1.substr(0, 60) << (p1.size() > 60 ? "..." : "") << "'";
        if (kind == Kind::Mv) o << " -> '" << p2.substr(0, 60) << "'";
        if (kind == Kind::Write || kind == Kind::Append) o << " [" << data.size() << " bytes]";
        return o.str();
    }
    bool operator==(const Op& o) const { return kind == o.kind && p1 == o.p1 && p2 == o.p2 && data == o.data; }
};

// Deterministic generator: the same seed always yields the same sequence.
class OpGenerator {
public:
    explicit OpGenerator(uint64_t seed) : rng_(seed) {}

    Op next() {
        Op op;
        const unsigned r = pick(100);
        if (r < 18) op.kind = Kind::Mkdir;
        else if (r < 32) op.kind = Kind::Touch;
        else if (r < 46) op.kind = Kind::Write;
        else if (r < 54) op.kind = Kind::Append;
        else if (r < 58) op.kind = Kind::Truncate;
        else if (r < 66) op.kind = Kind::Rm;
        else if (r < 70) op.kind = Kind::RmRf;
        else if (r < 84) op.kind = Kind::Mv;
        else if (r < 92) op.kind = Kind::Read;
        else if (r < 97) op.kind = Kind::Ls;
        else op.kind = Kind::Stat;

        op.p1 = path(op.kind == Kind::Mkdir || op.kind == Kind::Touch);
        if (op.kind == Kind::Mv) op.p2 = path(true);
        if (op.kind == Kind::Write || op.kind == Kind::Append) op.data = payload();
        return op;
    }

private:
    unsigned pick(unsigned n) { return static_cast<unsigned>(rng_() % n); }

    std::string path(bool deep_bias) {
        static const char* names[] = {"a", "b", "c", "d", "e"};
        const unsigned roll = pick(200);
        if (roll == 0) return "";                                  // invalid
        if (roll == 1) return std::string(5000, 'x');              // path too long
        if (roll == 2) return "/" + std::string(300, 'n');         // name too long
        if (roll == 3) return std::string("/a\0b", 4);             // embedded NUL

        const unsigned depth = deep_bias ? 1 + pick(4) : pick(5);  // 0 means "/"
        std::string p;
        for (unsigned i = 0; i < depth; ++i) {
            if (pick(14) == 0) p += pick(2) ? "/./" : "/../";      // dot components
            p += "/";
            if (pick(25) == 0) p += "/";                           // repeated slash
            p += names[pick(5)];
        }
        if (p.empty()) p = "/";
        if (pick(15) == 0) p += "/";                               // trailing slash
        if (pick(40) == 0 && p.size() > 1) p = p.substr(1);        // relative form
        return p;
    }

    Bytes payload() {
        const unsigned size_class = pick(100);
        size_t n;
        if (size_class < 70) n = pick(21);
        else if (size_class < 97) n = 21 + pick(280);
        else n = 60000 + pick(80000);                              // crosses 64 KiB chunk boundaries
        Bytes b(n);
        const bool sparse = pick(4) == 0;                          // runs of zero bytes
        for (auto& x : b) x = sparse && pick(3) ? 0 : static_cast<uint8_t>(rng_());
        return b;
    }

    std::mt19937_64 rng_;
};

std::string dump_real(const Filesystem& fs) {
    const InodeTable& t = fs.inode_table();
    std::ostringstream out;
    struct Walker {
        const InodeTable& t;
        std::ostringstream& out;
        void go(InodeNumber ino, const std::string& path) {
            const Inode& n = *t.get(ino);
            const bool dir = n.metadata.type == InodeType::Directory;
            out << (path.empty() ? "/" : path) << (dir ? " d " : " f ");
            if (dir) {
                out << n.children.size();
            } else {
                out << n.content.size() << ' ';
                for (uint8_t b : n.content.to_vector()) out << std::hex << int(b) << std::dec << ',';
            }
            out << '\n';
            std::map<std::string, InodeNumber> sorted(n.children.begin(), n.children.end());
            for (const auto& kv : sorted) go(kv.second, path + "/" + kv.first);
        }
    } w{t, out};
    w.go(INODE_ROOT, "");
    return out.str();
}

struct Tally {
    std::map<Kind, int> by_kind;
    std::map<E, int> by_error;
};

// Applies one op to both sides; returns an empty string when they agree.
std::string step(Filesystem& fs, ModelFs& model, const Op& op, Tally* tally) {
    E real = E::OK, want = E::OK;
    auto code = [](const Result<void>& r) { return r.is_ok() ? E::OK : r.error(); };
    switch (op.kind) {
        case Kind::Mkdir:    real = code(fs.mkdir(op.p1));             want = model.mkdir(op.p1); break;
        case Kind::Touch:    real = code(fs.touch(op.p1));             want = model.touch(op.p1); break;
        case Kind::Write:    real = code(fs.write_file(op.p1, op.data)); want = model.write(op.p1, op.data); break;
        case Kind::Append:   real = code(fs.append_file(op.p1, op.data)); want = model.append(op.p1, op.data); break;
        case Kind::Truncate: real = code(fs.truncate_file(op.p1));    want = model.truncate(op.p1); break;
        case Kind::Rm:       real = code(fs.rm(op.p1));                want = model.rm(op.p1); break;
        case Kind::RmRf:     real = code(fs.rm_rf(op.p1));             want = model.rm_rf(op.p1); break;
        case Kind::Mv:       real = code(fs.mv(op.p1, op.p2));         want = model.mv(op.p1, op.p2); break;
        case Kind::Read: {
            auto r = fs.read_file(op.p1);
            Bytes expect;
            want = model.read(op.p1, &expect);
            real = r.is_ok() ? E::OK : r.error();
            if (real == E::OK && want == E::OK && r.value() != expect) return "read returned different bytes";
            break;
        }
        case Kind::Ls: {
            auto r = fs.ls(op.p1);
            std::vector<std::string> expect;
            want = model.ls(op.p1, &expect);
            real = r.is_ok() ? E::OK : r.error();
            if (real == E::OK && want == E::OK) {
                std::vector<std::string> got;
                for (const auto& e : r.value()) got.push_back(e.name);
                if (got != expect) return "ls returned a different listing";
            }
            break;
        }
        case Kind::Stat: {
            auto r = fs.stat(op.p1);
            bool is_dir = false;
            uint64_t size = 0;
            want = model.stat(op.p1, &is_dir, &size);
            real = r.is_ok() ? E::OK : r.error();
            if (real == E::OK && want == E::OK) {
                if ((r.value().type == InodeType::Directory) != is_dir) return "stat reported a different type";
                if (r.value().size != size) return "stat reported a different size";
            }
            break;
        }
    }
    if (tally) { tally->by_kind[op.kind]++; tally->by_error[real]++; }
    if (real != want) {
        return std::string("result differs: real=") + error_to_string(real) + " model=" + error_to_string(want);
    }
    return "";
}

// Compares the complete state of both sides.
std::string compare_state(const Filesystem& fs, const ModelFs& model) {
    if (fs.total_size() != model.total_bytes()) {
        return "byte accounting differs: real=" + std::to_string(fs.total_size()) +
               " model=" + std::to_string(model.total_bytes());
    }
    if (fs.inode_table().count() != model.node_count()) {
        return "inode count differs (leak or lost entry): real=" + std::to_string(fs.inode_table().count()) +
               " model=" + std::to_string(model.node_count());
    }
    if (dump_real(fs) != model.dump()) return "tree contents differ";
    return "";
}

// Runs `ops` operations from `seed`; returns the number executed (or stops at the first mismatch).
void run_differential(uint64_t seed, int ops, int full_check_every, Tally* tally = nullptr) {
    Filesystem fs;
    ModelFs model;
    OpGenerator gen(seed);
    for (int i = 0; i < ops; ++i) {
        Op op = gen.next();
        std::string diff = step(fs, model, op, tally);
        if (diff.empty() && (i % full_check_every == 0 || i == ops - 1)) diff = compare_state(fs, model);
        if (!diff.empty()) {
            ADD_FAILURE() << "seed=" << seed << " op #" << i << " [" << op.str() << "]: " << diff
                          << "\n(re-run with this seed to reproduce)";
            return;
        }
    }
}

}  // namespace

// --- Sanity checks of the model itself (it is only an oracle if it is right) ---

TEST(ModelSelfCheck, BasicSemantics) {
    ModelFs m;
    EXPECT_EQ(m.mkdir("/a"), E::OK);
    EXPECT_EQ(m.mkdir("/a"), E::ERR_ALREADY_EXISTS);
    EXPECT_EQ(m.mkdir("/x/y"), E::ERR_NOT_FOUND);
    EXPECT_EQ(m.touch("/a/f"), E::OK);
    EXPECT_EQ(m.mkdir("/a/f/g"), E::ERR_NOT_A_DIRECTORY);
    EXPECT_EQ(m.rm("/a"), E::ERR_NOT_EMPTY);
    EXPECT_EQ(m.rm("/"), E::ERR_ROOT_PROTECTED);
    EXPECT_EQ(m.write("/a", {1}), E::ERR_IS_A_DIRECTORY);
    EXPECT_EQ(m.write("/a/f", {1, 2, 3}), E::OK);
    EXPECT_EQ(m.mv("/a", "/a/b"), E::ERR_INVALID_PATH);
    EXPECT_EQ(m.mv("/a/f", "/g"), E::OK);
    EXPECT_EQ(m.total_bytes(), 3u);
    EXPECT_EQ(m.rm_rf("/a"), E::OK);
    EXPECT_EQ(m.node_count(), 2u);   // root + /g
    EXPECT_EQ(m.mkdir(""), E::ERR_INVALID_PATH);
    EXPECT_EQ(m.mkdir("/" + std::string(256, 'n')), E::ERR_NAME_TOO_LONG);
}

// --- Differential tests ---

TEST(ModelTest, RandomOps1000) { run_differential(1, 1000, 1); }

TEST(ModelTest, RandomOps10000) { run_differential(2, 10000, 25); }

TEST(ModelTest, ManySeeds) {
    for (uint64_t seed = 100; seed < 140; ++seed) {
        run_differential(seed, 600, 10);
        if (::testing::Test::HasFailure()) return;
    }
}

TEST(ModelTest, ReproducibleWithSeed) {
    auto sequence = [](uint64_t seed) {
        OpGenerator g(seed);
        std::vector<Op> ops;
        for (int i = 0; i < 500; ++i) ops.push_back(g.next());
        return ops;
    };
    EXPECT_TRUE(sequence(42) == sequence(42));
    EXPECT_FALSE(sequence(42) == sequence(43));
    // And the whole differential run is reproducible: same final tree both times.
    auto final_state = [](uint64_t seed) {
        Filesystem fs;
        ModelFs model;
        OpGenerator g(seed);
        for (int i = 0; i < 500; ++i) step(fs, model, g.next(), nullptr);
        return dump_real(fs);
    };
    EXPECT_EQ(final_state(7), final_state(7));
}

TEST(ModelTest, IncludesAllOperations) {
    Tally tally;
    run_differential(3, 10000, 100, &tally);
    for (Kind k : kAllKinds) EXPECT_GT(tally.by_kind[k], 50) << kind_name(k) << " is under-exercised";
    // The error paths are where bugs hide: each must actually have been hit, and
    // each of them agreed with the model (run_differential would have failed).
    for (E e : {E::OK, E::ERR_NOT_FOUND, E::ERR_ALREADY_EXISTS, E::ERR_NOT_A_DIRECTORY, E::ERR_IS_A_DIRECTORY,
                E::ERR_NOT_EMPTY, E::ERR_INVALID_PATH, E::ERR_ROOT_PROTECTED, E::ERR_NAME_TOO_LONG,
                E::ERR_PATH_TOO_LONG}) {
        EXPECT_GT(tally.by_error[e], 0) << "never produced " << error_to_string(e);
    }
}

// The same random workload through the durable write path, with periodic restarts
// and checkpoints: what survives recovery must equal the model, exactly.
TEST(ModelTest, PersistentRandomOpsWithRestarts) {
    for (uint64_t seed : {uint64_t{11}, uint64_t{12}, uint64_t{13}}) {
        TempDir dir;
        PosixIoEnv io(SyncMode::None);
        auto opened = open_live(io, config_for(dir.path(), 23));    // checkpoint every 23 mutations
        ASSERT_TRUE(opened.is_ok());
        Live live = opened.take_value();
        ModelFs model;
        OpGenerator gen(seed);
        int restarts = 0;
        for (int i = 0; i < 2500; ++i) {
            Op op = gen.next();
            // Mutations go through execute_mutation (WAL first); reads straight to the filesystem.
            E real = E::OK, want = E::OK;
            Request req;
            bool mutation = true;
            switch (op.kind) {
                case Kind::Mkdir: req = MkdirRequest{op.p1}; want = model.mkdir(op.p1); break;
                case Kind::Touch: req = TouchRequest{op.p1}; want = model.touch(op.p1); break;
                case Kind::Write: req = WriteRequest{op.p1, op.data}; want = model.write(op.p1, op.data); break;
                case Kind::Append: req = AppendRequest{op.p1, op.data}; want = model.append(op.p1, op.data); break;
                case Kind::Truncate: req = TruncateRequest{op.p1}; want = model.truncate(op.p1); break;
                case Kind::Rm: req = RmRequest{op.p1}; want = model.rm(op.p1); break;
                case Kind::RmRf: req = RmRfRequest{op.p1}; want = model.rm_rf(op.p1); break;
                case Kind::Mv: req = MvRequest{op.p1, op.p2}; want = model.mv(op.p1, op.p2); break;
                default: mutation = false; break;
            }
            if (!mutation) continue;
            auto r = live.run(req);
            real = r.is_ok() ? E::OK : r.error();
            ASSERT_EQ(real, want) << "seed=" << seed << " op #" << i << " [" << op.str() << "]";

            if (i % 97 == 96) {                                       // "restart the server"
                live.engine->close();
                auto again = open_live(io, config_for(dir.path(), 23));
                ASSERT_TRUE(again.is_ok()) << "seed=" << seed << " restart at op #" << i;
                live = again.take_value();
                ++restarts;
                std::string diff = compare_state(live.fs, model);
                ASSERT_EQ(diff, "") << "seed=" << seed << " after restart at op #" << i;
            }
        }
        EXPECT_GE(restarts, 20);
        EXPECT_EQ(compare_state(live.fs, model), "") << "seed=" << seed;
    }
}
