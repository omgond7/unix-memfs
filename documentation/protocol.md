# MiniFS wire protocol (version 1)

The format implemented in [`include/minifs/protocol.h`](../include/minifs/protocol.h) and checked
byte for byte by the golden fixtures in [`data/golden/`](../data/golden) (generated independently
of the C++ encoder by [`scripts/gen_golden.py`](../scripts/gen_golden.py)). The protocol does not
depend on how bytes travel: a Unix domain socket, plain TCP and TLS all carry identical frames.

## Conventions

- **All integers are little-endian.** Nothing is ever copied from raw struct memory.
- `string`: `u16 length` + `length` bytes (UTF-8 by convention, not validated; at most 65535 bytes).
- `bytes`: `u32 length` + `length` raw bytes. Binary safe: may contain NUL.
- `time`: `i64` nanoseconds since the Unix epoch.
- `type`: `u8`, 0 = file, 1 = directory.
- Decoders check every length against the bytes actually present before allocating anything, and
  reject trailing bytes after a complete payload.

## Frame

```
Offset  Size  Field        Description
0       4     length       u32 - number of bytes after this field (= 8 + payload size)
4       2     version      u16 - protocol version (currently 1)
6       4     request_id   u32 - chosen by the client, echoed in the reply
10      2     opcode       u16
12      N     payload      opcode specific
```

`length` may not exceed **MAX_FRAME_SIZE = 16 MiB** (16 777 216). A peer that reads a larger value
does not read further: the server answers `ERR_FRAME_TOO_LARGE` (request id 0) and closes the
connection, because the stream can no longer be trusted. A frame with `length < 8` is an
`ERR_PROTOCOL_ERROR`; the stream is still in step, so the server answers and carries on.

## Opcodes

A request uses the opcode below. A successful response uses the same opcode with bit 15 set
(`opcode | 0x8000`). Any failure uses `0xFF` (ERROR).

| Opcode | Name | Request payload | Success response payload |
|---|---|---|---|
| 0x00 | HELLO | `u16 client_version` | HELLO_ACK (0x8000): `u16 negotiated_version` |
| 0x01 | PWD | - | `string path` |
| 0x02 | LS | `string path` (empty = working directory) | `u32 count`, count x `string name` (sorted) |
| 0x03 | LS_LONG | `string path` (empty = working directory) | `u32 count`, count x entry (below) |
| 0x04 | CD | `string path` | - |
| 0x05 | MKDIR | `string path` | - |
| 0x06 | TOUCH | `string path` | - |
| 0x07 | RM | `string path` | - |
| 0x08 | RM_RF | `string path` | - |
| 0x09 | STAT | `string path` | `u8 type`, `u64 size`, `u64 inode`, `time created`, `time modified` |
| 0x0A | WRITE | `string path`, `bytes data` | - |
| 0x0B | READ | `string path` | `bytes data` |
| 0x0C | APPEND | `string path`, `bytes data` | - |
| 0x0D | TRUNCATE | `string path` | - |
| 0x0E | MV | `string src`, `string dst` | - |
| 0x0F | STATS | - | `u32 count`, count x (`string name`, `string value`) |
| 0xFF | ERROR | (response only) | `u16 error_code`, `string message` |

LS_LONG entry: `string name`, `u8 type`, `u64 size` (files: bytes; directories: child count),
`time created`, `time modified`, `u64 inode`.

`WRITE`, `APPEND` and `TRUNCATE` need the file to exist (`touch` it first): `ERR_NOT_FOUND`
otherwise, `ERR_IS_A_DIRECTORY` for a directory. Relative paths resolve against the connection's
working directory, which `CD` changes and `PWD` reports.

`STATS` returns ordered name/value text pairs, so new figures can be added without changing the
format: uptime, request counts (read / mutation / error), request rates, connection counters
(accepted, active, rejected, handshake failures, idle timeouts), the transport in use, active
sessions, inode count, file bytes, peak memory and, on a persistent server, the WAL sequence
number, WAL size, last snapshot and checkpoint counters. Figures are those *before* the STATS
request itself is counted.

