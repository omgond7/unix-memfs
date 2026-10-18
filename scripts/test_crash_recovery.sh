#!/bin/bash
# Real crash tests for MiniFS persistence (MFS-063): kill -9 the actual fsserver
# process at various moments, restart it on the same data directory, and check
# with the actual fsclient that every acknowledged operation survived.
#
# Usage (from the repository root, after `make all`):  scripts/test_crash_recovery.sh
#   or: make crash-test
# Optional: KEEP=1 keeps the working directory for inspection.
#
# A process kill leaves the OS page cache intact, so this tests crash-consistency
# of the on-disk format and recovery logic, not power-loss durability of fsync
# (the in-process FaultIoEnv sweep in tests/unit covers torn writes at every
# I/O boundary).

set -u
cd "$(dirname "$0")/.."

SERVER=./fsserver
CLIENT=./fsclient
[ -x "$SERVER" ] && [ -x "$CLIENT" ] || { echo "build first: make all" >&2; exit 2; }

WORK=$(mktemp -d /tmp/mfscrashXXXXXX)
DATA="$WORK/data"
SOCK="$WORK/s.sock"
SERVER_PID=""
PASS=0
FAIL=0

cleanup() {
    [ -n "$SERVER_PID" ] && kill -9 "$SERVER_PID" 2>/dev/null
    if [ -n "${KEEP:-}" ]; then echo "kept $WORK"; else rm -rf "$WORK"; fi
}
trap cleanup EXIT

ok()   { PASS=$((PASS + 1)); echo "  PASS: $1"; }
bad()  { FAIL=$((FAIL + 1)); echo "  FAIL: $1"; }
check_eq() {   # description expected actual
    if [ "$2" = "$3" ]; then ok "$1"; else bad "$1"; echo "    expected: $(echo "$2" | head -c 300)"; echo "    actual:   $(echo "$3" | head -c 300)"; fi
}

start_server() {   # [extra server args...]
    : > "$WORK/server.out"
    "$SERVER" --data-dir "$DATA" "$@" "$SOCK" > "$WORK/server.out" 2>&1 &
    SERVER_PID=$!
    local i
    for i in $(seq 1 100); do
        grep -q "listening on" "$WORK/server.out" 2>/dev/null && return 0
        kill -0 "$SERVER_PID" 2>/dev/null || { echo "server died on start:"; cat "$WORK/server.out"; return 1; }
        sleep 0.05
    done
    echo "server did not start"; cat "$WORK/server.out"; return 1
}

kill9() {
    kill -9 "$SERVER_PID" 2>/dev/null
    wait "$SERVER_PID" 2>/dev/null
    SERVER_PID=""
}

stop_clean() {
    kill -TERM "$SERVER_PID" 2>/dev/null
    wait "$SERVER_PID" 2>/dev/null
    SERVER_PID=""
}

# Runs the given commands (one per argument) through a real fsclient.
fs() { printf '%s\n' "$@" | "$CLIENT" "$SOCK" 2>&1; }

# ---------------------------------------------------------------------------
echo "== KillAndRecover: kill -9 after acknowledged operations =="
rm -rf "$DATA"
start_server --sync full || exit 1
out=$(fs "mkdir /a" "mkdir /a/b" "touch /a/b/f" "write /a/b/f 'hello world'" "append /a/b/f '!'" \
         "mkdir /c" "mv /c /a/c" "touch /gone" "rm /gone")
check_eq "all 9 operations acknowledged" "$(printf 'OK\n%.0s' $(seq 1 9))" "$out"
kill9
start_server --sync full || exit 1
grep -q "recovered" "$WORK/server.out" && ok "server reports recovery" || bad "server reports recovery"
check_eq "directory tree survived"   "$(printf 'b\nc')"        "$(fs 'ls /a')"
check_eq "file contents survived"    "hello world!"           "$(fs 'read /a/b/f')"
check_eq "root listing survived"     "a"                      "$(fs 'ls /')"
check_eq "removed file stays removed" "Error: not found"      "$(fs 'stat /gone')"
check_eq "server keeps working"      "OK"                     "$(fs 'mkdir /after')"
stop_clean

# ---------------------------------------------------------------------------
echo "== MultipleKillCycles: kill, restart, add more, kill, ... =="
rm -rf "$DATA"
CYCLES=6
PER=8
start_server --sync fsync || exit 1
for c in $(seq 1 $CYCLES); do
    cmds=("mkdir /cycle$c")
    for n in $(seq 1 $PER); do cmds+=("touch /cycle$c/f$n"); done
    cmds+=("write /cycle$c/f1 'data from cycle $c'")
    fs "${cmds[@]}" > "$WORK/cycle$c.out"
    acked=$(grep -c '^OK$' "$WORK/cycle$c.out")
    [ "$acked" = $((PER + 2)) ] || bad "cycle $c: expected $((PER + 2)) acknowledgements, got $acked"
    kill9
    start_server --sync fsync || exit 1
    # Everything from this and all earlier cycles must be present after each crash.
    for p in $(seq 1 $c); do
        got=$(fs "ls /cycle$p" | wc -l | tr -d ' ')
        [ "$got" = "$PER" ] || bad "after crash $c: /cycle$p has $got entries, expected $PER"
        [ "$(fs "read /cycle$p/f1")" = "data from cycle $p" ] || bad "after crash $c: /cycle$p/f1 contents wrong"
    done
