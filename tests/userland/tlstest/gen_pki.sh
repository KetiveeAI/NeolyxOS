#!/bin/bash
#
# tlstest - make a throwaway test PKI for the local TLS server:
#   root CA (ECDSA P-256) -> intermediate CA -> server certificate for
#   IP 10.0.2.2 and DNS tls-test.neolyx (QEMU's address for the host).
# Shaped like web PKI certificates so lib/nxtls's rules accept them
# (critical basicConstraints on CAs, SKI/AKI, serverAuth EKU on the leaf).
#
# Usage: gen_pki.sh [--if-needed] OUTDIR
# Writes OUTDIR/{root.pem, chain.pem (leaf + intermediate), server.key}.
# --if-needed keeps an existing PKI that is valid for 2 more days, so a
# running tls_server.py stays usable across rebuilds (build_all.sh cleans
# every program first). The keys are test-only and never committed.
#
# Copyright (c) 2025 KetiveeAI
# SPDX-License-Identifier: MIT

set -euo pipefail
IF_NEEDED=0
if [ "${1:-}" = "--if-needed" ]; then IF_NEEDED=1; shift; fi
OUT="${1:?usage: gen_pki.sh [--if-needed] OUTDIR}"
command -v openssl >/dev/null || { echo "gen_pki.sh: openssl not found" >&2; exit 1; }

if [ "$IF_NEEDED" -eq 1 ] && [ -f "$OUT/root.pem" ] && [ -f "$OUT/chain.pem" ] && [ -f "$OUT/server.key" ] &&
   openssl x509 -checkend 172800 -noout -in "$OUT/root.pem" >/dev/null 2>&1 &&
   openssl x509 -checkend 172800 -noout -in "$OUT/chain.pem" >/dev/null 2>&1; then
    exit 0
fi
rm -rf "$OUT"
mkdir -p "$OUT"
cd "$OUT"

key() { openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out "$1" 2>/dev/null; }

key root.key
openssl req -x509 -new -key root.key -sha256 -days 30 -subj "/CN=NeolyxOS tlstest Root" \
    -addext "basicConstraints=critical,CA:TRUE" \
    -addext "keyUsage=critical,keyCertSign,cRLSign" \
    -addext "subjectKeyIdentifier=hash" -out root.pem 2>/dev/null

key int.key
openssl req -new -key int.key -subj "/CN=NeolyxOS tlstest Intermediate" -out int.csr 2>/dev/null
cat > int.ext <<EXT
basicConstraints=critical,CA:TRUE,pathlen:0
keyUsage=critical,keyCertSign,cRLSign
subjectKeyIdentifier=hash
authorityKeyIdentifier=keyid
EXT
openssl x509 -req -in int.csr -CA root.pem -CAkey root.key -CAcreateserial -sha256 -days 30 \
    -extfile int.ext -out int.pem 2>/dev/null

key server.key
openssl req -new -key server.key -subj "/CN=tls-test.neolyx" -out server.csr 2>/dev/null
cat > server.ext <<EXT
basicConstraints=critical,CA:FALSE
keyUsage=critical,digitalSignature
extendedKeyUsage=serverAuth
subjectAltName=IP:10.0.2.2,DNS:tls-test.neolyx
subjectKeyIdentifier=hash
authorityKeyIdentifier=keyid
EXT
openssl x509 -req -in server.csr -CA int.pem -CAkey int.key -CAcreateserial -sha256 -days 30 \
    -extfile server.ext -out server.pem 2>/dev/null

cat server.pem int.pem > chain.pem
rm -f root.key int.key int.csr server.csr int.ext server.ext ./*.srl
echo "gen_pki.sh: test PKI in $OUT"
