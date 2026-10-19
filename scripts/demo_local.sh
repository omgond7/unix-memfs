#!/bin/bash
# Local multi-client demonstration (MFS-084): one server, two clients over a Unix domain socket,
# showing a shared filesystem with independent working directories and every basic command.
# Usage (after `make all`, from the repository root):  scripts/demo_local.sh
set -u
cd "$(dirname "$0")/.."
SERVER=./fsserver; CLIENT=./fsclient
[ -x "$SERVER" ] && [ -x "$CLIENT" ] || { echo "build first: make all" >&2; exit 2; }

WORK=$(mktemp -d /tmp/mfsdemoXXXXXX); SOCK="$WORK/demo.sock"; SERVER_PID=""
cleanup() { [ -n "$SERVER_PID" ] && kill -TERM "$SERVER_PID" 2>/dev/null && wait "$SERVER_PID" 2>/dev/null; rm -rf "$WORK"; }
trap cleanup EXIT

say()  { printf '\n\033[1m# %s\033[0m\n' "$*"; }
# A real interactive client keeps its working directory between commands; one process per command
# does not. This runs the commands in ONE client process and shows the transcript.
shell() { # name, commands...
    local who=$1; shift
    local c out
    out=$(printf '%s\n' "$@" | "$CLIENT" "$SOCK" 2>&1)
    # pair each command with its output block by replaying them one reply at a time is not
    # possible over a pipe, so print the commands, then the combined output
    printf '  %s runs:' "$who"; for c in "$@"; do printf ' [%s]' "$c"; done; printf '\n'
    printf '%s\n' "$out" | sed 's/^/      /'
}

say "Start the server (memory-only, on a Unix domain socket)"
"$SERVER" --memory-only --log-level warn "$SOCK" > "$WORK/server.log" 2>&1 &
SERVER_PID=$!
for _ in $(seq 1 50); do [ -S "$SOCK" ] && break; sleep 0.1; done
[ -S "$SOCK" ] || { echo "server did not start"; cat "$WORK/server.log"; exit 1; }
echo "  fsserver running as pid $SERVER_PID, socket $SOCK"

say "Client 1 builds a small tree: mkdir, touch, write, append, ls, ls -l, stat, read"
shell "client 1" "pwd" "mkdir /projects" "mkdir /projects/alpha" "mkdir /scratch" \
    "touch /projects/alpha/notes.txt" "write /projects/alpha/notes.txt 'hello from client 1'" \
    "append /projects/alpha/notes.txt ' (and more)'" "ls /" "ls -l /projects/alpha" \
    "stat /projects/alpha/notes.txt" "read /projects/alpha/notes.txt"

say "Client 2 is a different connection: it sees client 1's changes immediately (shared filesystem)"
shell "client 2" "ls /" "ls /projects/alpha" "read /projects/alpha/notes.txt"

say "Working directories are per client: client 1 does cd /projects, client 2 does cd /scratch"
shell "client 1" "cd /projects" "pwd" "ls"
shell "client 2" "cd /scratch" "pwd" "touch scratch.txt" "ls"
echo "  (each line above ran in its own client process; within one client 'cd' persists, and a"
echo "   cd in one client never moves the other)"

say "Both clients are connected at the same time, with different working directories"
{ printf 'cd /projects\npwd\nls\n'; sleep 1; printf 'pwd\n'; } | "$CLIENT" "$SOCK" 2>&1 | sed 's/^/  client A: /' &
A=$!
sleep 0.3
printf 'cd /scratch\npwd\nls\ntouch /projects/from-b\n' | "$CLIENT" "$SOCK" 2>&1 | sed 's/^/  client B: /'
wait $A

say "Removing things: mv, truncate, rm, rm -rf (and the protection of /)"
shell "client 2" "mv /projects/from-b /projects/renamed" "truncate /projects/alpha/notes.txt" \
    "read /projects/alpha/notes.txt" "rm /projects/renamed" "rm /projects" "rm -rf /projects" "ls /" "rm -rf /"

say "Server statistics (the 'stats' command)"
shell "client 1" "stats" | grep -E "requests_total|requests_mutation|connections_accepted|inodes|persistence"

say "Clean shutdown (SIGTERM)"
kill -TERM "$SERVER_PID"; wait "$SERVER_PID" 2>/dev/null; echo "  fsserver exited with status $?"; SERVER_PID=""
[ -S "$SOCK" ] && echo "  socket file still present (unexpected)" || echo "  socket file removed"
echo; echo "demo finished"
