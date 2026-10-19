# Troubleshooting

Each entry gives the symptom (the message you will actually see), the cause and the fix. Server
messages go to the server's standard error; raise detail with `--log-level debug`.

## Build problems

### 1. `OpenSSL development headers not found`

- **Symptom:** `make` stops with `OpenSSL development headers not found. Install them: ...`.
- **Cause:** the TLS transport needs OpenSSL 3 headers and libraries; macOS ships LibreSSL without headers.
- **Fix:** macOS `brew install openssl@3`; Debian/Ubuntu `sudo apt-get install libssl-dev`. If
  OpenSSL lives elsewhere: `make OPENSSL_PREFIX=/path/to/openssl`.

### 2. `gtest/gtest.h: No such file or directory` (only for `make test`)

- **Cause:** Google Test is not installed. `make all` does not need it.
- **Fix:** macOS `brew install googletest`; Debian/Ubuntu `sudo apt-get install libgtest-dev pkg-config`.

### 3. Compiler errors about C++17 or warnings stopping the build

- **Cause:** the project builds with `-std=c++17 -Wall -Wextra -Wpedantic -Werror`; an old compiler
  or a newer one with new warnings can fail.
- **Fix:** use Apple clang 15+, clang 14+ or GCC 11+. Select one explicitly: `make CXX=g++`. If a
  newer compiler reports a new warning, please report it (CI builds with GCC and clang).

### 4. `make: *** No rule to make target` / stale objects after switching compilers or sanitizers

- **Fix:** `make clean`, then build again. Sanitizer targets (`make asan` etc.) do a clean rebuild
  themselves, so afterwards run `make clean && make all` to get normal binaries back.

## Connection problems

### 5. `fsclient: cannot connect to /tmp/minifs.sock: I/O error`

- **Symptom:** the client exits at once with status 1. For TCP/TLS: `cannot connect to HOST:PORT: I/O error (cannot reach HOST:PORT)`.
- **Cause:** no server is listening there: not started, crashed, a different socket path or port,
  or a firewall.
- **Fix:** start `./fsserver` (check its log says `listening on ...`) and make sure both sides
  use the same path or host and port. The default path is `/tmp/minifs.sock`; `MINIFS_SOCKET`
  changes the default for both programs. Remote: `nc -vz HOST PORT` shows whether the port is reachable.

### 6. `cannot listen address=... error="I/O error"` when starting the server

- **Symptom (TCP/TLS):** another process, usually an earlier `fsserver`, already uses the port.
  Check with `lsof -i :9090`. **Fix:** stop it or choose another `--port`.
- **Symptom (Unix socket):** the directory is not writable (permission denied) or does not exist.
  **Fix:** choose a path in a directory you can write, for example `./fsserver ~/minifs.sock`.
- A *stale socket file* left by a crashed server is **not** a problem: the server removes a stale
  socket at startup. Do not run two servers on the same socket path.

### 7. Permission denied on a Unix socket

- **Symptom:** `cannot connect to ...: I/O error` although the server is running.
- **Cause:** the client's user cannot access the socket file or its directory (the socket is owned by the user who started the server).
- **Fix:** run the client as the same user, or place the socket in a directory both users can
  enter and fix the permissions (`ls -l /path/to/minifs.sock`). Use TLS for access by other users or machines.

### 8. TLS handshake failures

The client says which check failed; the server logs `transport handshake failed ... reason=...`.

| Client message | Cause | Fix |
|---|---|---|
| `certificate verify failed; certificate verification: self-signed certificate in certificate chain` (or `unable to get local issuer certificate`) | `--ca-cert` is not the CA that signed the server certificate | pass the right `ca.pem` |
| `certificate verify failed; ... hostname mismatch` | the name you connect to is not in the server certificate | connect using a name or IP in the certificate (`gen_certs.sh -s DNS:fs.example.com -s IP:10.0.0.5` adds names), or set `--server-name` to a name that is in it |
| `certificate verify failed; ... certificate has expired` / `not yet valid` | wrong date on either machine, or an old certificate | regenerate with `gen_certs.sh -d 825`, and check clocks |
| `handshake ... failed: ... tlsv13 alert certificate required` | the server requires a client certificate and none was sent | add `--client-cert` and `--client-key` |
| `... tlsv1 alert unknown ca` / `bad certificate` | the server does not trust the client certificate's CA | use a client certificate issued by the CA given to the server as `--client-ca` |
| `handshake ... failed: I/O error` with server reason `wrong version number` | the client is not speaking TLS (a plain TCP or HTTP client on the TLS port), or the server is plain TCP | match `--transport` on both sides |
| server: `cannot set up TLS` | unreadable certificate or key, key does not match the certificate, or no `--client-ca` | read the `reason=` text; the key must be the one generated with the certificate; give `--client-ca` (or, for experiments only, `--allow-anonymous-clients`) |

