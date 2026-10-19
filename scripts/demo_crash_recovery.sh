#!/bin/bash
# Crash recovery demonstration (MFS-085): build up data, kill -9 the server, look at what is on
# disk, restart, and show that every acknowledged operation is back.
# Usage (after `make all`, from the repository root):  scripts/demo_crash_recovery.sh
set -u
cd "$(dirname "$0")/.."
SERVER=./fsserver; CLIENT=./fsclient
[ -x "$SERVER" ] && [ -x "$CLIENT" ] || { echo "build first: make all" >&2; exit 2; }

WORK=$(mktemp -d /tmp/mfscrashdemoXXXXXX); SOCK="$WORK/demo.sock"; DATA="$WORK/data"; PID=""
cleanup() { [ -n "$PID" ] && kill -9 "$PID" 2>/dev/null; rm -rf "$WORK"; }
trap cleanup EXIT
say() { printf '\n\033[1m# %s\033[0m\n' "$*"; }
start_server() {
    : > "$WORK/server.log"; rm -f "$SOCK"   # a fresh log, and no stale socket from a killed server
    "$SERVER" --data-dir "$DATA" --sync full --checkpoint-every 5 --log-level info "$@" "$SOCK" > "$WORK/server.log" 2>&1 &
    PID=$!
    for _ in $(seq 1 100); do [ -S "$SOCK" ] && grep -q "listening on" "$WORK/server.log" && return 0; sleep 0.1; done
    echo "server did not start"; cat "$WORK/server.log"; exit 1
}
client() { printf '%s\n' "$@" | "$CLIENT" "$SOCK" 2>&1 | sed 's/^/      /'; }
show_disk() { ( cd "$DATA" && ls -l | awk 'NR>1 {printf "      %-28s %8s bytes\n", $NF, $5}' ); }

say "1. Start a persistent server (every commit fsynced, checkpoint every 5 mutations)"
start_server
echo "  data directory: $DATA"

say "2. Create data. Each 'OK' is an acknowledgement: the change is in the write-ahead log before we get it"
echo "  commands: mkdir /docs, mkdir /docs/reports, touch + write 3 files, mv, rm"
client "mkdir /docs" "mkdir /docs/reports" "touch /docs/a.txt" "write /docs/a.txt 'first file'" \
       "touch /docs/reports/q1.txt" "write /docs/reports/q1.txt 'Q1 numbers: 42'" \
       "touch /docs/tmp" "mv /docs/tmp /docs/b.txt" "write /docs/b.txt 'renamed and written'" \
       "touch /docs/junk" "rm /docs/junk" | tr '\n' ' '; echo

say "3. What is on disk now: snapshot files (checkpoints) and write-ahead log segments"
show_disk

say "4. CRASH: kill -9 the server (no shutdown code runs, no final checkpoint)"
kill -9 "$PID"; wait "$PID" 2>/dev/null; PID=""
echo "  server killed; stale socket file left behind: $([ -S "$SOCK" ] && echo yes || echo no) (the next start removes it)"
show_disk

say "5. Restart on the same data directory: the server recovers from snapshot + log"
start_server
grep -E "recovered|listening on" "$WORK/server.log" | sed 's/^/  server log: /'

say "6. Verify: everything that was acknowledged is back"
echo "  ls -l /docs:";             client "ls -l /docs"
echo "  read /docs/a.txt:";        client "read /docs/a.txt"
echo "  read /docs/reports/q1.txt:"; client "read /docs/reports/q1.txt"
echo "  read /docs/b.txt (was renamed from /docs/tmp):"; client "read /docs/b.txt"
echo "  the removed file stays removed:"; client "stat /docs/junk"

say "7. The recovered server keeps working and logging"
client "mkdir /docs/after-crash" "ls /docs"

want=$(printf 'a.txt\nafter-crash\nb.txt\nreports')
got=$(printf 'ls /docs\n' | "$CLIENT" "$SOCK" 2>&1)
kill -TERM "$PID"; wait "$PID" 2>/dev/null; PID=""
if [ "$got" = "$want" ]; then echo; echo "RESULT: all data recovered after kill -9"; else echo; echo "RESULT: MISMATCH"; echo "$got"; exit 1; fi
