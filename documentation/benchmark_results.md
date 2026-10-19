# Benchmark results

Every number in this document was measured by the benchmark suite in this repository and comes
from the recorded run
[`benchmarks/results/20261019T035735Z_Oms-MacBook-Air.json`](../benchmarks/results/20261019T035735Z_Oms-MacBook-Air.json)
(rendered as [`.md`](../benchmarks/results/20261019T035735Z_Oms-MacBook-Air.md)), unless a section
says it comes from a one-off comparison. Each workload verifies its own results (checksums of data
read back, inode and byte counts, restart-from-disk checks); a run that fails verification is
excluded and fails the script. All 66 runs in this recording were valid. Method and caveats:
[`benchmarks/README.md`](../benchmarks/README.md). Reproduce with `make bench`.

## Environment

| | |
|---|---|
| Date (UTC) | 2026-10-19 03:57 |
| Git commit | `edc7353102ba` (clean working tree) |
| Machine | Apple M4 laptop, 10 cores, 16 GiB RAM |
| OS | macOS (Darwin 25.5.0) |
| Compiler / flags | Apple clang 21.0.0, `-O2 -DNDEBUG` |
| Repeats | 3 per workload; tables show the **median**, the spread is in brackets |
| Machine load (1-min load average) | 1.68 before, 2.55 after: a normal desktop session, not a quiet benchmark machine |

Take the figures as indicative for this machine on this day. They are not guarantees, and absolute
numbers will differ elsewhere.

## 1. The file system core alone (no sockets, no disk)

| Workload | Throughput (ops/s) | p50 | p99 |
|---|---:|---:|---:|
| `fs_create`: create files in 64 directories | 2,787,813 [2,523,420 - 2,790,503] | 0.3 us | 1.1 us |
| `fs_read_random`: read 128-byte files at random | 2,540,403 [2,480,510 - 2,602,450] | 0.2 us | 0.4 us |
| `fs_mixed`: 70% read, 15% overwrite, 10% create, 5% stat | 2,551,909 [2,543,367 - 2,564,782] | 0.2 us | 0.4 us |

Latencies this small are within a few multiples of the clock's resolution (41 ns), so use the
throughput column. The core is far faster than anything that reaches it through a socket: the
protocol, system calls and thread hand-offs dominate end to end.

## 2. Through the protocol (one client, memory-only server, Unix socket)

| Workload | Throughput (ops/s) | p50 | p95 | p99 |
|---|---:|---:|---:|---:|
| `srv_create` | 124,933 [123,278 - 125,179] | 8.2 us | 8.9 us | 10.5 us |
| `srv_read_random` | 116,509 [116,025 - 116,573] | 8.2 us | 9.0 us | 10.7 us |
| `srv_mixed` | 116,799 [115,085 - 117,384] | 8.2 us | 9.1 us | 10.6 us |

Latency is the client-observed round trip: encode, send, server decode and execute, encode, send,
client decode.

## 3. Transport comparison: Unix socket vs TCP vs TLS

The same workload (`srv_read_random`: random 128-byte file reads, one client, 50 000 reads) over
each transport. TCP and TLS run on loopback, so this isolates protocol and encryption cost; real
networks add their own latency. TLS is mutual TLS with a throw-away EC P-256 CA.

| Transport | Throughput (ops/s) | p50 | p95 | p99 | Relative p50 |
|---|---:|---:|---:|---:|---:|
| Unix domain socket (`srv_read_random`) | 116,509 | 8.2 us | 9.0 us | 10.7 us | 1.0x |
| Plain TCP, loopback (`srv_read_tcp`) | 69,144 | 14.4 us | 17.0 us | 19.7 us | 1.8x |
| TCP + mutual TLS, loopback (`srv_read_tls`) | 53,054 | 18.1 us | 20.8 us | 23.5 us | 2.2x |

TCP costs roughly 6 us more per round trip than a Unix socket (the TCP/IP stack is heavier). TLS
adds roughly 4 us more on top (record encryption and authentication, two small records per
request). For a remote deployment, network latency will dwarf both.

## 4. Durable writes (persistent server, one client, Unix socket)

Each file creation is appended to the write-ahead log and synced before it is acknowledged; a
checkpoint (snapshot) runs every 1000 mutations. After each run the harness restarts a server from
the data directory and checks that the file system matches what was acknowledged.

| Sync mode | Meaning | Throughput (ops/s) | p50 | p99 |
|---|---|---:|---:|---:|
| `none` | log written, never flushed (not crash-safe against power loss) | 110,337 [108,412 - 110,627] | 7.6 us | 12.2 us |
| `fsync` | `fsync(2)` per commit | 42,267 [42,097 - 43,461] | 22.4 us | 32.1 us |
| `full` | `F_FULLFSYNC` per commit (default; forces data to the storage hardware) | 258 [256 - 258] | 3.99 ms | 4.18 ms |

The difference between `fsync` and `full` is the point of the default: on macOS plain `fsync`
returns before the drive has flushed its cache, so only `full` survives a power cut. Its cost is
about 4 ms per commit on this machine. For comparison, a memory-only server does 124,933 creates/s
(section 2).

