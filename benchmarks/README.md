# MiniFS benchmarks

Recorded results live in [`results/`](results/) as a pair of files per run:

- `<timestamp>_<host>.json` - the raw data: every individual run, the environment, git commit.
- `<timestamp>_<host>.md`   - the same data rendered as tables (generated, never edited by hand).

**Nothing in this repository states a performance figure that did not come out of one of those
files.** If you want numbers for your machine, produce them:

```sh
make bench   # builds an optimised binary (build-release/) and runs the whole matrix, 3 repeats each
python3 scripts/run_benchmarks.py --binary build-release/bench --repeats 5
```

## What is measured

| Group | Workloads | What it exercises |
|---|---|---|
| Direct | `fs_create`, `fs_read_random`, `fs_mixed` | The in-memory filesystem core alone: no sockets, no disk |
| Protocol | `srv_create`, `srv_read_random`, `srv_mixed` | A real server and client over a Unix socket; latency is the client-observed round trip |
| Transport | `srv_read_random`, `srv_read_tcp`, `srv_read_tls` | The same random-read workload over a Unix socket, plain TCP and mutual TLS (loopback) |
| Durable | `srv_create_durable/{none,fsync,full}` | A persistent server (WAL append + sync on every mutation, checkpoint every 1000) at three sync levels |
| Concurrency | `srv_concurrent_read/N`, `srv_concurrent_create/N` | N clients (1, 2, 4, 8), each with its own connection, started together |
| Recovery | `recovery_wal`, `recovery_snapshot`, `recovery_snapshot_plus_wal` | Time for `StorageEngine::open()` to restore a data directory |

## Method

- Every workload runs in **its own process**, so peak memory (RSS) is that workload's alone,
  and is repeated several times; figures are the **median** with the min-max spread shown.
- **Warm-up** operations run first and are excluded from the figures.
- **Timing** uses a monotonic clock around each operation. The clock's resolution and the cost
  of reading it are measured on the machine and recorded; sub-microsecond latencies are close
  to that floor, so for the in-memory workloads trust the throughput column more than the
  percentiles.
- Latency percentiles are **nearest-rank** over every individual operation (no sampling).
- **Every workload verifies itself** after the timed section, independently of the code under
  test where possible:
  - reads are compared byte for byte with the data that was written;
  - the server's own statistics (`stats` request) are compared with what the client sent
    (mutation counts, inode counts, error counts);
  - durable runs are restarted from disk and the recovered filesystem is compared with what
    was acknowledged;
  - recovery runs check inode count, byte count, snapshot sequence and the number of replayed
    log records.
  A run that has any error or fails verification is **invalid**: it is listed under "INVALID
  RUNS", excluded from every figure, and makes the script exit non-zero. Invalid runs are never
  averaged in.
- The binary must be an optimised build; the environment table states the build type, and a
  debug build says `UNOPTIMISED` there.
- `--quick` runs tiny sizes to check the pipeline (used in CI); it never writes result files.

## Limits of these measurements

- One machine, one session. Shared or busy machines add noise; the load average before and
  after the run is recorded in the report.
- Everything is local. `srv_read_random` uses a Unix domain socket; `srv_read_tcp` and `srv_read_tls` use loopback TCP and TLS, so they show protocol and encryption overhead but not real network latency.
- Recovery runs read data that was written seconds earlier, so the OS page cache is warm.
- `--sync full` means F_FULLFSYNC on macOS and fdatasync on Linux; what that costs depends
  entirely on the storage device.
- Peak RSS covers the whole benchmark process (server + clients + harness), not the server alone.

## Reproducing and checking

```sh
make bench-build
./build-release/bench --list
./build-release/bench --workload srv_read_random --ops 50000 --files 5000   # one workload, JSON on stdout
python3 scripts/test_run_benchmarks.py                                       # tests of the aggregation/validity logic
```
