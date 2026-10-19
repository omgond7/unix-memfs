# Test report

All results below come from runs of the code at commit `edc7353` (plus the documentation files that
were added afterwards) on 2026-10-19. Nothing here is estimated unless it is labelled so.

## Summary

| Check | macOS (Apple clang 21, arm64) | Linux (Ubuntu 24.04, g++ 13.3) |
|---|---|---|
| `make test` (unit + integration) | **698 passed**, 0 failed | **698 passed**, 0 failed |
| `make asan` (AddressSanitizer) | 698 passed, no reports | 698 passed, no reports |
| `make ubsan` (UndefinedBehaviorSanitizer) | 698 passed, no reports | 698 passed, no reports |
| `make tsan` (ThreadSanitizer) | 698 passed, no reports | 698 passed, no reports |
| `make lint` (no high-level file I/O in server/common code) | passed | passed |
| `make crash-test` (real `kill -9` / restart) | 26 checks passed | 26 checks passed |
| `make remote-test` (real binaries over TLS / TCP) | 15 checks passed | 15 checks passed |
| `python3 scripts/test_run_benchmarks.py` | 16 tests passed | (runs in CI) |
| Demonstration scripts (`demo_local`, `demo_crash_recovery`, `demo_remote_tls`) | all exit 0 | (run in CI) |

Linux runs were made in an Ubuntu 24.04 container with the same compilers as the CI image. CI
(`.github/workflows/ci.yml`) repeats these checks on `ubuntu-latest` and `macos-latest` for every
push, plus a 60-second libFuzzer run on Linux.

## Test inventory

698 tests (Google Test), 500 in `tests/unit/` and 198 in `tests/integration/`.

| Area | Tests | Files |
|---|---:|---|
| Path parsing and resolution | 48 | `test_path.cpp`, `test_path_resolution.cpp` |
| File system core (directories, files, mv, limits, timestamps, inode table, buffers, error codes) | 177 | `test_commands.cpp`, `test_filesystem_dirs.cpp`, `test_file_content.cpp`, `test_mv.cpp`, `test_limits.cpp`, `test_inode.cpp`, `test_chunked_buffer.cpp`, `test_error_codes.cpp`, `test_timestamps.cpp` |
| Protocol and shell (encoding, golden fixtures, tokeniser, fuzz smoke) | 79 | `test_protocol.cpp`, `test_golden_protocol.cpp`, `test_shell.cpp`, `test_fuzz_smoke.cpp` |
| Sessions and statistics | 19 | `test_session.cpp`, `test_stats.cpp` |
| Storage (WAL, snapshots, recovery, checkpoints) | 87 | `test_wal.cpp`, `test_snapshot.cpp`, `test_recovery.cpp`, `test_storage.cpp` |
| Crash and fault injection, I/O layer | 58 | `test_crash_recovery.cpp`, `test_disk_failures.cpp`, `test_fault_io.cpp`, `test_io_env.cpp`, `test_io_helpers.cpp` |
| Differential model test, logging, benchmark tooling, example | 32 | `test_model.cpp`, `test_log.cpp`, `test_bench.cpp`, `test_example.cpp` |
| Client/server and dispatch | 62 | `test_client_server.cpp`, `test_dispatch.cpp`, `test_server_connect.cpp`, `test_server_stats.cpp`, `test_server_storage.cpp` |
| Concurrency (many clients, shared lock, session cwd, cwd deletion, cleanup) | 45 | `test_concurrent.cpp`, `test_multi_client.cpp`, `test_shared_mutex.cpp`, `test_session_cwd.cpp`, `test_cwd_deletion.cpp`, `test_connection_cleanup.cpp` |
| Transports (framing and timeouts, TCP, TLS) | 44 | `test_transport.cpp`, `test_tcp_transport.cpp`, `test_tls_transport.cpp` |
| Security (mutual TLS, TLS negative tests, connection limits) | 39 | `test_mtls.cpp`, `test_tls_negative.cpp`, `test_connection_limits.cpp` |
| Remote end to end (authenticated clients, all commands) | 8 | `test_remote_integration.cpp` |

(Counts are tests per file, taken from `build/test_runner --gtest_list_tests`; the rows add up to the
total.)

Beyond the unit test binary:

| Kind | Where | What |
|---|---|---|
| Real-process crash tests | `scripts/test_crash_recovery.sh` | `kill -9` the actual `fsserver` at several moments, restart, check every acknowledged operation with the actual `fsclient` (26 checks) |
| Real-process network tests | `scripts/test_remote.sh` | `gen_certs.sh`, `fsserver --transport tls`, mTLS clients, five refusal cases, bad certificate configuration at start-up, plain TCP (15 checks) |
| Fuzzing | `tests/fuzz/` | libFuzzer target for the protocol, WAL and snapshot decoders (`make fuzz`, 60 s in CI); the same target runs deterministically over a seeded corpus inside `make test` (`FuzzSmoke`) |
| Differential model test | `tests/unit/test_model.cpp` | random command sequences run against the real file system and a simple reference model; results must agree |
| Benchmarks as tests | `tests/unit/test_bench.cpp`, CI `benchmark-smoke` | every workload runs at tiny size and verifies its own result |
| Demonstrations | `scripts/demo_*.sh` | executed in CI; they must exit 0 |

