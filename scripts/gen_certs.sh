#!/usr/bin/env bash
# Generates a throwaway PKI for MiniFS TLS: a CA, a server certificate and client certificates.
# Usage: scripts/gen_certs.sh [-o DIR] [-d DAYS] [-n CLIENT]... [-s SAN]...
#   -o DIR     output directory (default: ./certs)
#   -d DAYS    validity in days (default: 825)
#   -n CLIENT  client name (CN); repeatable (default: one client named "client")
#   -s SAN     extra server subjectAltName, e.g. DNS:fs.example.com or IP:10.0.0.5; repeatable
#              (always included: DNS:localhost, IP:127.0.0.1, IP:::1)
# Private keys are mode 600. Works with OpenSSL and LibreSSL command line tools.
set -euo pipefail

out=certs; days=825; clients=(); sans=()
while getopts "o:d:n:s:h" opt; do
  case $opt in
    o) out=$OPTARG ;;
    d) days=$OPTARG ;;
    n) clients+=("$OPTARG") ;;
    s) sans+=("$OPTARG") ;;
    *) sed -n '2,10p' "$0"; exit 2 ;;
  esac
done
[ ${#clients[@]} -eq 0 ] && clients=(client)

OPENSSL=${OPENSSL:-openssl}
command -v "$OPENSSL" >/dev/null || { echo "gen_certs: openssl not found" >&2; exit 1; }
mkdir -p "$out"
umask 077
cd "$out"

san="DNS:localhost,IP:127.0.0.1,IP:::1"
for s in ${sans[@]+"${sans[@]}"}; do san="$san,$s"; done

# --- CA ---
"$OPENSSL" ecparam -name prime256v1 -genkey -noout -out ca.key
cat > ca.cnf <<CNF
[req]
distinguished_name = dn
x509_extensions = ext
prompt = no
[dn]
CN = MiniFS Test CA
[ext]
basicConstraints = critical,CA:TRUE,pathlen:0
keyUsage = critical,keyCertSign,cRLSign
subjectKeyIdentifier = hash
CNF
"$OPENSSL" req -new -x509 -key ca.key -days "$days" -config ca.cnf -out ca.pem


# --- server ---
cn_server=server
"$OPENSSL" ecparam -name prime256v1 -genkey -noout -out server.key
"$OPENSSL" req -new -key server.key -subj "/CN=$cn_server" -out server.csr
printf '%s\n' "basicConstraints=critical,CA:FALSE" "keyUsage=critical,digitalSignature" \
  "extendedKeyUsage=serverAuth" "subjectAltName=$san" > server.ext
"$OPENSSL" x509 -req -in server.csr -CA ca.pem -CAkey ca.key -CAcreateserial \
  -days "$days" -extfile server.ext -out server.pem 2>/dev/null
rm -f server.csr server.ext

# --- clients ---
for c in "${clients[@]}"; do
  case $c in *[!A-Za-z0-9._-]*|"") echo "gen_certs: bad client name '$c'" >&2; exit 2 ;; esac
  name=client-$c
  "$OPENSSL" ecparam -name prime256v1 -genkey -noout -out "$name.key"
  "$OPENSSL" req -new -key "$name.key" -subj "/CN=$c" -out "$name.csr"
  printf '%s\n' "basicConstraints=critical,CA:FALSE" "keyUsage=critical,digitalSignature" \
    "extendedKeyUsage=clientAuth" > "$name.ext"
  "$OPENSSL" x509 -req -in "$name.csr" -CA ca.pem -CAkey ca.key -CAcreateserial \
    -days "$days" -extfile "$name.ext" -out "$name.pem" 2>/dev/null
  rm -f "$name.csr" "$name.ext"
done
rm -f ca.cnf ca.srl
chmod 600 ./*.key
chmod 644 ./*.pem

echo "wrote to $out/: ca.pem server.{pem,key} $(for c in "${clients[@]}"; do printf 'client-%s.{pem,key} ' "$c"; done)"
echo "valid for $days days; the CA key (ca.key) can be deleted once all certificates are issued."
