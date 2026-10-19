# MiniFS architecture

## 1. Overview

MiniFS is a client/server system built as two programs:

| Binary | Role | Contains |
|---|---|---|
| `fsserver` | the one authority over the file system | in-memory file system, sessions, request dispatch, write-ahead log, snapshots, recovery, network transports |
| `fsclient` | a thin interactive shell | command tokeniser, protocol encoder/decoder, output formatting |

The client never touches the file system. It turns a typed command into a protocol request, sends
it, and prints the reply. All state lives in the server, so any number of clients see one file
system. Both programs share the code in `src/common/` (protocol, paths, errors, logging, framing,
TLS).

```mermaid
graph TB
    subgraph fsclient
        SHELL[Shell and tokeniser]
        PROTO_C[Protocol encoder / decoder]
        CONN_C[Connection: UDS / TCP / TLS]
    end

    subgraph fsserver
        TRANSPORT[Transport listener<br>UDS / TCP / TLS]
        ACCEPT[Accept loop<br>limits, one thread per connection]
        SESSION[Session manager<br>one working directory per client]
        DISPATCH[Dispatch]
        LOCK[Global shared_mutex]
        FS[Filesystem core]
        INODES[Inode table]
        STORAGE[Storage engine]
        WAL[Write-ahead log]
        SNAP[Snapshots]
        REC[Recovery]
        STATS[Stats and logging]
    end

    SHELL --> PROTO_C --> CONN_C
    CONN_C <-->|length-prefixed frames| TRANSPORT
    TRANSPORT --> ACCEPT --> SESSION
    ACCEPT --> DISPATCH
    DISPATCH --> LOCK --> FS --> INODES
    DISPATCH --> STORAGE --> WAL
    STORAGE --> SNAP
    REC --> SNAP
    REC --> WAL
    REC --> FS
    DISPATCH --> STATS
```

## 2. Data model

- **Inode table**: `unordered_map<InodeNumber, Inode>`. Inode numbers are 64-bit, start with the
  root (1), only ever increase and are never reused, even across restarts (the snapshot stores the
  next number).
- **Inode** = metadata (number, type, name, size, created and modified time, parent) plus either
  - a directory's children: `unordered_map<name, InodeNumber>`, or
  - a file's content: a `ChunkedBuffer`, binary-safe bytes held in 64 KiB chunks so a large file
    is not one contiguous allocation and growing it never copies everything.
- Paths are resolved by walking from the root (absolute) or from the session's working directory
  (relative), handling `.`, `..` and repeated slashes. `pwd` is rebuilt by following parent links.
- **Limits** (`ResourceLimits`): name 255 bytes, path 4096 bytes, file 256 MiB, total file bytes
  1 GiB, 65 536 children per directory, 1 000 000 inodes, `rm -rf` depth 256. Exceeding one gives
  `ERR_RESOURCE_LIMIT` (or the name/path error). Limits must be the same across restarts because
  rejected operations are replayed from the log under the current limits.
- Timestamps are stored in microseconds; operations that mutate state record the timestamp in the
  log so replay reproduces exactly the same times.

## 3. Sessions and concurrency

- Each connection has a `Session`: an id, the client's identity (the TLS client-certificate name,
  if any) and its own working directory (an inode number, initially the root).
- The server runs **one thread per connection**. Finished threads are reaped on the next accept.
- A **single global `std::shared_mutex`** guards the file system. Read-only requests (`pwd`, `ls`,
  `stat`, `read`, `stats`) take it shared and run in parallel; mutations take it exclusively, so
  there is one total order of changes, which is also the order in the log. One lock means no lock
  ordering and therefore no deadlocks; the cost is that writes are serial (see the benchmark
  report).
- If a client's working directory is deleted by another client, its next relative-path request
  fails with `ERR_CWD_DELETED`; `cd /` (absolute) recovers the session. Other clients are
  unaffected.
- The session registry has its own small mutex; statistics use atomics.

## 4. Request lifecycle

