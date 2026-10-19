# MiniFS

A concurrent, persistent, network-accessible, user-space file system written in C++17.

MiniFS keeps a Unix-like directory tree in memory inside a server process. Any number of clients
connect to it (over a Unix domain socket, plain TCP, or TCP with mutual TLS), each with its own
working directory, and use a small shell (`mkdir`, `ls`, `cd`, `write`, `read`, ...) to work on the
one shared tree. Every change is written to a write-ahead log before it is acknowledged, and the
log is periodically folded into snapshots, so the data survives a crash (`kill -9`) or a restart.

## Features

- **Two binaries**: `fsserver` owns the file system; `fsclient` is a thin interactive shell.
- **A real file system model**: directories, files with binary-safe contents, inode numbers,
  creation and modification times, `mv`, recursive delete, per-directory and per-file limits.
- **Concurrent clients**: many connections at once; reads run in parallel, writes are serialised
  (one reader-writer lock). Each client has an independent working directory.
- **Durable**: write-ahead log with CRC32C checksums, snapshots written atomically, crash recovery
  on startup. The server refuses to start rather than serve data it could not fully recover.
- **Three transports** behind one abstraction: Unix domain socket (default), plain TCP, and TLS
  (OpenSSL, TLS 1.2+) with mandatory client certificates (mutual TLS).
- **Hardened network front end**: connection limit, idle/handshake/frame/write timeouts, bounded
  message size, protection against slow clients and handshake floods.
- **Observable**: structured logs, a `stats` command (requests, connections, WAL, checkpoints, memory).
- **Heavily tested**: 698 unit and integration tests, a differential model test, crash-injection
  tests, a libFuzzer target, ASan/UBSan/TSan runs, and a verified benchmark suite.

## Prerequisites

| | macOS | Debian / Ubuntu |
|---|---|---|
| C++17 compiler and `make` | Xcode command line tools (`xcode-select --install`) | `sudo apt-get install build-essential` |
| OpenSSL 3 headers | `brew install openssl@3` | `sudo apt-get install libssl-dev openssl` |
| Google Test (tests only) | `brew install googletest` | `sudo apt-get install libgtest-dev pkg-config` |
| Python 3 (scripts, benchmarks) | included | `sudo apt-get install python3` |

The `openssl` command line tool is used by `scripts/gen_certs.sh` and the TLS demo.

## Build

```sh
make all          # builds ./fsserver and ./fsclient
make test         # builds and runs all unit and integration tests
make lint         # checks that server/common code uses only low-level POSIX I/O
make asan         # clean rebuild + tests under AddressSanitizer   (also: ubsan, tsan)
make crash-test   # kill -9 / restart tests with the real binaries
make remote-test  # TLS / TCP end-to-end tests with the real binaries
make bench        # optimised build + benchmark suite; records results in benchmarks/results/
make clean
```

`CXX=g++` (or `clang++`) selects the compiler; `RELEASE=1` builds with `-O2`.

## Quick start

```sh
make all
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

(`fsclient` prints no prompt when its input is not a terminal, so scripts can pipe commands in:
`printf 'mkdir /a\nls /\n' | ./fsclient`.)

Stop the server with Ctrl-C or `kill -TERM`; it removes its socket and exits cleanly.

## Running the server

```
fsserver [--transport uds|tcp|tls] [--bind HOST] [--port N]
         [--cert F --key F --client-ca F | --allow-anonymous-clients]
         [--max-connections N] [--idle-timeout S] [--handshake-timeout S]
         [--data-dir DIR | --memory-only] [--sync full|fsync|none]
         [--checkpoint-every N] [--checkpoint-seconds S] [--log-level L] [socket_path]
```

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
client's identity in the server log. See [documentation/durability.md](documentation/durability.md)
for the security model. Add extra server names with `gen_certs.sh -s DNS:fs.example.com -s IP:10.0.0.5`.

### Persistence

By default the server stores everything under `./minifs_data` and recovers it on the next start.
`--sync full` (default) makes every acknowledged change survive power loss; `fsync` and `none`
trade durability for speed. See [documentation/durability.md](documentation/durability.md).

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
`Error: current directory deleted` (another client removed your working directory; run `cd /` to recover). A wrong number of arguments prints
the usage line without contacting the server. All error codes are listed in
[documentation/protocol.md](documentation/protocol.md#errors).

## Architecture in brief

```
 fsclient                                      fsserver
 +-------------------+                         +-----------------------------------------+
 | shell + tokeniser |   frames over           | Transport (UDS | TCP | TLS)              |
 | protocol client   | <---------------------> |   one thread per connection             |
 +-------------------+  UDS / TCP / TLS        | Session (own working directory)         |
                                               | Dispatch: shared lock = reads,          |
                                               |           exclusive lock = mutations    |
                                               | In-memory file system (inode table)     |
                                               | Storage engine: WAL + snapshots         |
                                               +-----------------------------------------+
```

- The client never touches the file system; it encodes requests and prints replies.
- A mutation is logged and flushed *before* it is applied in memory (write-ahead logging).
- Every few hundred or thousand mutations a snapshot is written (temp file, fsync, atomic rename)
  and old log segments are dropped. Startup loads the newest valid snapshot and replays the log.
- Details: [documentation/architecture.md](documentation/architecture.md).

## Testing

```sh
make test          # 698 unit + integration tests
make asan ubsan tsan
make crash-test    # kills the real server with SIGKILL and recovers
make remote-test   # real fsserver/fsclient over TLS and TCP, including refusals
python3 scripts/test_run_benchmarks.py     # tests of the benchmark tooling
make fuzz          # libFuzzer (needs clang with libFuzzer; Linux)  |  make fuzz-smoke
```

Results and strategy: [documentation/test_report.md](documentation/test_report.md).

### Demonstrations

| Script | Shows |
|---|---|
| `scripts/demo_local.sh` | two clients on one server: shared files, independent working directories, every command |
| `scripts/demo_crash_recovery.sh` | create data, `kill -9` the server, look at the log/snapshot files, restart, verify |
| `scripts/demo_remote_tls.sh` | certificate generation, mutual TLS, two authenticated clients, and five kinds of refused connection |

Run them from the repository root after `make all`.

### Benchmarks

`make bench` records measured results in [`benchmarks/results/`](benchmarks/results). The write-up
is [documentation/benchmark_results.md](documentation/benchmark_results.md); method and caveats are in
[benchmarks/README.md](benchmarks/README.md).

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

## More documentation

- [Protocol](documentation/protocol.md) - frame format, opcodes, errors, annotated hex dumps
- [Architecture](documentation/architecture.md) - components, storage engine, concurrency, transports
- [Durability and threat model](documentation/durability.md)
- [Test report](documentation/test_report.md) - inventory, results, sanitizers, gaps
- [Benchmark results](documentation/benchmark_results.md)
- [Troubleshooting](documentation/troubleshooting.md)

## License

No license file has been added to this repository yet, so no rights beyond viewing are granted until the author chooses one.