## 5. Concurrent clients (memory-only server, Unix socket, each client its own connection)

| Clients | Read throughput (ops/s) | Scaling | p50 | p99 | Create throughput (ops/s) | Scaling |
|---:|---:|---:|---:|---:|---:|---:|
| 1 | 116,208 | 1.00x | 8.3 us | 10.8 us | 127,669 | 1.00x |
| 2 | 201,188 | 1.73x | 9.5 us | 13.7 us | 205,104 | 1.61x |
| 4 | 195,522 | 1.68x | 16.2 us | 51.2 us | 187,390 | 1.47x |
| 8 | 128,494 | 1.11x | 60.8 us | 94.3 us | 127,007 | 0.99x |

Throughput nearly doubles from one to two clients, then falls away: with 4 and 8 clients on a
machine that is also running other software, the threads compete for the reader-writer lock and the
CPU, and scheduler hand-offs dominate. Reads and creates scale alike because one global lock guards
the file system (a simple design chosen for correctness): shared for reads, exclusive for
mutations, with each request taking only microseconds.

## 6. Startup recovery

| Scenario | State recovered | Time to open |
|---|---|---:|
| `recovery_wal`: replay the log only, no snapshot | 10 065 inodes, 1.28 MB, 20 064 records | 12.7 ms (1.58 million records/s) |
| `recovery_snapshot`: load one snapshot, empty log | 20 066 inodes, 2.56 MB | 12.2 ms |
| `recovery_snapshot_plus_wal`: snapshot plus 2 000 later records | 22 066 inodes, 2.56 MB | 12.4 ms |

Only one size was measured per scenario, so this document makes no claim about how recovery time
grows with data size. What the numbers show: a state of tens of thousands of files recovers in about
12 ms from a warm page cache (a cold disk would be slower). The default checkpoint policy
(every 1000 mutations or 60 s) keeps the log short, so recovery normally reads a snapshot plus a
short log tail.

## 7. A regression found while preparing this report

While recording the transport comparison I compared against the previous recording
(`20261018T162300Z`, commit `b35b504`, before the transport layer existed). The Unix-socket
numbers had roughly halved:

| `srv_read_random` (single `bench --workload srv_read_random` runs, 3 each) | ops/s |
|---|---:|
| Before the transport layer (commit `b61b5dc`) | 202,553 - 204,050 |
| With the transport layer, before the tweak below | 109,709 - 110,981 |
| With the transport layer and the tweak (commit `edc7353`) | 116,061 - 116,649 |

(These three rows are one-off comparison runs of the same binary on the same machine within a few
minutes, not recorded files; the recorded run is the table in section 2. The earlier recording is
kept in `benchmarks/results/` for reference.)

The likely cause (inferred from the design, not profiled) is a design trade-off, not noise: since Gate 7 every connection uses non-blocking
sockets and `poll()`, so that idle, frame and write deadlines can be enforced (slow-client
protection that a blocking `read()` cannot give). That costs extra system calls per request, and the round trip grew by
about 4 us. Trying the read before polling once a frame has started recovered
about 6%. Remaining options, not done: skip `poll()` for Unix sockets with no idle timeout by using
blocking reads with `SO_RCVTIMEO`, or read the length prefix and body with a single `recv()` into a
buffer. Absolute latency is still under 10 us per request on a Unix socket, so this was accepted.
The `fs_*` workloads (no sockets) are unchanged, as expected.

## 8. Analysis and recommendations

- **Bottleneck is the request path, not the file system.** The in-memory core does about 2.5
  million operations/s; a protocol round trip is about 8 us. Optimising directory or inode data
  structures will not change end-to-end latency.
- **The sync mode dominates write latency.** `full` is about 4 ms per commit; `fsync` about 22 us;
  `none` about 8 us. Use `full` when a power cut must not lose acknowledged data; use `fsync` where
  that risk is acceptable. (This gap is specific to macOS's `F_FULLFSYNC`; on Linux `full` uses
  `fdatasync`, and the gap was not measured here.)
- **Group commit would help `full` the most.** Today each mutation pays its own flush while holding
  the exclusive lock. Batching the flushes of concurrent writers into one should raise `full`
  throughput when several clients write at once. It is not implemented, so no speed-up figure is
  claimed.
- **Concurrency is limited by the single global lock** plus per-connection thread scheduling.
  Sharding the lock by subtree would be the next step for write-heavy multi-client workloads.
- **Prefer a Unix socket for local use, TLS for remote use.** TCP adds about 6 us over a Unix
  socket and TLS about 4 us more; both are small against typical network latency.
- **Memory** (peak RSS of the benchmark process): 58 MiB while creating 200 000 files directly,
  14 MiB for the read workloads, 5-14 MiB for protocol workloads, 31 MiB while recovering from a
  20 000-file snapshot.

## What was not measured

Cold-cache recovery, multi-machine networks, large files (the workloads use 128-byte files), more
than 8 clients, other operating systems (the Linux CI runs the benchmark pipeline at tiny sizes
only, to check that it works), and any before/after comparison for group commit (not implemented).