```mermaid
sequenceDiagram
    participant U as User
    participant C as fsclient
    participant T as Transport (UDS/TCP/TLS)
    participant S as Server connection thread
    participant L as Global lock
    participant ST as Storage engine
    participant F as Filesystem

    U->>C: mkdir /docs
    C->>C: tokenise, check arguments
    C->>T: encode request, write frame
    T->>S: read frame (deadlines enforced)
    S->>S: decode, check version
    S->>L: lock (exclusive for mutations, shared for reads)
    alt mutation on a persistent server
        S->>ST: make paths absolute, append record to WAL, flush
        ST-->>S: committed (or error: nothing applied)
    end
    S->>F: execute
    F-->>S: result
    S->>L: unlock
    S->>T: encode response, write frame
    T->>C: frame
    C->>U: OK / data / Error: reason
```

A failed log append leaves the in-memory file system untouched and the client receives the error.

## 5. Storage engine

Persistence is a write-ahead log plus periodic snapshots (see [durability.md](durability.md) for
the guarantees).

```
data directory
  snapshot_<seq>.dat    whole file system as of log record <seq>   (CRC32C protected)
  wal_<first seq>.log   log segments with consecutive sequence numbers
  snapshot.tmp          in-flight snapshot (removed at startup)
```

**Write path** (under the exclusive lock):

