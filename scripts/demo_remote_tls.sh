#!/bin/bash
# Secure remote demonstration (MFS-086): generate certificates, serve over TCP+TLS with mutual
# authentication, use the filesystem from two authenticated clients, and show unauthenticated
# or untrusted clients being refused.
# Usage (after `make all`, from the repository root):  scripts/demo_remote_tls.sh
set -u
cd "$(dirname "$0")/.."
SERVER=./fsserver; CLIENT=./fsclient
[ -x "$SERVER" ] && [ -x "$CLIENT" ] || { echo "build first: make all" >&2; exit 2; }

WORK=$(mktemp -d /tmp/mfsremotedemoXXXXXX); PID=""
cleanup() { [ -n "$PID" ] && kill -TERM "$PID" 2>/dev/null && wait "$PID" 2>/dev/null; rm -rf "$WORK"; }
trap cleanup EXIT
say() { printf '\n\033[1m# %s\033[0m\n' "$*"; }
PORT=$(python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1]);s.close()')
C="$WORK/certs"

say "1. Generate a private CA, a server certificate and two client certificates"
scripts/gen_certs.sh -o "$C" -n alice -n bob | sed 's/^/  /'
echo "  The CA signs everything. The server certificate names localhost / 127.0.0.1 / ::1;"
echo "  each client certificate's Common Name (alice, bob) becomes that client's identity."
echo "  A second, unrelated CA stands in for an attacker:"
scripts/gen_certs.sh -o "$WORK/evil" -n mallory | sed 's/^/  /'

say "2. Start the server with TLS: it needs its certificate, its key, and the CA that clients must chain to"
"$SERVER" --memory-only --transport tls --bind 127.0.0.1 --port "$PORT" \
    --cert "$C/server.pem" --key "$C/server.key" --client-ca "$C/ca.pem" --log-level info > "$WORK/server.log" 2>&1 &
PID=$!
for _ in $(seq 1 100); do grep -q "listening on" "$WORK/server.log" && break; sleep 0.1; done
grep "listening on" "$WORK/server.log" | sed 's/^/  server log: /'

tls() { # cert-dir name, then commands from stdin
    local dir=$1 name=$2 ca=${3:-$C/ca.pem}
    "$CLIENT" --transport tls --host localhost --port "$PORT" --ca-cert "$ca" \
        --client-cert "$dir/client-$name.pem" --client-key "$dir/client-$name.key" 2>&1
}

say "3. Client 'alice' connects. TLS handshake: the client checks the server's certificate against the CA"
echo "   and hostname; the server checks alice's certificate against its client CA (mutual TLS)."
printf '%s\n' "mkdir /shared" "touch /shared/hello.txt" "write /shared/hello.txt 'written over TLS by alice'" "ls -l /shared" | tls "$C" alice | sed 's/^/  alice: /'

say "4. Client 'bob' (a different certificate) sees alice's data - one shared filesystem"
printf '%s\n' "ls /shared" "read /shared/hello.txt" "append /shared/hello.txt ' + bob'" "read /shared/hello.txt" | tls "$C" bob | sed 's/^/  bob:   /'

say "5. The server knows who is who (identity comes from the verified certificate, not from the client's say-so)"
grep -E "identity=" "$WORK/server.log" | sed 's/^[^ ]* //' | head -4 | sed 's/^/  server log: /'

refused() { # description, output
    case $2 in *shared*|*hello*) echo "  UNEXPECTED: $1 was served"; BAD=1 ;; *) echo "  refused: $1"; echo "$2" | head -2 | sed 's/^/           /' ;; esac
}
BAD=0
say "6. Everything below must be refused"
out=$(printf 'ls /\n' | "$CLIENT" --transport tls --host localhost --port "$PORT" --ca-cert "$C/ca.pem" 2>&1)
refused "a client with NO certificate" "$out"
out=$(printf 'ls /\n' | tls "$WORK/evil" mallory)
refused "a client whose certificate comes from a different CA" "$out"
out=$(printf 'ls /\n' | "$CLIENT" --transport tls --host localhost --port "$PORT" --ca-cert "$WORK/evil/ca.pem" \
        --client-cert "$C/client-alice.pem" --client-key "$C/client-alice.key" 2>&1)
refused "alice, but she does not trust the server's CA (a man-in-the-middle would look like this)" "$out"
out=$(printf 'ls /\n' | "$CLIENT" --transport tls --host 127.0.0.1 --server-name wrong.example --port "$PORT" --ca-cert "$C/ca.pem" \
        --client-cert "$C/client-alice.pem" --client-key "$C/client-alice.key" 2>&1)
refused "alice connecting to a server whose name does not match its certificate" "$out"
out=$(printf 'ls /\n' | "$CLIENT" --transport tcp --host 127.0.0.1 --port "$PORT" 2>&1)
refused "a plain-text (non-TLS) client" "$out"

say "7. The server is unharmed by all that, and still serves alice"
printf 'ls /shared\n' | tls "$C" alice | sed 's/^/  alice: /'
grep -E "handshake|reject|refus" "$WORK/server.log" | sed 's/^[^ ]* //' | head -5 | sed 's/^/  server log: /'

say "8. Clean shutdown"
kill -TERM "$PID"; wait "$PID" 2>/dev/null; echo "  fsserver exited with status $?"; PID=""
[ "$BAD" = 0 ] && echo && echo "RESULT: authenticated clients served, all others refused" || { echo "RESULT: FAILED"; exit 1; }
