// End-to-end benchmarks through the wire protocol (MFS-068): a real Server on a Unix
// socket, real Client connections, optional on-disk persistence; plus recovery time.
// Latencies are client-observed round trips (encode, socket, server work, socket, decode).
#include <algorithm>
#include <atomic>
#include <future>
#include <map>
#include <random>
#include <thread>

#include "bench_workloads.h"
#include "minifs/mutation.h"
#include "minifs/recovery.h"
#include "minifs/storage.h"
#include "test_tls_fixture.h"
#include "test_util.h"

namespace bench {

using namespace minifs;

namespace {
constexpr uint64_t kDirs = 64;

SyncMode parse_sync(const std::string& s) {
    if (s == "full") return SyncMode::Full;
    if (s == "fsync") return SyncMode::Fsync;
    return SyncMode::None;
}

bool is_ok(const Result<Response>& r) {
    return r.is_ok() && !std::holds_alternative<ErrorResponse>(r.value());
}

// One request; true if it succeeded.
bool call_ok(Client& c, const Request& req) { return is_ok(c.call(req)); }

std::map<std::string, std::string> server_stats(Client& c) {
    std::map<std::string, std::string> m;
    auto r = c.call(StatsRequest{});
    if (r.is_ok()) {
        if (auto* s = std::get_if<StatsResponse>(&r.value())) {
            for (const auto& e : s->entries) m[e.name] = e.value;
        }
    }
    return m;
}

uint64_t stat_u64(const std::map<std::string, std::string>& m, const std::string& k) {
    auto it = m.find(k);
    return it == m.end() ? UINT64_MAX : std::stoull(it->second);
}

bool make_dirs(Client& c, const std::string& prefix, uint64_t n) {
    bool ok = true;
    for (uint64_t d = 0; d < n; ++d) ok = call_ok(c, MkdirRequest{prefix + std::to_string(d)}) && ok;
    return ok;
}

// Pre-populates `files` files through the protocol; returns the number of failed requests.
uint64_t populate(Client& c, uint64_t files, size_t bytes) {
    uint64_t errors = 0;
    if (!make_dirs(c, "/d", kDirs)) ++errors;
    for (uint64_t i = 0; i < files; ++i) {
        const std::string path = file_path(i, kDirs);
        if (!call_ok(c, TouchRequest{path})) ++errors;
        if (!call_ok(c, WriteRequest{path, payload_for(i, bytes)})) ++errors;
    }
    return errors;
}

StorageConfig storage_config(const std::string& dir, uint64_t every = 1000) {
    StorageConfig c;
    c.dir = dir;
    c.checkpoint_every_mutations = every;
    c.checkpoint_every_seconds = 0;
    return c;
}
}  // namespace

// ---------------------------------------------------------------------------

BenchResult srv_create(const Params& p) {
    BenchResult r;
    r.workload = "srv_create";
    r.description = "File creation through the protocol on a memory-only server (one client, one request at a time)";
    r.params = p;
    minifs_test::TestServer ts;
    minifs_test::Cli cli(ts);
    if (!cli.connected()) { r.verification = "could not connect"; return r; }
    if (!make_dirs(cli.c, "/d", kDirs)) { r.verification = "setup failed"; return r; }

    for (uint64_t i = 0; i < p.warmup; ++i) call_ok(cli.c, TouchRequest{file_path(i, kDirs)});
    std::vector<uint64_t> lat;
    lat.reserve(p.ops);
    const uint64_t t0 = now_ns();
    for (uint64_t i = 0; i < p.ops; ++i) {
        const Request req = TouchRequest{file_path(p.warmup + i, kDirs)};
        const uint64_t a = now_ns();
        auto res = cli.c.call(req);
        const uint64_t b = now_ns();
        lat.push_back(b - a);
        if (is_ok(res)) ++r.ops; else ++r.errors;
    }
    r.seconds = static_cast<double>(now_ns() - t0) / 1e9;
    r.latency = summarize(lat);
    r.has_latency = true;

    // Cross-check with the SERVER's own counters, not just what the client believes.
    auto st = server_stats(cli.c);
    const uint64_t expect_mut = kDirs + p.warmup + p.ops;
    r.verified = stat_u64(st, "requests_mutation") == expect_mut &&
                 stat_u64(st, "inodes") == 1 + kDirs + p.warmup + p.ops && stat_u64(st, "responses_error") == 0;
    r.verification = "server counted " + std::to_string(stat_u64(st, "requests_mutation")) + " mutations (expected " +
                     std::to_string(expect_mut) + "), " + std::to_string(stat_u64(st, "inodes")) +
                     " inodes (expected " + std::to_string(1 + kDirs + p.warmup + p.ops) + "), " +
                     std::to_string(stat_u64(st, "responses_error")) + " error responses";
    r.peak_rss_bytes = minifs::peak_rss_bytes();
    return r;
}

BenchResult srv_create_durable(const Params& p) {
    BenchResult r;
    r.workload = "srv_create_durable";
    r.description = "File creation through the protocol on a PERSISTENT server (WAL append + sync per request, "
                    "checkpoint every 1000 mutations), sync mode: " + p.sync;
    r.params = p;
    TempDir dir;
    uint64_t expected_inodes = 0;
    {
        PosixIoEnv io(parse_sync(p.sync));
        // (TestServer always uses SyncMode::None, so build the persistent server directly.)
        Server server;
        auto en = server.enable_persistence(storage_config(dir.path()), &io);
        if (en.is_err()) { r.verification = "enable_persistence failed"; return r; }
        char tmpl[] = "/tmp/mfsbXXXXXX";
        const std::string sdir = ::mkdtemp(tmpl);
        const std::string sock = sdir + "/s.sock";
        if (server.listen(sock).is_err()) { r.verification = "listen failed"; return r; }
        std::thread loop([&] { server.accept_loop(); });

        Client c;
        bool up = c.connect(sock).is_ok() && c.handshake().is_ok();
        if (up && make_dirs(c, "/d", kDirs)) {
            for (uint64_t i = 0; i < p.warmup; ++i) call_ok(c, TouchRequest{file_path(i, kDirs)});
            std::vector<uint64_t> lat;
            lat.reserve(p.ops);
            const uint64_t t0 = now_ns();
            for (uint64_t i = 0; i < p.ops; ++i) {
                const Request req = TouchRequest{file_path(p.warmup + i, kDirs)};
                const uint64_t a = now_ns();
                auto res = c.call(req);
                const uint64_t b = now_ns();
                lat.push_back(b - a);
                if (is_ok(res)) ++r.ops; else ++r.errors;
            }
            r.seconds = static_cast<double>(now_ns() - t0) / 1e9;
            r.latency = summarize(lat);
            r.has_latency = true;

            auto st = server_stats(c);
            const uint64_t muts = kDirs + p.warmup + p.ops;
            expected_inodes = 1 + muts;
            r.metrics.push_back({"checkpoints_completed", static_cast<double>(stat_u64(st, "checkpoints_completed"))});
            r.verified = stat_u64(st, "wal_last_seq") == muts && st["wal_broken"] == "false" &&
                         stat_u64(st, "responses_error") == 0;
            r.verification = "server logged " + std::to_string(stat_u64(st, "wal_last_seq")) + " WAL records (expected " +
                             std::to_string(muts) + ")";
        } else {
            r.verification = "setup failed";
        }
        c.close();
        server.shutdown();
        loop.join();
        ::unlink(sock.c_str());
        ::rmdir(sdir.c_str());
    }
    // Durability check: restart from disk and confirm every acknowledged file is there.
    if (r.verified) {
        PosixIoEnv reader(SyncMode::None);
        StorageEngine engine(reader, storage_config(dir.path()));
        auto rec = engine.open();
        const bool back = rec.is_ok() && rec.value().fs.inode_table().count() == expected_inodes;
        r.verified = back;
        r.verification += "; after a restart from disk the filesystem has " +
                          std::to_string(rec.is_ok() ? rec.value().fs.inode_table().count() : 0) +
                          " inodes (expected " + std::to_string(expected_inodes) + ")";
    }
    r.peak_rss_bytes = minifs::peak_rss_bytes();
    return r;
}

// Random reads over one transport: "unix", "tcp" or "tls" (mutual TLS with a throw-away CA).
static BenchResult read_random_over(const Params& p, const std::string& name, const std::string& transport) {
    BenchResult r;
    r.workload = name;
    r.description = "Random whole-file reads (" + std::to_string(p.data_bytes) + " bytes) through the protocol, one client, over " +
                    (transport == "unix" ? std::string("a Unix domain socket") : transport == "tcp" ? std::string("plain TCP on loopback") : std::string("TCP + mutual TLS on loopback"));
    r.params = p;
    std::unique_ptr<minifs_test::TlsFixture> pki;
    std::unique_ptr<minifs_test::TestServer> ts_owner;
    std::unique_ptr<minifs_test::Cli> cli_owner;
    if (transport == "unix") {
        ts_owner = std::make_unique<minifs_test::TestServer>();
        cli_owner = std::make_unique<minifs_test::Cli>(*ts_owner);
    } else if (transport == "tcp") {
        ts_owner = std::make_unique<minifs_test::TestServer>(std::make_unique<TcpTransport>(), "127.0.0.1:0");
        cli_owner = minifs_test::tcp_cli(*ts_owner);
    } else {
        pki = std::make_unique<minifs_test::TlsFixture>();
        ts_owner = std::make_unique<minifs_test::TestServer>(minifs_test::make_tls_transport(pki->server_config()), "127.0.0.1:0");
        cli_owner = minifs_test::tls_cli(*ts_owner, pki->client_config());
    }
    minifs_test::Cli& cli = *cli_owner;
    if (!cli.connected()) { r.verification = "could not connect"; return r; }
    r.errors += populate(cli.c, p.files, p.data_bytes);

    std::mt19937_64 rng(p.seed);
    for (uint64_t i = 0; i < p.warmup; ++i) call_ok(cli.c, ReadRequest{file_path(rng() % p.files, kDirs)});
    std::vector<uint64_t> lat;
    lat.reserve(p.ops);
    const uint64_t t0 = now_ns();
    for (uint64_t i = 0; i < p.ops; ++i) {
        const uint64_t id = rng() % p.files;
        const Request req = ReadRequest{file_path(id, kDirs)};
        const uint64_t a = now_ns();
        auto res = cli.c.call(req);
        const uint64_t b = now_ns();
        lat.push_back(b - a);
        bool good = false;
        if (res.is_ok()) {
            if (auto* rd = std::get_if<ReadResponse>(&res.value())) good = rd->data == payload_for(id, p.data_bytes);
        }
        if (good) ++r.ops; else ++r.errors;
    }
    r.seconds = static_cast<double>(now_ns() - t0) / 1e9;
    r.latency = summarize(lat);
    r.has_latency = true;
    r.verified = r.errors == 0 && r.ops == p.ops;
    r.verification = "every response held exactly the bytes written (" + std::to_string(r.ops) + " of " +
                     std::to_string(p.ops) + ")";
    r.peak_rss_bytes = minifs::peak_rss_bytes();
    return r;
}

BenchResult srv_read_random(const Params& p) { return read_random_over(p, "srv_read_random", "unix"); }
BenchResult srv_read_tcp(const Params& p) { return read_random_over(p, "srv_read_tcp", "tcp"); }
BenchResult srv_read_tls(const Params& p) { return read_random_over(p, "srv_read_tls", "tls"); }

BenchResult srv_mixed(const Params& p) {
    BenchResult r;
    r.workload = "srv_mixed";
    r.description = "Mixed workload through the protocol (70% read, 15% overwrite, 10% create, 5% stat), one client, memory-only server";
    r.params = p;
    minifs_test::TestServer ts;
    minifs_test::Cli cli(ts);
    if (!cli.connected()) { r.verification = "could not connect"; return r; }
    r.errors += populate(cli.c, p.files, p.data_bytes);

    std::mt19937_64 rng(p.seed);
    std::vector<uint64_t> version(p.files, 0);
    uint64_t next_new = p.files;
    auto content_for = [&](uint64_t id, uint64_t ver) { return payload_for(id + ver * 1000003ull, p.data_bytes); };

    std::vector<uint64_t> lat;
    lat.reserve(p.ops);
    auto one = [&](bool timed) {
        const unsigned roll = static_cast<unsigned>(rng() % 100);
        Request req;
        uint64_t id = 0;
        if (roll < 70) { id = rng() % p.files; req = ReadRequest{file_path(id, kDirs)}; }
        else if (roll < 85) { id = rng() % p.files; ++version[id]; req = WriteRequest{file_path(id, kDirs), content_for(id, version[id])}; }
        else if (roll < 95) { req = TouchRequest{file_path(next_new++, kDirs)}; }
        else { id = rng() % p.files; req = StatRequest{file_path(id, kDirs)}; }
        const uint64_t a = timed ? now_ns() : 0;
        auto res = cli.c.call(req);
        const uint64_t b = timed ? now_ns() : 0;
        if (timed) lat.push_back(b - a);
        if (!is_ok(res)) return false;
        if (roll < 70) {
            auto* rd = std::get_if<ReadResponse>(&res.value());
            return rd && rd->data == content_for(id, version[id]);
        }
        return true;
    };
    for (uint64_t i = 0; i < p.warmup; ++i) one(false);
    const uint64_t t0 = now_ns();
    for (uint64_t i = 0; i < p.ops; ++i) {
        if (one(true)) ++r.ops; else ++r.errors;
    }
    r.seconds = static_cast<double>(now_ns() - t0) / 1e9;
    r.latency = summarize(lat);
    r.has_latency = true;

    uint64_t bad = 0;
    for (uint64_t id = 0; id < p.files; ++id) {
        auto res = cli.c.call(ReadRequest{file_path(id, kDirs)});
        auto* rd = res.is_ok() ? std::get_if<ReadResponse>(&res.value()) : nullptr;
        if (!rd || rd->data != content_for(id, version[id])) ++bad;
    }
    auto st = server_stats(cli.c);
    r.verified = bad == 0 && stat_u64(st, "inodes") == 1 + kDirs + next_new && stat_u64(st, "responses_error") == 0;
    r.verification = "all " + std::to_string(p.files) + " files hold their last-written content (" + std::to_string(bad) +
                     " wrong); server reports " + std::to_string(stat_u64(st, "inodes")) + " inodes (expected " +
                     std::to_string(1 + kDirs + next_new) + ") and " + std::to_string(stat_u64(st, "responses_error")) +
                     " error responses";
    r.peak_rss_bytes = minifs::peak_rss_bytes();
    return r;
}

namespace {
struct ClientRun {
    std::vector<uint64_t> lat;
    uint64_t ok = 0, bad = 0;
};

// Runs `fn(client_index, client, run)` on p.clients threads, each with its own connection,
// released together; returns the wall time from release to the last thread finishing.
template <typename Fn>
double run_clients(minifs_test::TestServer& ts, const Params& p, std::vector<ClientRun>& runs, Fn fn) {
    runs.assign(p.clients, ClientRun{});
    std::vector<std::unique_ptr<minifs_test::Cli>> clients;
    for (uint64_t i = 0; i < p.clients; ++i) clients.push_back(std::make_unique<minifs_test::Cli>(ts));
    for (auto& c : clients) if (!c->connected()) return -1;

    std::promise<void> go;
    std::shared_future<void> gate = go.get_future().share();
    std::atomic<uint64_t> ready{0};
    std::vector<std::thread> threads;
    for (uint64_t i = 0; i < p.clients; ++i) {
        threads.emplace_back([&, i] {
            ++ready;
            gate.wait();
            fn(i, clients[i]->c, runs[i]);
        });
    }
    while (ready.load() < p.clients) std::this_thread::yield();
    const uint64_t t0 = now_ns();
    go.set_value();
    for (auto& t : threads) t.join();
    return static_cast<double>(now_ns() - t0) / 1e9;
}

BenchResult finish_concurrent(BenchResult r, const std::vector<ClientRun>& runs, double seconds) {
    std::vector<uint64_t> all;
    for (const auto& cr : runs) {
        r.ops += cr.ok;
        r.errors += cr.bad;
        all.insert(all.end(), cr.lat.begin(), cr.lat.end());
    }
    r.seconds = seconds;
    r.latency = summarize(all);
    r.has_latency = true;
    return r;
}
}  // namespace

BenchResult srv_concurrent_read(const Params& p) {
    BenchResult r;
    r.workload = "srv_concurrent_read";
    r.description = "Random reads from " + std::to_string(p.clients) + " concurrent clients (each with its own connection), memory-only server";
    r.params = p;
    minifs_test::TestServer ts;
    {
        minifs_test::Cli setup(ts);
        if (!setup.connected()) { r.verification = "could not connect"; return r; }
        r.errors += populate(setup.c, p.files, p.data_bytes);
    }
    std::vector<ClientRun> runs;
    const double secs = run_clients(ts, p, runs, [&](uint64_t idx, Client& c, ClientRun& cr) {
        std::mt19937_64 rng(p.seed * 1000 + idx);
        cr.lat.reserve(p.ops);
        for (uint64_t i = 0; i < p.ops; ++i) {
            const uint64_t id = rng() % p.files;
            const Request req = ReadRequest{file_path(id, kDirs)};
            const uint64_t a = now_ns();
            auto res = c.call(req);
            const uint64_t b = now_ns();
            cr.lat.push_back(b - a);
            auto* rd = res.is_ok() ? std::get_if<ReadResponse>(&res.value()) : nullptr;
            if (rd && rd->data == payload_for(id, p.data_bytes)) ++cr.ok; else ++cr.bad;
        }
    });
    if (secs < 0) { r.verification = "could not connect all clients"; return r; }
    r = finish_concurrent(r, runs, secs);
    r.verified = r.errors == 0 && r.ops == p.clients * p.ops;
    r.verification = "every one of the " + std::to_string(r.ops) + " reads (" + std::to_string(p.clients) + " clients x " +
                     std::to_string(p.ops) + ") returned exactly the bytes written";
    r.peak_rss_bytes = minifs::peak_rss_bytes();
    return r;
}

BenchResult srv_concurrent_create(const Params& p) {
    BenchResult r;
    r.workload = "srv_concurrent_create";
    r.description = "File creation from " + std::to_string(p.clients) + " concurrent clients (one directory each), memory-only server";
    r.params = p;
    minifs_test::TestServer ts;
    {
        minifs_test::Cli setup(ts);
        if (!setup.connected()) { r.verification = "could not connect"; return r; }
        for (uint64_t c = 0; c < p.clients; ++c) call_ok(setup.c, MkdirRequest{"/c" + std::to_string(c)});
    }
    std::vector<ClientRun> runs;
    const double secs = run_clients(ts, p, runs, [&](uint64_t idx, Client& c, ClientRun& cr) {
        cr.lat.reserve(p.ops);
        for (uint64_t i = 0; i < p.ops; ++i) {
            const Request req = TouchRequest{"/c" + std::to_string(idx) + "/f" + std::to_string(i)};
            const uint64_t a = now_ns();
            auto res = c.call(req);
            const uint64_t b = now_ns();
            cr.lat.push_back(b - a);
            if (is_ok(res)) ++cr.ok; else ++cr.bad;
        }
    });
    if (secs < 0) { r.verification = "could not connect all clients"; return r; }
    r = finish_concurrent(r, runs, secs);
    minifs_test::Cli check(ts);
    auto st = server_stats(check.c);
    const uint64_t expected = 1 + p.clients + p.clients * p.ops;
    r.verified = r.errors == 0 && stat_u64(st, "inodes") == expected;
    r.verification = "server reports " + std::to_string(stat_u64(st, "inodes")) + " inodes (expected " +
                     std::to_string(expected) + ")";
    r.peak_rss_bytes = minifs::peak_rss_bytes();
    return r;
}

// ---------------------------------------------------------------------------
// Recovery

namespace {
// Builds a store with `files` files (touch + write each = 2 WAL records per file).
// If checkpoint_at_end, finishes with a checkpoint (and a second tiny one so old log segments go).
bool build_store(const std::string& dir, uint64_t files, size_t bytes, bool checkpoint_at_end, uint64_t* records) {
    PosixIoEnv io(SyncMode::None);
    StorageEngine engine(io, storage_config(dir, 0));   // no automatic checkpoints
    auto st = engine.open();
    if (st.is_err()) return false;
    Filesystem fs = std::move(st.value().fs);
    for (uint64_t d = 0; d < kDirs; ++d) {
        if (execute_mutation(fs, &engine, MkdirRequest{"/d" + std::to_string(d)}, INODE_ROOT).is_err()) return false;
    }
    for (uint64_t i = 0; i < files; ++i) {
        const std::string path = file_path(i, kDirs);
        if (execute_mutation(fs, &engine, TouchRequest{path}, INODE_ROOT).is_err()) return false;
        if (execute_mutation(fs, &engine, WriteRequest{path, payload_for(i, bytes)}, INODE_ROOT).is_err()) return false;
    }
    if (checkpoint_at_end) {
        if (engine.checkpoint(fs).is_err()) return false;
        if (execute_mutation(fs, &engine, TouchRequest{"/after_snapshot"}, INODE_ROOT).is_err()) return false;
        if (engine.checkpoint(fs).is_err()) return false;   // second snapshot: obsolete log segments are deleted
    }
    *records = engine.last_seq();
    return engine.close().is_ok();
}

BenchResult time_open(const Params& p, BenchResult r, uint64_t records_total, uint64_t extra_wal_records, const std::string& dir,
                 uint64_t expected_inodes, uint64_t expected_bytes, uint64_t expected_snapshot_seq, uint64_t expected_replayed) {
    PosixIoEnv io(SyncMode::None);
    StorageEngine engine(io, storage_config(dir, 0));
    const uint64_t t0 = now_ns();
    auto st = engine.open();
    r.seconds = static_cast<double>(now_ns() - t0) / 1e9;
    r.ops = 1;
    if (st.is_err()) { r.errors = 1; r.verification = "recovery failed"; return r; }
    const RecoveryReport& rep = st.value().report;
    const Filesystem& fs = st.value().fs;
    r.verified = fs.inode_table().count() == expected_inodes && fs.total_size() == expected_bytes &&
                 rep.snapshot_seq == expected_snapshot_seq && rep.records_replayed == expected_replayed &&
                 rep.last_seq == records_total + extra_wal_records * 0;
    r.verification = "recovered " + std::to_string(fs.inode_table().count()) + " inodes (expected " +
                     std::to_string(expected_inodes) + "), " + std::to_string(fs.total_size()) + " file bytes (expected " +
                     std::to_string(expected_bytes) + "), snapshot seq " + std::to_string(rep.snapshot_seq) +
                     " (expected " + std::to_string(expected_snapshot_seq) + "), " + std::to_string(rep.records_replayed) +
                     " log records replayed (expected " + std::to_string(expected_replayed) + ")";
    r.metrics.push_back({"open_ms", r.seconds * 1000.0});
    r.metrics.push_back({"log_records_replayed", static_cast<double>(rep.records_replayed)});
    r.metrics.push_back({"log_records_skipped", static_cast<double>(rep.records_skipped)});
    r.metrics.push_back({"snapshot_seq", static_cast<double>(rep.snapshot_seq)});
    r.metrics.push_back({"inodes_recovered", static_cast<double>(fs.inode_table().count())});
    r.metrics.push_back({"file_bytes_recovered", static_cast<double>(fs.total_size())});
    if (rep.records_replayed > 0 && r.seconds > 0) {
        r.metrics.push_back({"replay_records_per_sec", static_cast<double>(rep.records_replayed) / r.seconds});
    }
    r.notes.push_back({"cache", "warm: the data was just written, so the OS page cache holds it (no root to drop caches)"});
    r.peak_rss_bytes = minifs::peak_rss_bytes();
    (void)p;
    return r;
}
}  // namespace

BenchResult recovery_wal(const Params& p) {
    BenchResult r;
    r.workload = "recovery_wal";
    r.description = "Startup recovery by replaying a write-ahead log only (no snapshot): " + std::to_string(p.files) +
                    " files = " + std::to_string(kDirs + 2 * p.files) + " log records";
    r.params = p;
    TempDir dir;
    uint64_t records = 0;
    if (!build_store(dir.path(), p.files, p.data_bytes, false, &records)) { r.verification = "building the data set failed"; return r; }
    return time_open(p, r, records, 0, dir.path(), 1 + kDirs + p.files, p.files * p.data_bytes, 0, records);
}

BenchResult recovery_snapshot(const Params& p) {
    BenchResult r;
    r.workload = "recovery_snapshot";
    r.description = "Startup recovery from a snapshot of " + std::to_string(p.files) + " files, with an empty log";
    r.params = p;
    TempDir dir;
    uint64_t records = 0;
    if (!build_store(dir.path(), p.files, p.data_bytes, true, &records)) { r.verification = "building the data set failed"; return r; }
    return time_open(p, r, records, 0, dir.path(), 1 + kDirs + p.files + 1, p.files * p.data_bytes, records, 0);
}

BenchResult recovery_snapshot_plus_wal(const Params& p) {
    BenchResult r;
    r.workload = "recovery_snapshot_plus_wal";
    r.description = "Startup recovery from a snapshot of " + std::to_string(p.files) + " files plus " +
                    std::to_string(p.ops) + " log records written after it";
    r.params = p;
    TempDir dir;
    uint64_t snap_records = 0;
    if (!build_store(dir.path(), p.files, p.data_bytes, true, &snap_records)) { r.verification = "building the data set failed"; return r; }
    {   // extra mutations after the snapshot, left only in the log
        PosixIoEnv io(SyncMode::None);
        StorageEngine engine(io, storage_config(dir.path(), 0));
        auto st = engine.open();
        if (st.is_err()) { r.verification = "reopening failed"; return r; }
        Filesystem fs = std::move(st.value().fs);
        for (uint64_t i = 0; i < p.ops; ++i) {
            if (execute_mutation(fs, &engine, TouchRequest{"/extra" + std::to_string(i)}, INODE_ROOT).is_err()) {
                r.verification = "writing the log tail failed";
                return r;
            }
        }
        engine.close();
    }
    return time_open(p, r, snap_records + p.ops, 0, dir.path(), 1 + kDirs + p.files + 1 + p.ops, p.files * p.data_bytes,
                     snap_records, p.ops);
}

}  // namespace bench
