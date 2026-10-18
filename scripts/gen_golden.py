#!/usr/bin/env python3
"""Regenerates data/golden/*.bin, independent of the C++ encoder.

Frame = u32 length | u16 version | u32 request_id | u16 opcode | payload,
all little-endian, length = 8 + len(payload). Run from the repository root.
Changing a fixture is a wire-format change: update docs/protocol.md too.
"""
import os
import struct

OUT = os.path.join("data", "golden")


def u16(v): return struct.pack("<H", v)
def u32(v): return struct.pack("<I", v)
def u64(v): return struct.pack("<Q", v)
def i64(v): return struct.pack("<q", v)
def string(s): b = s.encode(); return u16(len(b)) + b
def blob(b): return u32(len(b)) + b


def frame(request_id, opcode, payload=b"", version=1):
    body = u16(version) + u32(request_id) + u16(opcode) + payload
    return u32(len(body)) + body


FIXTURES = {
    # HELLO request, client version 1
    "hello_request.bin": frame(1, 0x0000, u16(1)),
    # pwd response: "/"
    "pwd_response.bin": frame(2, 0x8001, string("/")),
    # ls response: ["a", "bc"]
    "ls_response.bin": frame(3, 0x8002, u32(2) + string("a") + string("bc")),
    # write request: path "/f", data 00 01 FF 00
    "write_request.bin": frame(4, 0x000A, string("/f") + blob(bytes([0, 1, 255, 0]))),
    # error response: ERR_NOT_FOUND (1), "not found"
    "error_response.bin": frame(5, 0x00FF, u16(1) + string("not found")),
    # stat response: directory, size 3, inode 7, created 1s, modified 2s (ns since epoch)
    "stat_response.bin": frame(
        6, 0x8009, bytes([1]) + u64(3) + u64(7) + i64(1_000_000_000) + i64(2_000_000_000)),
    # mv request: "/a" -> "/b"
    "mv_request.bin": frame(7, 0x000E, string("/a") + string("/b")),
    # ls -l response: one file entry "f", size 5, inode 9, created 1s, modified 3s
    "ls_long_response.bin": frame(
        8, 0x8003,
        u32(1) + string("f") + bytes([0]) + u64(5) + i64(1_000_000_000) + i64(3_000_000_000) + u64(9)),
}

if __name__ == "__main__":
    os.makedirs(OUT, exist_ok=True)
    for name, data in FIXTURES.items():
        with open(os.path.join(OUT, name), "wb") as f:
            f.write(data)
        print(f"{name}: {len(data)} bytes")