done
check_eq "all $CYCLES cycles retained" "$CYCLES" "$(fs 'ls /' | wc -l | tr -d ' ')"
stop_clean
start_server --sync fsync || exit 1     # a clean shutdown (final snapshot) and restart agree too
check_eq "state identical after a clean restart" "$CYCLES" "$(fs 'ls /' | wc -l | tr -d ' ')"
stop_clean
ok "completed $CYCLES kill/restart cycles"

# ---------------------------------------------------------------------------
echo "== KillDuringHeavyLoad: kill -9 while 4 clients hammer the server =="
rm -rf "$DATA"
CLIENTS=4
start_server --sync fsync --checkpoint-every 150 || exit 1   # checkpoints happen during the load too
pids=""
for i in $(seq 1 $CLIENTS); do
    ( echo "mkdir /w$i"; for n in $(seq 1 3000); do echo "touch /w$i/f$n"; done ) \
        | "$CLIENT" "$SOCK" > "$WORK/load$i.out" 2> "$WORK/load$i.err" &
    pids="$pids $!"
done
sleep 1.5
kill9
for p in $pids; do wait "$p" 2>/dev/null; done

total_acked=0
for i in $(seq 1 $CLIENTS); do
    a=$(grep -c '^OK$' "$WORK/load$i.out")
    total_acked=$((total_acked + a))
done
echo "  clients were acknowledged $total_acked operations before the crash"
[ "$total_acked" -gt 100 ] && ok "the load was real ($total_acked acknowledged operations)" || bad "too little load before the kill ($total_acked)"

start_server --sync fsync || { bad "server failed to recover after kill under load"; exit 1; }
ok "server recovered after kill under load"
grep -q "recovered" "$WORK/server.out" && ok "recovery message present" || bad "recovery message present"
for i in $(seq 1 $CLIENTS); do
    acked=$(grep -c '^OK$' "$WORK/load$i.out")          # includes the mkdir
    files_acked=$((acked - 1)); [ "$files_acked" -lt 0 ] && files_acked=0
    have=$(fs "ls /w$i" | wc -l | tr -d ' ')
    # Each client has at most one request in flight when the server dies: that one
    # may or may not have been committed. Everything acknowledged must be there.
    if [ "$have" -ge "$files_acked" ] && [ "$have" -le $((files_acked + 1)) ]; then
        ok "client $i: $files_acked acknowledged files, $have present"
    else
        bad "client $i: $files_acked acknowledged files but $have present"
    fi
    # Every file that is there is one of the touched names, with no duplicates or garbage.
    names=$(fs "ls /w$i")
    dup=$(echo "$names" | sort | uniq -d | wc -l | tr -d ' ')
    junk=$(echo "$names" | grep -vc '^f[0-9][0-9]*$')
    [ "$dup" = 0 ] && [ "$junk" = 0 ] && ok "client $i: listing is well-formed" || bad "client $i: malformed listing"
done
check_eq "server accepts new work after recovery" "OK" "$(fs 'mkdir /post_crash')"
stop_clean
start_server --sync fsync || exit 1
[ "$(fs 'stat /post_crash' | grep -c 'type: directory')" = 1 ] && ok "post-crash mkdir persisted" || bad "post-crash mkdir persisted"
stop_clean

# ---------------------------------------------------------------------------
echo "== Refuses to start on a damaged log =="
rm -rf "$DATA"
start_server --sync fsync || exit 1
fs "mkdir /a" "mkdir /b" "mkdir /c" "mkdir /d" > /dev/null
kill9
rm -f "$SOCK"     # kill -9 leaves the old socket file behind; this test needs a clean slate
# Flip a byte inside the first log record, with later records after it.
wal=$(ls "$DATA"/wal_*.log | head -1)
printf '\377' | dd of="$wal" bs=1 seek=22 count=1 conv=notrunc 2>/dev/null
# Keep only the initial (sequence 0) snapshot so recovery has to read the damaged log.
for s in "$DATA"/snapshot_*.dat; do case "$s" in *0000000000000000000.dat) ;; *) rm -f "$s";; esac; done
"$SERVER" --data-dir "$DATA" --sync fsync "$SOCK" > "$WORK/damaged.out" 2>&1 &
dpid=$!
wait "$dpid"; code=$?
check_eq "exit status is non-zero" "1" "$code"
grep -q "refusing to start" "$WORK/damaged.out" && ok "explains that it refuses to start" || bad "explains that it refuses to start"
[ ! -S "$SOCK" ] && ok "never opened the socket" || bad "never opened the socket"

echo
echo "crash recovery: $PASS passed, $FAIL failed"
[ "$FAIL" = 0 ]