## Errors

`ERROR` carries the stable numeric `ErrorCode` ([`include/minifs/error_codes.h`](../include/minifs/error_codes.h))
and a human-readable message. The numeric values are part of the protocol and are never reassigned.

| Code | Name | Meaning |
|---:|---|---|
| 0 | OK | success |
| 1 | ERR_NOT_FOUND | path (or an intermediate component) does not exist |
| 2 | ERR_ALREADY_EXISTS | target exists (`mkdir`, `mv`) |
| 3 | ERR_NOT_A_DIRECTORY | a path component, `cd`/`ls` target or `mv` destination is a file |
| 4 | ERR_IS_A_DIRECTORY | `read`/`write`/`append`/`truncate` on a directory |
| 5 | ERR_NOT_EMPTY | `rm` of a non-empty directory |
| 6 | ERR_INVALID_PATH | empty path, NUL byte, `mv` into its own subtree |
| 7 | ERR_ROOT_PROTECTED | `rm`, `rm -rf` or `mv` of `/` |
| 8 | ERR_CWD_DELETED | this session's working directory was removed (by it or another client) |
| 9 / 10 | ERR_NAME_TOO_LONG / ERR_PATH_TOO_LONG | name > 255 bytes / path > 4096 bytes |
| 11 | ERR_IO_ERROR | server-side I/O failure (for example the log could not be written) |
| 12 | ERR_PROTOCOL_ERROR | unknown opcode, truncated or oversized field, trailing bytes, request before HELLO |
| 13 | ERR_VERSION_MISMATCH | frame version is not 1, or HELLO with `client_version` 0; the server then closes |
| 14 | ERR_FRAME_TOO_LARGE | `length` over 16 MiB, or a response too large to send |
| 15 | ERR_RESOURCE_LIMIT | file size, total size, directory size, inode count, `rm -rf` depth (256) or connection limit exceeded |
| 16 | ERR_PERMISSION | reserved |
| 17 | ERR_AUTH_REQUIRED | reserved |
| 18 | ERR_DATA_CORRUPT | stored data (WAL or snapshot) failed validation |
| 19 | ERR_TIMEOUT | an I/O deadline expired (idle connection, stalled frame, slow reader) |
| 255 | ERR_INTERNAL | unexpected server error |

An error reply echoes the request's `request_id`, except for frames the server could not parse
(request id 0).

## Version negotiation

1. Straight after connecting (and, for TLS, after the handshake) the client sends HELLO with the
   highest version it speaks, in a frame whose own `version` is 1.
2. The server replies HELLO_ACK with `min(client_version, 1)`, or ERROR (`ERR_VERSION_MISMATCH`)
   and closes.
3. Only then are other requests accepted; every later frame carries the negotiated version (1).

## Session behaviour

- One request is outstanding per connection; the server replies in order.
- Each connection has its own working directory, initially `/`.
- The server guards the filesystem with one global reader-writer lock: shared for read-only
  requests, exclusive for mutations.
- A client closing the connection ends its session without a reply.
- Over TCP/TLS the server also enforces deadlines: an idle connection is dropped after the idle
  timeout and a frame that stalls part-way is abandoned after 30 s. In both cases the server first
  sends `ERR_TIMEOUT`. A server at its connection limit answers a new connection with
  `ERR_RESOURCE_LIMIT` and closes it.

## Annotated exchanges

Every byte below is little-endian. Offsets within a frame: `length` 0-3, `version` 4-5,
`request_id` 6-9, `opcode` 10-11, payload from 12.

### 1. Handshake

Client to server, `HELLO`, request id 1, client version 1:

```
0a 00 00 00   length = 10  (8 header bytes after the length field + 2 payload bytes)
01 00         version = 1
01 00 00 00   request_id = 1
00 00         opcode = 0x0000 HELLO
01 00         payload: client_version = 1
```

Server to client, `HELLO_ACK` (opcode 0x8000), same request id, negotiated version 1:

```
0a 00 00 00  01 00  01 00 00 00  00 80  01 00
```

### 2. `mkdir /docs`

