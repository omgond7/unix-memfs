# Durability contract and threat model

## Part 1 - Durability contract

### What is guaranteed

On a persistent server (the default; `--data-dir`) with `--sync full` (the default):

1. **An acknowledged mutation survives a crash.** When `fsclient` prints `OK` for `mkdir`, `touch`,
   `rm`, `rm -rf`, `write`, `append`, `truncate` or `mv`, the change is already in the write-ahead
   log and the log has been flushed to the storage hardware (`F_FULLFSYNC` on macOS, `fdatasync` on
   Linux). A process crash, `kill -9`, or a power failure afterwards does not lose it.
2. **Write-ahead ordering.** A change is logged and flushed *before* it is applied in memory or
   acknowledged. If the log write fails, the in-memory file system is not changed and the client
   gets an error, so memory never gets ahead of the log.
3. **Atomic effect.** After recovery each operation is either entirely applied or not applied at
   all; recovery always yields a prefix of the history of committed operations, in the original
   order, never a mixture or an invented state.
4. **Same result after replay.** Operations are logged with their timestamps and absolute paths,
   and operations that fail validation are logged too and fail identically, so the recovered state
   (including inode numbers and modification times) equals the state before the crash.
5. **Corruption is detected, not served.** Log records and snapshots carry CRC32C checksums and
   sequence numbers. If stored data is damaged in a way that cannot be a simple interrupted write,
   the server refuses to start (see below) instead of serving a file system with missing data.

### What is not guaranteed

- **Unacknowledged operations.** If the server dies before sending `OK` (even if the log record
  made it to disk), the client cannot know the outcome; after recovery the operation may or may not
  be present. It is never half-present. Clients that need certainty should re-read after a failure.
- **Weaker sync modes.** `--sync fsync` uses plain `fsync(2)`, which on macOS does not force the
  drive's cache to flush, so a power cut can lose recent commits (a process crash cannot).
  `--sync none` never flushes: survives a process crash (the operating system still holds the
  data) but not a power cut or kernel crash. The server logs a warning for `none`.
- **Memory-only mode** (`--memory-only`) keeps nothing; a warning is logged.
- **Failed hardware or file system.** Storage that lies about flushes, or silently corrupts data
  after it was flushed, is outside what the server can defend against beyond detecting checksum
  failures.
- **Backups.** The data directory is not replicated.

### Failure scenarios

| Scenario | What happens | Tested by |
|---|---|---|
| Crash before the log record is written | operation absent after restart; client never got `OK` | `CrashRecovery.CrashBeforeCommit` |
| Crash after the record is written but before the reply | operation present after restart (committed); client saw no reply | `CrashRecovery.CrashAfterCommitBeforeResponse` |
| Crash in the middle of writing a log record (torn tail) | the partial last record is discarded and the log truncated; everything before it is recovered | `CrashRecovery.CrashDuringWalWrite`, `TornTail.*` |
| Crash after the log write but before applying in memory | replayed on restart | `CrashRecovery.CrashAfterWalBeforeMemory` |
| Crash while writing a snapshot | the incomplete `snapshot.tmp` is ignored and deleted; the old snapshot plus log still recover everything | `CrashRecovery.CrashDuringSnapshot`, `TornSnapshotWriteKeepsOldSnapshot` |
| Crash around the snapshot rename | either the old or the new snapshot is complete; both recover correctly | `CrashRecovery.CrashDuringSnapshotRename` |
| Crash at *every* I/O step of a workload (exhaustive sweep) | recovered state equals a committed prefix | `CrashSweep.EveryCrashPointRecoversToACommittedPrefix` |
| Random write failures during a long run | no committed data lost, no data invented | `CrashSweep.RandomWriteFailuresNeverLoseOrInventData` |
| `kill -9` of the real server, repeatedly | all acknowledged operations present after each restart | `scripts/test_crash_recovery.sh` (26 checks), `scripts/demo_crash_recovery.sh` |
| Newest snapshot is corrupt | falls back to the previous snapshot and replays the log from there (the first checkpoint keeps the whole log for this reason) | `Recovery.FallsBackToOlderSnapshotWhenNewestIsCorrupt` |
| Snapshot corrupt and the log needed to bridge the gap is gone | refuses to start (`ERR_DATA_CORRUPT`) | `Recovery.CorruptSnapshotWithMissingLogFailsSafely` |
| Checksum failure on a record *followed by more data*, an impossible length, a sequence gap or duplicate, a wrong segment name, or damage in a non-final segment | refuses to start (`ERR_DATA_CORRUPT`) with the file name and offset in the log | `TornTail.EarlyCorruptionFails`, `SequenceGapDetected`, `DamageInNonFinalSegmentFails`, ... |
| Log write fails or disk is full | the file is rolled back to its previous length; the operation fails with an error and memory is unchanged. If even the rollback or a flush fails, the log stops accepting writes (fail-stop) until restart, when recovery repairs the tail | `DiskFailures.*`, `CrashRecovery.DiskFullDuringWal` |
| Snapshot write fails | the old snapshot is kept; the log keeps growing; the next checkpoint tries again | `DiskFailures.SnapshotWriteFailsOldPreserved` |

One limit worth knowing: a corrupted length field in the *middle of the final* log segment looks
exactly like a torn tail, so the records after it are treated as discarded rather than as
corruption. Damage anywhere earlier is always reported.

### Checkpoint and recovery semantics