Inspect a certificate with `openssl x509 -in certs/server.pem -noout -subject -dates -ext subjectAltName`
and test a chain with `openssl verify -CAfile certs/ca.pem certs/client-alice.pem`.

### 9. `Error: resource limit exceeded` right after connecting, or `timed out`

- **Cause:** the server is at its connection limit (`--max-connections`, default 64), or you were
  idle longer than `--idle-timeout` (300 s default on TCP/TLS) or a request stalled midway.
- **Fix:** close unused clients, raise `--max-connections`, or reconnect. `stats` shows
  `connections_active`, `connections_rejected`, `idle_timeouts` and `handshake_failures`.

## Working with the file system

### 10. `Error: current directory deleted`

- **Cause:** another client (or you from another session) removed your working directory.
- **Fix:** `cd /` (or any absolute path). Absolute-path commands keep working in the meantime.

### 11. `Error: not found` on `write`/`append`/`truncate`

- **Cause:** these require the file to exist.
- **Fix:** `touch <file>` first. `mkdir` also needs its parent directory to exist.

### 12. `Error: resource limit exceeded` on writes or creates

- **Cause:** a limit was hit: file 256 MiB, total file bytes 1 GiB, 65 536 entries in one
  directory, 1 000 000 inodes. Names are limited to 255 bytes and paths to 4096.
- **Fix:** delete data, split directories. `stats` shows `inodes` and `file_bytes`.

## Server start-up and data

### 13. Server will not start after a crash: `cannot recover the data directory ... stored data is corrupt`

```
ERROR cannot recover the data directory data_dir=minifs_data error="stored data is corrupt"
      detail="minifs_data/wal_00000000000000000001.log at offset 0: checksum mismatch before the end of the log"
ERROR refusing to start; fix or move the data directory
```

- **Cause:** recovery found damage that is not an ordinary interrupted write: a bad checksum with
  more data after it, a gap in the sequence numbers, or a damaged non-final log segment.
  (An ordinary crash only produces a torn last record, which is repaired automatically and
  logged as `recovered filesystem`.) Disk faults, a full disk during copying, or manual edits of
  the data directory are the usual causes.
- **Diagnose:** the `detail` names the file and byte offset. `ls -l minifs_data` shows
  `snapshot_<seq>.dat` and `wal_<seq>.log` files. Make a copy of the whole directory first.
- **Recovery options, from least to most data loss:**
  1. Restore the directory from a backup.
  2. If the damaged file is the newest snapshot, move it away: the server falls back to the older
     snapshot and replays the log (only works if the log from that point is intact).
  3. Move the damaged `wal_*.log` file (and any later ones) away and restart: the server recovers
     the state up to the newest valid snapshot and **loses every change after it**. Restart will
     only succeed if the remaining log segments are contiguous.
  4. Start fresh: `mv minifs_data minifs_data.bad`, then start the server (it creates an empty
     file system). Everything is lost, but the bad copy stays available for inspection.
- Never edit log files by hand; the checksums will (rightly) reject it.

### 14. `refusing to start` for any other reason, or the server starts empty

- **Cause:** `--memory-only` was used, or a different `--data-dir` (the default is `./minifs_data`
  relative to where the server was started).
- **Fix:** start the server from the same directory, or always pass `--data-dir /absolute/path`. The
  log line `recovered filesystem data_dir=... snapshot_seq=... log_records_replayed=...` confirms what was loaded;
  `created a new filesystem` means the directory was empty.

## Performance and memory

### 15. Writes are slow

- **Cause:** with `--sync full` (the default) every acknowledged change is flushed to the storage
  hardware; on macOS that is about 4 ms per write on the machine we measured (see
  [benchmark_results.md](benchmark_results.md)). Each client also waits for every reply before
  sending the next request.
- **Fix:** if losing the last moments on a power cut is acceptable, use `--sync fsync` (about 20 times
  faster on macOS) or `--sync none`; the data still survives a process crash. Run several clients
  concurrently: reads parallelise, but writes are serialised by design. A group-commit optimisation
  is not implemented.

### 16. Writes briefly pause every few seconds

- **Cause:** a checkpoint (snapshot) runs under the exclusive lock, and costs time in proportion to
  the size of the file system.
- **Fix:** lower the frequency with a larger `--checkpoint-every` / `--checkpoint-seconds`, at the
  price of a longer log to replay at start-up.

### 17. High memory use

- **Cause:** the whole file system, including all file contents, lives in memory (the limits
  allow up to 1 GiB of file data plus metadata), plus a thread per connection.
- **Fix:** check `stats` (`file_bytes`, `inodes`, `memory_peak_rss_bytes`), delete data, and keep
  `--max-connections` modest. The server is not intended for data sets larger than RAM.

## Still stuck?

Run the relevant demo to see the expected behaviour on your machine (`scripts/demo_local.sh`,
`scripts/demo_crash_recovery.sh`, `scripts/demo_remote_tls.sh`), run `make test`, and start the
server with `--log-level debug`.