1. Make every path in the request absolute (the log must not depend on a session's directory).
2. Append `[timestamp][request]` as a log record and flush it (`F_FULLFSYNC` on macOS, `fdatasync`
   on Linux for `--sync full`).
3. Apply the change to memory using exactly the logged timestamp.
4. Every N mutations or S seconds: write a snapshot (see below).

Operations that fail validation (for example `mkdir` of an existing name) are logged too and fail
identically on replay, so replay is a pure function of the log.

**Log record** (little-endian): `u32 length | u64 seq | u32 crc32c | u16 type | payload`. The
checksum covers sequence number, type and payload. Sequence numbers are consecutive.

**Snapshot**: magic `MFS\x01`, format version, sequence number, inode count, next inode number, all
inodes in ascending order (directories list their children), then a CRC32C of everything before it.

```mermaid
sequenceDiagram
    participant S as Storage engine
    participant D as Disk
    Note over S: exclusive lock held, N mutations since last checkpoint
    S->>D: write snapshot.tmp
    S->>D: fsync snapshot.tmp
    S->>D: rename to snapshot_<seq>.dat
    S->>D: fsync the directory
    S->>D: read the snapshot back and verify checksum
    S->>D: start a new log segment wal_<seq+1>.log
    S->>D: delete log segments and snapshots older than the two newest snapshots
```

A crash at any step leaves either the old state (rename not done) or the new state, never a
half-written snapshot under its final name. The first checkpoint keeps the whole log as a fallback
in case that snapshot turns out to be unreadable.

**Recovery** (every startup):

```mermaid
sequenceDiagram
    participant M as fsserver main
    participant R as Recovery
    participant D as Data directory
    M->>R: open(data dir)
    R->>D: list snapshots and log segments, delete snapshot.tmp
    R->>D: load newest snapshot that validates (older ones are fallbacks)
    R->>R: build file system from snapshot (or empty if none)
    R->>D: replay every log record with seq > snapshot seq
    alt torn last record (partial write at the end of the last segment)
        R->>D: discard it and truncate the log
    else corruption anywhere else (bad checksum with data after it, sequence gap, damaged earlier segment)
        R-->>M: ERR_DATA_CORRUPT
        M->>M: log error, refuse to start
    end
    R-->>M: file system + report (snapshot seq, records replayed)
    M->>M: log "recovered filesystem", start listening
```

Two safety choices are deliberate: a torn tail is accepted only in the last segment, and any other
damage stops the server from starting. Serving a silently truncated file system would be worse than
not serving.

**I/O abstraction**: all disk access goes through an `IoEnv` interface (`open`, `read`, `write`,
`pread`/`pwrite`, `fsync`, `rename`, ...). `PosixIoEnv` is the real implementation; `FaultIoEnv`
wraps it to inject failures at a chosen operation (torn writes, failed syncs, disk full), which the
crash tests sweep through every I/O boundary. Server and common code use only these POSIX calls,
never `fopen`/streams/`std::filesystem`; `make lint` enforces it.

## 6. Transport stack

```
Transport (abstract)             Connection (abstract)
 |- UdsTransport                  |- FdConnection         plain bytes on an fd (UDS, TCP)
 |- TcpTransport                  `- TlsConnection        OpenSSL over a TCP fd
 `- TlsTransport
```

`Transport` listens and accepts; `Connection` reads and writes whole frames. Everything above the
connection (sessions, dispatch, the protocol) is identical for all three transports.

- All sockets are non-blocking and every wait is a `poll()` with a deadline, so a stalled or
  malicious peer cannot hold a thread: **idle timeout** (waiting for a request; default 300 s for
  TCP/TLS, none for Unix sockets), **frame timeout** (30 s to finish a frame once begun, defeating
  slow-loris trickling), **write timeout** (30 s, defeating clients that never read), **handshake
  timeout** (10 s for TLS and the first protocol message).
- The accept loop wakes through a self-pipe, so shutdown is immediate and signal-safe.
- **Connection limit** (default 64, counting connections still handshaking). A connection over the
  limit gets an `ERR_RESOURCE_LIMIT` frame from a small bounded pool of rejector threads, then is
  closed; beyond that pool it is dropped silently, so a flood cannot exhaust threads. The TLS
  handshake always runs on the connection's own thread, never in the accept loop.
- **TLS** (OpenSSL 3): TLS 1.2 minimum; AEAD ECDHE suites on 1.2; no compression, renegotiation,
  tickets or resumption. The client trusts only the CA file it is given and checks the server's
  name (DNS or IP). The server demands a client certificate chaining to `--client-ca` and records its
  Common Name as the session identity; anonymous clients need the explicit
  `--allow-anonymous-clients`. Certificates for testing come from `scripts/gen_certs.sh`.

## 7. Error model

`ErrorCode` is a `uint16_t` enum with stable numeric values that are part of the protocol; most
functions return `Result<T>` (a value or an `ErrorCode`). On the wire an error is opcode `0xFF`,
the numeric code and a message. See [protocol.md](protocol.md#errors).

## 8. Observability

`Logger` writes structured one-line records (`timestamp LEVEL message key=value ...`) to stderr
(`--log-level`). The `stats` command and opcode report uptime, request counts and rates,
connection counters, session and inode counts, file bytes, peak memory, the active transport and,
if persistent, WAL position and checkpoint counters.

## 9. Design decisions and rationale

| Decision | Why |
|---|---|
| Two binaries, thin client | one authority for state; the client is trivial to replace; the network protocol is the only interface |
| In-memory inode table | simple, fast (2.5 M ops/s core); durability comes from the log, not from the data structure |
| One global reader-writer lock | correctness first: a total order of mutations that matches the log, no deadlocks; readers still run in parallel |
| Write-ahead log + snapshots | commit cost is one append + flush; recovery time is bounded by checkpoint frequency |
| Log before apply, fail-stop on flush error | an acknowledged change is always in the log; after a failed flush the server stops accepting writes rather than guess what reached the disk |
| Refuse to start on corruption | no silent data loss |
| Explicit little-endian framing | portable, testable byte for byte (golden fixtures), no struct-layout dependence |
| `IoEnv` abstraction | deterministic fault injection for crash testing |
| Non-blocking sockets with deadlines | defend a thread-per-connection server against slow clients; costs about 4 us per request on a Unix socket (see the benchmark report) |
| One transport interface | UDS satisfies local use; TCP and TLS reuse the identical protocol and server code |
| mTLS with a private CA, no system trust store | the operator decides exactly who may connect; no dependency on public CAs |
| Google Test, GNU Make | ubiquitous, no extra build tooling |