- A **checkpoint** writes the whole file system to `snapshot.tmp`, flushes it, renames it to
  `snapshot_<seq>.dat`, flushes the directory, re-reads and verifies it, starts a new log segment
  and then deletes files older than the two newest snapshots. It runs every `--checkpoint-every`
  mutations (default 1000) or `--checkpoint-seconds` (default 60) when there are changes, under the
  exclusive lock (so it briefly pauses writers).
- **Recovery** runs at every start: newest valid snapshot, then replay of the log records after
  it. Startup time is bounded by the checkpoint settings (see the benchmark report).
- The same **resource limits** must be used across restarts, because an operation rejected by a limit
  is replayed under the current limits.

## Part 2 - Threat model

### What is protected and who is trusted

The asset is the file system's contents and availability. There is one authority (the server) and
**no authorisation model**: every client that is allowed to connect may read and modify everything,
including removing whole directory trees (only the root directory itself is protected). Access control
happens only at connection time.

| Boundary | Trust | Protection |
|---|---|---|
| Unix domain socket on the local machine | trusted: local users who can open the socket file | file-system permissions on the socket path; run the server as an unprivileged user and put the socket in a directory only intended users can enter |
| Plain TCP | **untrusted**: anyone who can reach the port can read, change and observe everything | none. For loopback or an isolated network only; the server warns at startup, and more loudly on a non-loopback address |
| TCP + TLS (mutual) | authenticated peers only; the network is untrusted | see below |
| The server host and the data directory | trusted; whoever can read the data directory can read all data (it is not encrypted at rest) | OS permissions; use full-disk encryption if needed |

### What mutual TLS provides

- **Confidentiality and integrity in transit**: TLS 1.2 or newer (1.3 preferred) with AEAD cipher
  suites only; no compression, renegotiation, session tickets or resumption. A recording proxy in
  the test suite confirms that file contents never appear in the bytes on the wire (and that they
  do over plain TCP).
- **Server authentication**: the client trusts only the CA file it is configured with (never the
  operating system's trust store) and verifies the server's certificate chain, validity period,
  key usage and that its DNS name or IP address matches the host being contacted. A man in the middle
  without a certificate from that CA is rejected.
- **Client authentication**: the server requires a client certificate that chains to `--client-ca`
  and has client-authentication usage. A client with no certificate, a self-signed certificate, a
  certificate from another CA, an expired or not-yet-valid one, or one meant for servers is rejected.
- **Identity**: the verified certificate's Common Name (or SAN) is recorded as the session's
  identity in the server log; it comes from the certificate, not from anything the client sends.
  Hostile characters in a name cannot forge log lines (the name is sanitised and quoted).
- **No downgrade**: TLS 1.0 and 1.1 clients are refused; a plain-text or HTTP client talking to
  the TLS port is rejected before any protocol frame is processed (proved by tests that check the
  file system is untouched).

### What TLS does not protect against

- **A compromised server.** It holds all data and the server key.
- **A compromised or careless CA.** Anyone who can get a certificate from the configured CA can
  connect. Protect the CA key (delete `ca.key` once all certificates are issued, as
  `gen_certs.sh` reminds you) and keep client certificates short-lived in real deployments.
- **A stolen client key or certificate.** There is no revocation list; to revoke, stop trusting the
  CA (or issue a new CA and new certificates).
- **A malicious authenticated client.** Any authorised client has full access (no per-user
  permissions).
- **Traffic analysis** (message sizes and timing remain visible), and **data at rest**.
- **Anonymous mode.** `--allow-anonymous-clients` encrypts but does not authenticate clients; it
  exists for experiments and logs a warning.

### Protocol-level and resource attacks

| Attack | Defence |
|---|---|
| Oversized frame (length prefix up to 4 GiB) | length above 16 MiB is rejected before reading further and the connection is closed (`ERR_FRAME_TOO_LARGE`) |
| Malformed, truncated or unknown requests, invalid opcodes, trailing bytes | strict decoding: every length checked against the bytes present before allocating; answered with `ERR_PROTOCOL_ERROR`; fuzzed continuously (libFuzzer target, deterministic smoke test in `make test`) |
| Requests before the version handshake | rejected |
| Slow-loris (connect and send one byte at a time) | frame deadline (30 s), handshake deadline (10 s) |
| Connections that never speak, or never read replies | idle timeout (300 s default for TCP/TLS), write deadline (30 s) |
| Connection flood | connection limit (default 64, includes handshaking connections); over-limit connections are answered by a bounded pool of rejectors and then dropped; tests show no thread or descriptor leak and that authenticated clients are unaffected |
| Handshake flood / bad certificates | handshake runs on a per-connection thread with a timeout; failures are logged (rate-limited) and counted in `stats` |
| Path tricks (`..`, NUL bytes, huge names/paths) | normalised during resolution; NUL, empty and over-length paths rejected |
| Resource exhaustion through data | limits on file size, total bytes, directory size, inode count and `rm -rf` depth |
| Log forging through a hostile certificate name | the identity is sanitised and quoted in log output (tested with hostile Common Names) |

### Not covered

Denial of service by an authenticated client that legitimately uses the limits, side channels,
kernel and OpenSSL vulnerabilities (keep OpenSSL updated), and physical access to the host.

## Evidence

Everything above that says "tested" is exercised by the automated tests; see
[test_report.md](test_report.md) for the run results and the crash scenarios in
`tests/unit/test_crash_recovery.cpp`, `tests/unit/test_disk_failures.cpp`,
`tests/unit/test_recovery.cpp`, and the TLS tests `tests/integration/test_tls_negative.cpp` and
`tests/integration/test_mtls.cpp`.
