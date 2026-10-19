#pragma once
#include "bench_common.h"

namespace bench {

// Direct filesystem benchmarks (no network, no persistence): bench_filesystem.cpp
BenchResult fs_create(const Params& p);
BenchResult fs_read_random(const Params& p);
BenchResult fs_mixed(const Params& p);

// End-to-end benchmarks through the wire protocol over a Unix socket: bench_server.cpp
BenchResult srv_create(const Params& p);           // memory-only server
BenchResult srv_create_durable(const Params& p);   // persistent server, p.sync durability
BenchResult srv_read_random(const Params& p);
BenchResult srv_read_tcp(const Params& p);
BenchResult srv_read_tls(const Params& p);
BenchResult srv_mixed(const Params& p);
BenchResult srv_concurrent_read(const Params& p);
BenchResult srv_concurrent_create(const Params& p);

// Startup recovery time: bench_server.cpp
BenchResult recovery_wal(const Params& p);
BenchResult recovery_snapshot(const Params& p);
BenchResult recovery_snapshot_plus_wal(const Params& p);

}  // namespace bench
