#!/bin/bash
# lint_io.sh — Checks for prohibited high-level file I/O APIs.
# Required by assignment SWFW_5S_05: persistence must use low-level POSIX calls.
#
# Prohibited: fopen, fclose, fread, fwrite, fprintf, fscanf, fgets, fputs,
#             FILE*, std::fstream/ifstream/ofstream, std::filesystem I/O functions
# Allowed:    open, read, write, pread, pwrite, fsync, fdatasync, close, rename,
#             lseek, ftruncate, fcntl, mkdir, unlink, stat, fstat
#
# Scope:      src/server, src/common, include/minifs
# Not scanned: src/client, tests, third_party
#
# Run from the repository root (make lint does this).

set -euo pipefail

SCAN_DIRS="src/server src/common include/minifs"

PROHIBITED_PATTERNS=(
    '\bfopen\b'
    '\bfclose\b'
    '\bfread\b'
    '\bfwrite\b'
    '\bfprintf\b'
    '\bfscanf\b'
    '\bfgets\b'
    '\bfputs\b'
    '\bFILE[[:space:]]*\*'
    '\bstd::fstream\b'
    '\bstd::ifstream\b'
    '\bstd::ofstream\b'
    '\bstd::filesystem::copy\b'
    '\bstd::filesystem::create_directory\b'
    '\bstd::filesystem::create_directories\b'
    '\bstd::filesystem::remove\b'
    '\bstd::filesystem::remove_all\b'
    '\bstd::filesystem::exists\b'
    '\bstd::filesystem::rename\b'
    '\bstd::filesystem::file_size\b'
    '\bstd::filesystem::resize_file\b'
)

FOUND_VIOLATIONS=0

for dir in $SCAN_DIRS; do
    [ -d "$dir" ] || continue

    for pattern in "${PROHIBITED_PATTERNS[@]}"; do
        MATCHES=$(grep -rnE "$pattern" "$dir" \
            --include='*.cpp' --include='*.h' --include='*.hpp' 2>/dev/null || true)
        [ -n "$MATCHES" ] || continue

        # grep output is "file:line:content"; drop lines whose content is a // comment.
        REAL_MATCHES=$(echo "$MATCHES" | grep -vE '^[^:]+:[0-9]+:[[:space:]]*//' || true)
        if [ -n "$REAL_MATCHES" ]; then
            echo "LINT ERROR: Prohibited I/O API found (pattern: $pattern):"
            echo "$REAL_MATCHES"
            echo ""
            FOUND_VIOLATIONS=1
        fi
    done
done

if [ "$FOUND_VIOLATIONS" -eq 1 ]; then
    echo "========================================="
    echo "LINT FAILED: Prohibited high-level I/O APIs detected."
    echo "Use low-level POSIX calls: open, read, write, pread, pwrite, fsync, close, rename."
    echo "========================================="
    exit 1
fi

echo "LINT PASSED: No prohibited I/O APIs found."