## Notable behaviours the tests prove

- **Durability**: a crash at every I/O step of a workload recovers to a committed prefix
  (`CrashSweep`); torn tails are repaired, other corruption stops start-up; failed writes and a
  full disk never corrupt memory or lose acknowledged data.
- **Concurrency**: readers run in parallel while writers exclude them; independent working
  directories; deleting another client's cwd yields `ERR_CWD_DELETED` and `cd /` recovers; a
  vanished client or one dying mid-handshake does not disturb others.
- **Wire encryption**: a recording proxy shows a secret written by a client never appears on the
  wire with TLS, and does appear with plain TCP (the control that makes the first result meaningful).
- **Authentication**: valid client certificates work; none, self-signed, expired, not-yet-valid,
  from another CA, wrong key usage, TLS 1.0/1.1, plaintext, HTTP, malformed handshakes, oversized
  TLS records and stalled handshakes are all refused, and the file system is untouched
  (`ProtocolFramesSentBeforeAHandshakeNeverReachTheFilesystem`).
- **Resilience**: connection limit, bounded rejections, idle/frame/write/handshake deadlines,
  slow-loris and slow-reader defences; many failed handshakes leak no threads or descriptors.

## Code coverage

Measured with clang source-based coverage (`-fprofile-instr-generate -fcoverage-mapping`) over the
`make test` suite (698 tests passing), counting only `src/` code that is linked into the test
binary:

| | Functions | Lines | Regions |
|---|---:|---:|---:|
| **Total** | **97.5%** | **96.7%** | **91.5%** |

Lowest-covered files (lines): `src/client/tls_connect.cpp` 70.0%, `src/common/io_helpers.cpp` 81.3%,
`src/common/tls.cpp` 91.2%, `src/server/socket_transport.cpp` 93.3%, `src/common/log.cpp` 95.7%.
Everything else is at or above 95%, and the core (`path`, `inode`, `chunked_buffer`, `crc32c`,
`session`, `tls_transport`, `error_codes`, `stream_connection`) is at 100% of lines.

Not included: the two `main.cpp` files (command-line parsing), which are exercised only by the
real-process scripts (`crash-test`, `remote-test`, the demos), not by the unit test binary, so their
coverage is not measured. Coverage is not wired into `make`; the numbers above came from a one-off
build with the flags just named.

## Testing strategy

- **Layered**: pure logic (paths, encoding, inode table, WAL records) is tested in isolation with
  many small cases; components are combined with fault-injecting I/O; whole-server behaviour is
  tested through real sockets in the same process; whole-program behaviour with the real binaries.
- **Properties over examples where it matters**: the crash sweep and the model test check
  invariants (recovered state is a committed prefix; real equals model) over many generated
  scenarios rather than a few hand-picked ones.
- **Security tests assert on both sides**: the client is refused *and* the server stays healthy and
  the data unchanged.
- **Sanitizers** run the whole suite, including the concurrency and TLS tests, so data races,
  memory errors and undefined behaviour in the threaded server are checked, not just logic.
- **Timing-based tests** (timeouts, trickling peers) use generous margins and are run repeatedly
  and under sanitizers; one flaky test (the trickle test failing under a slow sanitizer run) was
  found by CI and fixed.

## Known gaps and recommendations

- **Power-loss durability is not tested end to end.** Killing the process leaves the OS page
  cache intact, and the fault-injection tests simulate torn and failed writes, but nothing here pulls
  the power or checks that the storage hardware honours flushes. The guarantee for `--sync full`
  relies on the OS and drive honouring `F_FULLFSYNC`/`fdatasync`.
- **Client `main.cpp`/`server main.cpp` option parsing** is covered only by the scripts; adding unit
  tests for option parsing would raise measured coverage.
- **Large scale**: the tests use small data sets; behaviour near the configured limits (1 GiB of
  data, a million inodes) is tested with lowered limits, not at full size.
- **Multi-machine networking** (packet loss, latency, half-open connections across hosts) is not
  tested; all network tests run over loopback.
- **Other platforms**: Linux (Ubuntu 24.04) and macOS only; no BSD, Windows or other libc/OpenSSL versions.
- **Coverage is not tracked in CI**; recommend adding a coverage job with a minimum threshold.
- **Long-running soak tests** (hours of mixed load with crashes) have not been run.
