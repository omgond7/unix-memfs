#!/bin/bash
# End-to-end test of the network transports with the real binaries: certificates from
# scripts/gen_certs.sh, fsserver --transport tls, fsclient --transport tls (mTLS), plus the
# cases that must be refused. Usage (after `make all`):  scripts/test_remote.sh   or: make remote-test
set -u
cd "$(dirname "$0")/.."

SERVER=./fsserver
CLIENT=./fsclient
[ -x "$SERVER" ] && [ -x "$CLIENT" ] || { echo "build first: make all" >&2; exit 2; }

WORK=$(mktemp -d /tmp/mfsremoteXXXXXX)
PID=""
PASS=0; FAIL=0
cleanup() { [ -n "$PID" ] && kill -9 "$PID" 2>/dev/null; [ -n "${KEEP:-}" ] && echo "kept $WORK" || rm -rf "$WORK"; }
trap cleanup EXIT
ok()  { PASS=$((PASS + 1)); echo "  PASS: $1"; }
bad() { FAIL=$((FAIL + 1)); echo "  FAIL: $1"; }
check_eq() { if [ "$2" = "$3" ]; then ok "$1"; else bad "$1"; echo "    expected: $2"; echo "    actual:   $3"; fi; }

# A free port: ask the kernel, then release it.
PORT=$(python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1]);s.close()')

C="$WORK/certs"
scripts/gen_certs.sh -o "$C" -n alice -n bob >/dev/null || { echo "gen_certs failed"; exit 1; }
# A second, unrelated CA whose client certificate must be refused.
scripts/gen_certs.sh -o "$WORK/other" -n mallory >/dev/null || exit 1

start_server() {   # extra args...
    "$SERVER" --memory-only --transport tls --bind 127.0.0.1 --port "$PORT" \
        --cert "$C/server.pem" --key "$C/server.key" --client-ca "$C/ca.pem" "$@" > "$WORK/server.out" 2>&1 &
    PID=$!
    for _ in $(seq 1 100); do grep -q "listening on" "$WORK/server.out" 2>/dev/null && return 0; kill -0 "$PID" 2>/dev/null || break; sleep 0.1; done
    echo "server failed to start:"; cat "$WORK/server.out"; return 1
}
tls_client() {   # cert-name, commands...
    local who=$1; shift
    printf '%s\n' "$@" | "$CLIENT" --transport tls --host localhost --port "$PORT" --ca-cert "$C/ca.pem" \
        --client-cert "$C/client-$who.pem" --client-key "$C/client-$who.key" 2>&1
}

echo "== mTLS: authenticated clients share one filesystem =="
start_server --log-level info || exit 1
check_eq "alice mkdir"            "OK"         "$(tls_client alice 'mkdir /shared')"
check_eq "bob sees alice's dir"   "shared"     "$(tls_client bob 'ls /')"
check_eq "bob writes"             "OK
OK"                                            "$(tls_client bob 'touch /shared/f' "write /shared/f 'over tls'")"
check_eq "alice reads bob's file" "over tls"   "$(tls_client alice 'read /shared/f')"
grep -q "identity=alice\|identity.*alice" "$WORK/server.out" && ok "server logs alice's identity" || bad "server logs alice's identity"

echo "== refusals =="
out=$(printf 'ls /\n' | "$CLIENT" --transport tls --host localhost --port "$PORT" --ca-cert "$C/ca.pem" 2>&1)
case $out in *rror*|*ailed*|*annot*) ok "client without a certificate is refused";; *) bad "client without a certificate is refused"; echo "    $out";; esac
out=$(printf 'ls /\n' | "$CLIENT" --transport tls --host localhost --port "$PORT" --ca-cert "$C/ca.pem" \
        --client-cert "$WORK/other/client-mallory.pem" --client-key "$WORK/other/client-mallory.key" 2>&1)
case $out in *shared*) bad "client from another CA is refused";; *) ok "client from another CA is refused";; esac
out=$(printf 'ls /\n' | "$CLIENT" --transport tls --host localhost --port "$PORT" --ca-cert "$WORK/other/ca.pem" \
        --client-cert "$C/client-alice.pem" --client-key "$C/client-alice.key" 2>&1)
case $out in *shared*) bad "client distrusting the server's CA refuses to connect";; *) ok "client distrusting the server's CA refuses to connect";; esac
out=$(printf 'ls /\n' | "$CLIENT" --transport tls --host 127.0.0.1 --server-name wrong.example --port "$PORT" --ca-cert "$C/ca.pem" \
        --client-cert "$C/client-alice.pem" --client-key "$C/client-alice.key" 2>&1)
case $out in *shared*) bad "wrong server name is refused";; *) ok "wrong server name is refused";; esac
out=$(printf 'ls /\n' | "$CLIENT" --transport tcp --host 127.0.0.1 --port "$PORT" 2>&1)
case $out in *shared*) bad "plain TCP client cannot read through the TLS port";; *) ok "plain TCP client cannot read through the TLS port";; esac
check_eq "server survived all of that" "shared" "$(tls_client alice 'ls /')"
kill -TERM "$PID"; wait "$PID" 2>/dev/null; PID=""

echo "== startup refuses bad certificate configuration =="
"$SERVER" --memory-only --transport tls --bind 127.0.0.1 --port "$PORT" --cert "$C/server.pem" --key "$C/client-alice.key" \
    --client-ca "$C/ca.pem" > "$WORK/bad.out" 2>&1; rc=$?
[ $rc -ne 0 ] && ok "mismatched key/certificate: exit $rc" || bad "mismatched key/certificate must not start"
"$SERVER" --memory-only --transport tls --bind 127.0.0.1 --port "$PORT" --cert "$C/server.pem" --key "$C/server.key" > "$WORK/bad2.out" 2>&1; rc=$?
[ $rc -ne 0 ] && ok "no --client-ca and no --allow-anonymous-clients: exit $rc" || bad "must not start without client CA"

echo "== plain TCP transport =="
"$SERVER" --memory-only --transport tcp --bind 127.0.0.1 --port "$PORT" > "$WORK/tcp.out" 2>&1 &
PID=$!
for _ in $(seq 1 100); do grep -q "listening on" "$WORK/tcp.out" && break; sleep 0.1; done
check_eq "tcp client works" "OK" "$(printf 'mkdir /t\n' | "$CLIENT" --transport tcp --host 127.0.0.1 --port "$PORT" 2>&1)"
grep -qi "NOT encrypted" "$WORK/tcp.out" && ok "server warns that plain TCP is unencrypted" || bad "plain TCP warning"
kill -TERM "$PID"; wait "$PID" 2>/dev/null; PID=""

echo
echo "passed: $PASS  failed: $FAIL"
[ "$FAIL" -eq 0 ]
