<div align="center">

# MiniFS

**A persistent, concurrent, in-memory file system with its own shell, in C++17.**

One server owns a Unix-like directory tree in memory. Any number of clients connect over a Unix domain socket
(or TCP, or mutually authenticated TLS) and work on it with a small shell. Every change is written to a
write-ahead log before it is acknowledged, so the tree survives a restart and even `kill -9`.

[![CI](https://github.com/omgond7/unix-memfs/actions/workflows/ci.yml/badge.svg)](https://github.com/omgond7/unix-memfs/actions/workflows/ci.yml)
![C++17](https://img.shields.io/badge/C%2B%2B-17-00599C?logo=cplusplus&logoColor=white)
![Platforms](https://img.shields.io/badge/platform-macOS%20%7C%20Linux-lightgrey)
![Tests](https://img.shields.io/badge/tests-698%20passing-2ea44f)
![Sanitizers](https://img.shields.io/badge/ASan%20%C2%B7%20UBSan%20%C2%B7%20TSan-clean-2ea44f)
![Coverage](https://img.shields.io/badge/line%20coverage-96.7%25-2ea44f)
![Build](https://img.shields.io/badge/build-GNU%20Make-427819)

[Quick start](#quick-start) ·
[Screenshots](#screenshots) ·
[How it works](#how-it-works) ·
[Commands](#command-reference) ·
[Durability](#durability) ·
[Testing](#testing) ·
[Benchmarks](#benchmarks) ·
[Docs](#documentation)

<br>

<img src="documentation/images/hero.png" alt="fsserver logging two client sessions while client A runs mkdir, cd, touch, write, ls -l, read, rm and stat, and client B lists the same directory" width="100%">

<sub>A real session: the server (left) serves client A (right) and client B (bottom left) at the same time, on one shared tree.</sub>

</div>

---

## Highlights

<table>
<tr>
<td width="50%" valign="top">
<b>🗂️ A real file system model</b><br>
Directories, binary-safe files, inode numbers, creation and modification times, <code>mv</code>, recursive delete,
and enforced limits on names, paths, file sizes and directory sizes.
<br><br>
<b>💾 Durable by design</b><br>
Write-ahead log with CRC32C checksums, flushed <i>before</i> the client sees <code>OK</code>. Snapshots are written
atomically, and recovery runs automatically on startup. The server refuses to start rather than serve
damaged data.
<br><br>
<b>👥 Concurrent clients</b><br>
One thread per connection and one reader-writer lock: reads run in parallel, writes run one at a time
in log order. Each client has its own working directory.
</td>
<td width="50%" valign="top">
<b>🔌 Thin client, custom protocol</b><br>
<code>fsclient</code> holds no file-system logic. It speaks a versioned, little-endian, length-prefixed binary
protocol, checked byte for byte against golden fixtures.
<br><br>
<b>🔐 Secure remote access</b><br>
The same server runs over Unix sockets, TCP, or TLS 1.2+ with <b>mandatory client certificates</b>. It has
connection limits and timeouts, and defends against slow-loris clients and handshake floods.
<br><br>
<b>🧪 Heavily tested</b><br>
698 unit and integration tests, crash injection at <i>every</i> I/O step, real <code>kill -9</code> tests, a differential
model test, a libFuzzer target, and ASan/UBSan/TSan runs in CI on Linux and macOS.
</td>
</tr>
</table>

| | |
|---|---|
| **2.5 M ops/s** | file-system core on its own (Apple M4) |
| **8.2 µs** | median client round trip over a Unix socket |
| **≈ 12 ms** | to recover about 20,000 files at startup |
| **10,499 / 10,499** | acknowledged operations recovered after a `kill -9` under 4-client load |

## Quick start

```sh
make all                      # builds ./fsserver and ./fsclient
./fsserver &                  # listens on /tmp/minifs.sock, stores data in ./minifs_data
./fsclient                    # interactive shell
```

```
$ ./fsclient
minifs> mkdir /projects
OK
minifs> touch /projects/notes.txt
OK
minifs> write /projects/notes.txt 'hello world'
OK
minifs> cd /projects
OK
minifs> ls -l
-         11 2026-10-19 09:21:37 notes.txt
minifs> read notes.txt
hello world
minifs> exit
```

`fsclient` prints no prompt when its input is not a terminal, so scripts can pipe commands in:
`printf 'mkdir /a\nls /\n' | ./fsclient`. Stop the server with Ctrl-C or `kill -TERM`; it writes a final
checkpoint, removes its socket and exits cleanly.

<details>
<summary><b>Prerequisites</b></summary>

| | macOS | Debian / Ubuntu |
|---|---|---|
| C++17 compiler and `make` | Xcode command line tools (`xcode-select --install`) | `sudo apt-get install build-essential` |
| OpenSSL 3 headers | `brew install openssl@3` | `sudo apt-get install libssl-dev openssl` |
| Google Test (tests only) | `brew install googletest` | `sudo apt-get install libgtest-dev pkg-config` |
| Python 3 (scripts, benchmarks) | included | `sudo apt-get install python3` |

The `openssl` command line tool is used by `scripts/gen_certs.sh` and the TLS demo.

</details>

## Screenshots

All captures are real runs of the binaries in this repository. Long temporary paths are shortened to `$TMP`.

### The shell: every core command

<img src="documentation/images/shell.png" alt="Interactive fsclient session running pwd, mkdir, cd, touch, write, ls, ls -l, read, rm, rm -rf, stat" width="100%">

Absolute and relative paths, `cd ..`, `ls -l` with type, size and time, `rm` refusing a non-empty
directory, `rm -rf` removing a subtree, the root protected, and clear errors that never end the session.

### Two clients, one tree, separate working directories

<img src="documentation/images/two-clients.png" alt="Two clients share the file system but keep independent working directories" width="100%">

Client 2 sees client 1's writes at once. `cd` in one client never moves the other, even while both are connected.
Reproduce with `scripts/demo_local.sh`.

### Crash recovery: `kill -9`, restart, nothing lost

<img src="documentation/images/crash-recovery.png" alt="Data is created, the server is killed with SIGKILL, restarted, and all acknowledged data is verified" width="100%">

No shutdown code runs and no final checkpoint is written. On restart the server loads the newest snapshot,
replays the log after it, and every acknowledged change is back. Reproduce with `scripts/demo_crash_recovery.sh`.

<details>
<summary><b>More screenshots</b>: restart, 10 concurrent clients, test suite, crash tests under load, mutual TLS, build</summary>

#### Automatic save and restore across a normal restart
<img src="documentation/images/restart.png" alt="Data written, server stopped, data directory listed, new server process recovers it" width="100%">

#### 10 clients writing at the same time
<img src="documentation/images/concurrency.png" alt="Ten clients create 1,010 entries concurrently with zero errors and all of them persist" width="100%">

#### 698 / 698 tests, and zero ThreadSanitizer reports
<img src="documentation/images/tests.png" alt="make test passes 698 tests; make tsan passes with no ThreadSanitizer warnings" width="100%">

#### `kill -9` while 4 clients hammer the server
<img src="documentation/images/crash-test.png" alt="make crash-test: 10,499 acknowledged operations all recovered; damaged log refuses to start" width="100%">

Client 2 shows one extra file: a request that reached the log just as the server died, so it was never
acknowledged. The [durability contract](documentation/durability.md) allows exactly this, and never the reverse.

#### Remote access over mutual TLS
<img src="documentation/images/mtls.png" alt="Clients alice and bob authenticated by certificate; five kinds of bad client refused" width="100%">

#### Clean build with `-Werror`, and the low-level I/O lint
<img src="documentation/images/build.png" alt="make clean and make all with -Wall -Wextra -Wpedantic -Werror, then make lint passes" width="100%">

</details>

## How it works

<img src="documentation/images/architecture.png" alt="Architecture: fsclient (shell, codec, connection) talks binary frames to fsserver (transport, connection threads, dispatch with shared_mutex, in-memory file system, storage engine with WAL and snapshots)" width="100%">

- **The client never touches the file system.** It encodes requests and prints replies. All state lives in the
  server, so every client sees one consistent tree.
- **One reader-writer lock.** Read-only requests (`pwd`, `ls`, `stat`, `read`, `stats`) share it and run in parallel.
  Changes take it exclusively, so there is a single order of changes, and it is exactly the order of the log.
- **Sessions.** Each connection has an id, an identity and its own working directory. If another client deletes
  your working directory, you get `Error: current directory deleted`, and `cd /` recovers.
- **Low-level I/O only.** Disk access goes through an `IoEnv` interface over `open / write / pread / fsync / rename`
  (fault-injecting in tests). `make lint` fails the build if `fopen`, `FILE*`, streams or `std::filesystem` I/O
  appears in server code.

### The write path

<img src="documentation/images/write-path.png" alt="Write path: take exclusive lock, make paths absolute, append and flush the log, apply in memory, reply OK; checkpoint every 1000 changes or 60 s" width="100%">

A change is logged and flushed *before* it is applied in memory or acknowledged. If the log write fails, memory is
untouched and the client gets an error. Every 1000 changes or 60 s a snapshot is written to a temp file, fsynced,
renamed into place atomically and verified, and older log segments are dropped.

### The wire protocol

<img src="documentation/images/frame-format.png" alt="Frame layout: u32 length, u16 version, u32 request id, u16 opcode, payload" width="100%">

17 opcodes, stable numeric error codes, explicit little-endian encoding, frames capped at 16 MiB, and every
length checked before allocation. Full specification with annotated hex dumps: [documentation/protocol.md](documentation/protocol.md).

## Command reference

Type these into `fsclient`. Paths are absolute (`/a/b`) or relative to the client's working
directory. Quote arguments with spaces or special characters: `'single'` (literal) or `"double"`
(`\\` and `\"` escapes); `\ ` escapes one character outside quotes.

| Command | Syntax | What it does | Example |
|---|---|---|---|
| `pwd` | `pwd` | print the working directory | `pwd` -> `/projects` |
| `ls` | `ls [path]` | list names in a directory (sorted) | `ls /projects` |
| `ls -l` | `ls -l [path]` | list with type (`-` file, `d` directory), size, modification time | `ls -l` |
| `cd` | `cd <path>` | change the working directory | `cd /projects` |
| `mkdir` | `mkdir <path>` | create a directory (parent must exist) | `mkdir /projects/alpha` |
| `touch` | `touch <path>` | create an empty file, or update its timestamp | `touch notes.txt` |
| `rm` | `rm <path>` | remove a file or an empty directory | `rm notes.txt` |
| `rm -rf` | `rm -rf <path>` | remove a directory tree | `rm -rf /projects` |
| `stat` | `stat <path>` | type, size, inode, created, modified | `stat notes.txt` |
| `write` | `write <path> <data>` | replace a file's contents (file must exist) | `write notes.txt 'hello'` |
| `append` | `append <path> <data>` | add to the end of a file | `append notes.txt ' more'` |
| `read` | `read <path>` | print a file's contents | `read notes.txt` |
| `truncate` | `truncate <path>` | empty a file | `truncate notes.txt` |
| `mv` | `mv <src> <dst>` | move or rename a file or directory | `mv a.txt /archive/a.txt` |
| `stats` | `stats` | server statistics | `stats` |
| `help` | `help [command]` | list commands | `help mv` |
| `exit` | `exit` | leave the shell (Ctrl-D also works) | `exit` |

Failures print `Error: <reason>` and the shell carries on, for example `Error: not found`,
`Error: already exists`, `Error: directory not empty`, `Error: cannot modify root`,
`Error: current directory deleted` (another client removed your working directory; run `cd /` to recover).
A wrong number of arguments prints the usage line without contacting the server. All error codes are listed in
[documentation/protocol.md](documentation/protocol.md#errors).

## Running the server

```
fsserver [--transport uds|tcp|tls] [--bind HOST] [--port N]
         [--cert F --key F --client-ca F | --allow-anonymous-clients]
         [--max-connections N] [--idle-timeout S] [--handshake-timeout S]
         [--data-dir DIR | --memory-only] [--sync full|fsync|none]
         [--checkpoint-every N] [--checkpoint-seconds S] [--log-level L] [socket_path]
```

<details>
<summary><b>All options</b></summary>

| Option | Default | Meaning |
|---|---|---|
| `--transport` | `uds` | `uds` Unix socket, `tcp` plain TCP, `tls` TCP + TLS |
| `socket_path` | `/tmp/minifs.sock` (or `$MINIFS_SOCKET`) | Unix socket path (uds only) |
| `--bind`, `--port` | `127.0.0.1`, `9090` | address to listen on (tcp, tls) |
| `--cert`, `--key` | - | server certificate and private key (tls, required) |
| `--client-ca` | - | CA that client certificates must chain to (tls, required unless `--allow-anonymous-clients`) |
| `--allow-anonymous-clients` | off | tls: encrypt, but do not require client certificates (logs a warning) |
| `--max-connections` | `64` | clients served at once, including those still handshaking; `0` = unlimited |
| `--idle-timeout` | `300` s for tcp/tls, never for uds | drop clients silent this long |
| `--handshake-timeout` | `10` s | time allowed for TLS and for the first protocol message |
| `--data-dir` | `minifs_data` | directory for the write-ahead log and snapshots |
| `--memory-only` | off | keep nothing on disk (a warning is logged) |
| `--sync` | `full` | durability of each commit: `full` (hardware flush), `fsync`, or `none` |
| `--checkpoint-every`, `--checkpoint-seconds` | `1000` mutations, `60` s | when to write a snapshot |
| `--log-level` | `info` | `debug`, `info`, `warn`, `error`, `off` (or `$MINIFS_LOG_LEVEL`) |

Every option also accepts `--name=value`.

</details>

### Transports

**Unix domain socket** (default; same machine only, protected by file permissions):

```sh
./fsserver /tmp/minifs.sock
./fsclient /tmp/minifs.sock
```

**Plain TCP** (no encryption, no authentication: loopback or a trusted network only; the server
logs a warning, and a louder one when bound to a non-loopback address):

```sh
./fsserver --transport tcp --bind 127.0.0.1 --port 9090
./fsclient --transport tcp --host 127.0.0.1 --port 9090
```

**TLS with mutual authentication** (the recommended way to expose the server):

```sh
scripts/gen_certs.sh -o certs -n alice -n bob      # CA, server cert, client certs alice and bob

./fsserver --transport tls --bind 0.0.0.0 --port 9443 \
           --cert certs/server.pem --key certs/server.key --client-ca certs/ca.pem

./fsclient --transport tls --host localhost --port 9443 \
           --ca-cert certs/ca.pem --client-cert certs/client-alice.pem --client-key certs/client-alice.key
```

The client trusts only the CA you give it (never the system trust store) and checks that the
server certificate matches the host name (`--server-name` overrides the name checked). The server
requires a client certificate signed by `--client-ca`; the certificate's Common Name becomes the
client's identity in the server log. Add extra server names with
`gen_certs.sh -s DNS:fs.example.com -s IP:10.0.0.5`. See [documentation/durability.md](documentation/durability.md)
for the threat model.

## Durability

With the defaults (`--data-dir minifs_data`, `--sync full`):

| Guarantee | How |
|---|---|
| An acknowledged change survives `kill -9` and power loss | logged and flushed (`F_FULLFSYNC` on macOS, `fdatasync` on Linux) before `OK` is sent |
| Recovery is all-or-nothing per operation | recovered state is always a *prefix* of the committed history, never a mix |
| Replay is exact | operations are logged with absolute paths and timestamps; inode numbers and times recover identically |
| Corruption is detected, not served | CRC32C and sequence numbers; a torn final record is repaired, anything else stops startup |
| Snapshots never half-exist | temp file → `fsync` → atomic `rename` → `fsync` directory → read back and verify |

`--sync fsync` survives a process crash but not necessarily a power cut on macOS; `--sync none` never flushes.
Full contract, failure scenarios and the tests that prove each one: [documentation/durability.md](documentation/durability.md).

## Testing

```sh
make test          # 698 unit + integration tests
make asan ubsan tsan
make crash-test    # kills the real server with SIGKILL and recovers
make remote-test   # real fsserver/fsclient over TLS and TCP, including refusals
make lint          # server/common code may use only low-level POSIX I/O
python3 scripts/test_run_benchmarks.py     # tests of the benchmark tooling
make fuzz          # libFuzzer (needs clang with libFuzzer; Linux)  |  make fuzz-smoke
```

| Check | macOS (clang 21) | Linux (g++ 13) |
|---|:---:|:---:|
| `make test` (500 unit + 198 integration) | ✅ 698 / 698 | ✅ 698 / 698 |
| AddressSanitizer · UBSan · ThreadSanitizer | ✅ 0 reports | ✅ 0 reports |
| `make crash-test`: real `kill -9`, including under load | ✅ 26 / 26 | ✅ 26 / 26 |
| `make remote-test`: mTLS, TCP, 5 kinds of refused client | ✅ 15 / 15 | ✅ 15 / 15 |
| Line coverage of `src/` | 96.7% | – |

Beyond examples, the tests check **properties**: a crash injected at every I/O call of a workload always
recovers to a committed prefix, and random command sequences agree with a simple reference model.
Results and strategy: [documentation/test_report.md](documentation/test_report.md).

### Demonstrations

| Script | Shows |
|---|---|
| `scripts/demo_local.sh` | two clients on one server: shared files, independent working directories, every command |
| `scripts/demo_crash_recovery.sh` | create data, `kill -9` the server, look at the log/snapshot files, restart, verify |
| `scripts/demo_remote_tls.sh` | certificate generation, mutual TLS, two authenticated clients, and five kinds of refused connection |

Run them from the repository root after `make all`.

## Benchmarks

<table>
<tr>
<td width="50%"><img src="documentation/images/chart-transport.png" alt="Median round trip: Unix socket 8.2 µs, TCP 14.4 µs, mTLS 18.1 µs"></td>
<td width="50%"><img src="documentation/images/chart-scaling.png" alt="Read throughput: 116k with 1 client, 201k with 2, 196k with 4, 128k with 8"></td>
</tr>
</table>

| Measurement (Apple M4, `-O2`, median of 3) | Result |
|---|---:|
| File-system core alone | ≈ 2.5 M ops/s |
| Protocol round trip, Unix socket (p50 / p99) | 8.2 / 10.7 µs |
| Durable create, `--sync fsync` (p50) | 22.4 µs |
| Durable create, `--sync full` (default, p50) | 3.99 ms |
| Startup recovery, ≈ 20,000 files | ≈ 12 ms |

`make bench` records results in [`benchmarks/results/`](benchmarks/results). The analysis, including a
regression found and explained while preparing it, is in [documentation/benchmark_results.md](documentation/benchmark_results.md);
method and caveats are in [benchmarks/README.md](benchmarks/README.md).

## Build targets

| Target | What it does |
|---|---|
| `make all` | builds `./fsserver` and `./fsclient` with `-Wall -Wextra -Wpedantic -Werror` |
| `make test` | builds and runs all unit and integration tests |
| `make lint` | checks that server/common code uses only low-level POSIX I/O |
| `make asan` · `ubsan` · `tsan` | clean rebuild + tests under each sanitizer (`make sanitize` runs all three) |
| `make crash-test` · `remote-test` | real-binary crash and network tests |
| `make bench` | optimised build + benchmark suite; records results |
| `make clean` | removes build output |

`CXX=g++` (or `clang++`) selects the compiler; `RELEASE=1` builds with `-O2`. New `.cpp` files under `src/` and `tests/`
are picked up automatically.

## Design decisions

| Decision | Why |
|---|---|
| Two binaries, thin client | one authority for state; the network protocol is the only interface |
| In-memory inode table | simple and fast; durability comes from the log, not from the data structure |
| One global reader-writer lock | log order equals execution order and deadlock is impossible; readers still run in parallel |
| Write-ahead log + snapshots | a commit costs one append and one flush; recovery time is bounded by checkpoint frequency |
| Refuse to start on corruption | serving a silently truncated file system is worse than not serving |
| Explicit little-endian framing | portable and testable byte for byte, with no dependence on struct layout |
| Non-blocking sockets with deadlines | a slow or malicious peer cannot hold a thread |

More in [documentation/architecture.md](documentation/architecture.md).

## Project structure

```
include/minifs/      public headers (one per component)
src/common/          code shared by both binaries: protocol, paths, errors, logging, TLS, framing
src/server/          fsserver: file system, inode table, sessions, WAL, snapshots, recovery, transports
src/client/          fsclient: shell, tokeniser, connection helpers
tests/unit/          unit tests (path parsing, file system, protocol, WAL, recovery, model test, ...)
tests/integration/   client/server, concurrency, TCP, TLS, mutual TLS, limits, negative security tests
tests/fuzz/          libFuzzer target and deterministic standalone driver
tests/bench/         benchmark workloads
scripts/             gen_certs.sh, demos, crash/remote tests, benchmark runner, I/O lint
benchmarks/          benchmark method and recorded results
data/golden/         golden wire-format fixtures
documentation/       protocol, architecture, durability and threat model, test and benchmark reports, troubleshooting
```

## Documentation

| Document | Contents |
|---|---|
| [Architecture](documentation/architecture.md) | components, storage engine, concurrency, transports, sequence diagrams |
| [Protocol](documentation/protocol.md) | frame format, opcodes, error codes, annotated hex dumps |
| [Durability and threat model](documentation/durability.md) | guarantees, failure scenarios, what TLS does and does not protect |
| [Test report](documentation/test_report.md) | inventory, results, sanitizers, coverage, known gaps |
| [Benchmark results](documentation/benchmark_results.md) | measured numbers and analysis |
| [Troubleshooting](documentation/troubleshooting.md) | common problems and fixes |

## Project brief

MiniFS was built for problem statement **SWFW_5S_05: Persistent In-Memory File System with a Custom Shell**.

| Requirement | Where |
|---|---|
| Low-level system calls instead of high-level file I/O | `IoEnv` / `PosixIoEnv`, enforced by `make lint` |
| `pwd, ls, ls -l, cd, mkdir, rm, rm -rf, touch` via a custom client-server protocol | [Command reference](#command-reference), [protocol.md](documentation/protocol.md) |
| Persistent storage with automatic save and restore | [Durability](#durability) |
| Multiple concurrent clients with synchronisation and per-client sessions | [How it works](#how-it-works) |
| Complete build managed through a Makefile | [Build targets](#build-targets) |

## License

No license file has been added to this repository yet, so no rights beyond viewing are granted until the author chooses one.