Request (id 2, opcode 0x0005, payload = `string "/docs"`):

```
0f 00 00 00   length = 15  (8 + 7)
01 00         version
02 00 00 00   request_id = 2
05 00         opcode = MKDIR
05 00         string length = 5
2f 64 6f 63 73   "/docs"
```

Success reply: no payload, opcode `0x0005 | 0x8000 = 0x8005`:

```
08 00 00 00  01 00  02 00 00 00  05 80
```

### 3. `ls /`

Request (id 3, opcode 0x0002, payload = `string "/"`):

```
0b 00 00 00  01 00  03 00 00 00  02 00  01 00 2f
```

Reply (opcode 0x8002, payload = `u32 count` then each name as a `string`), here two entries
`docs` and `readme`:

```
1a 00 00 00   length = 26
01 00  03 00 00 00  02 80
02 00 00 00   count = 2
04 00 64 6f 63 73             "docs"
06 00 72 65 61 64 6d 65       "readme"
```

### 4. An error: `mkdir /docs` again

The request is the same bytes as in exchange 2 but with request id 4. The reply uses opcode
`0x00FF`, error code 2 (`ERR_ALREADY_EXISTS`) and a message string:

```
1a 00 00 00   length = 26
01 00  04 00 00 00  ff 00
02 00                          error_code = 2
0e 00 61 6c 72 65 61 64 79 20 65 78 69 73 74 73     "already exists"
```

### 5. Binary data: `write /f` with the four bytes `00 01 ff 00`

This is the golden fixture [`data/golden/write_request.bin`](../data/golden/write_request.bin):

```
14 00 00 00  01 00  04 00 00 00  0a 00
02 00 2f 66                    string "/f"
04 00 00 00  00 01 ff 00       bytes, length 4 (NUL bytes are fine)
```

## Edge cases

| Case | Behaviour |
|---|---|
| Empty `string` / `bytes` | allowed: length 0, no bytes follow. An empty path to `ls`/`ls -l` means the working directory; for other commands it is `ERR_INVALID_PATH`. |
| `string` longer than 65535 | the encoder refuses it (nothing is sent) |
| Frame `length` > 16 MiB | `ERR_FRAME_TOO_LARGE`, the server stops reading and closes the connection |
| Frame `length` < 8 | `ERR_PROTOCOL_ERROR`, connection stays open |
| Declared field length beyond the frame | `ERR_PROTOCOL_ERROR` (checked before any allocation) |
| Bytes left over after a complete payload | `ERR_PROTOCOL_ERROR` |
| Unknown opcode | `ERR_PROTOCOL_ERROR` |
| Any request before HELLO | `ERR_PROTOCOL_ERROR` |
| A file larger than the frame limit | cannot be read or written in one request; reads that would not fit return `ERR_FRAME_TOO_LARGE`. The default file size limit is 256 MiB. |
| NUL bytes in a path | `ERR_INVALID_PATH` |

## Golden fixtures

[`data/golden/`](../data/golden) holds one fixture per message shape (HELLO request, pwd / ls /
ls -l / stat / error responses, write and mv requests). `tests/unit/test_golden_protocol.cpp`
checks that the C++ encoder produces exactly those bytes and that the decoder reads them back, so
a change to the wire format cannot go unnoticed. The fixtures are regenerated from an independent
Python implementation with `python3 scripts/gen_golden.py`.

## Protocol changelog

Version 1 is the only version. Deviations from the original design while implementing it:

| Change | Reason |
|---|---|
| `length` counts everything after itself, so it is `8 + payload` | one unambiguous rule |
| `STATS` (0x0F) added | runtime visibility (`stats` command) |
| `ERR_DATA_CORRUPT` (18) and `ERR_TIMEOUT` (19) added | persistence and network deadlines; added without reusing any value |
| `ERR_PERMISSION` (16) and `ERR_AUTH_REQUIRED` (17) reserved, unused | authentication happens in the TLS handshake, before any frame; there is no per-request authorisation |
| Server may send an unsolicited `ERROR` frame (request id 0) and close | connection limit reached, idle timeout, stalled frame |
