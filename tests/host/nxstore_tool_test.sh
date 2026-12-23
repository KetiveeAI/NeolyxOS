#!/usr/bin/env bash
#
# Host test for sdk/tools/nxstore: build a small store with throwaway keys,
# check it, then break it in the ways a server or a careless release could.
#
# Usage: tests/host/nxstore_tool_test.sh   (run by scripts/run_host_tests.sh)
#
# Copyright (c) 2025-2026 KetiveeAI

set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
NXPKG="$ROOT/sdk/tools/nxpkg/nxpkg"
NXSTORE="$ROOT/sdk/tools/nxstore/nxstore"
make -s -f "$ROOT/sdk/package.mk" -C "$ROOT/sdk" nxpkg-tool nxstore-tool || { echo "RESULT: FAIL (build)"; exit 1; }

W="$(mktemp -d)"
trap 'rm -rf "$W"' EXIT
cd "$W" || exit 1
CHECKS=0 FAILS=0
ok()  { CHECKS=$((CHECKS + 1)); local what="$1"; shift
        "$@" > out.txt 2>&1 || { FAILS=$((FAILS + 1)); echo "[NXSTORE] FAIL $what"; sed 's/^/    /' out.txt; }; }
no()  { CHECKS=$((CHECKS + 1)); local what="$1" want="$2"; shift 2
        if "$@" > out.txt 2>&1 || ! grep -q -- "$want" out.txt; then
            FAILS=$((FAILS + 1)); echo "[NXSTORE] FAIL $what (expected a refusal with '$want')"; sed 's/^/    /' out.txt; fi; }
said(){ CHECKS=$((CHECKS + 1)); grep -q -- "$2" out.txt || { FAILS=$((FAILS + 1)); echo "[NXSTORE] FAIL $1"; }; }

# A smallest NeolyxOS program: static ELF64, one segment
python3 - <<'PY'
import struct
size = 200
h = b"\x7fELF\x02\x01\x01" + bytes(9) + struct.pack("<HHIQQQIHHHHHH", 2, 62, 1, 0x400000, 64, 0, 0, 64, 56, 1, 0, 0, 0)
p = struct.pack("<IIQQQQQQ", 1, 5, 0, 0x400000, 0, size, size, 0x1000)
open("prog", "wb").write((h + p).ljust(size, b"\0"))
PY

# make_app NAME VERSION ID KEY: NAME-VERSION.nxpkg signed by KEY
make_app() {
    rm -rf "$1.app" unsigned.nxpkg
    mkdir -p "$1.app/bin" "$1.app/resources"
    cp prog "$1.app/bin/app"
    printf 'icon of %s' "$1" > "$1.app/resources/i.nxi"
    printf '{"name":"%s","version":"%s","bundle_id":"%s","category":"Utilities","binary":"bin/app","icon":"resources/i.nxi","permissions":[]}' \
        "$1" "$2" "$3" > "$1.app/manifest.npa"
    "$NXPKG" pack "$1.app" -o unsigned.nxpkg > /dev/null && "$NXPKG" sign unsigned.nxpkg -k "$4" -o "$1-$2.nxpkg" > /dev/null
}

mkdir -p k roots v1
( cd k && for n in root catalogue release stranger; do "$NXPKG" keygen "$n" > /dev/null; done )
cp k/root.pub roots/
make_app Zeta 1.0.0 org.neolyx.test.zeta k/release.key || { echo "RESULT: FAIL (packages)"; exit 1; }
make_app Alpha 1.2.0 org.neolyx.test.alpha k/release.key
make_app Foreign 1.0.0 org.neolyx.test.foreign k/stranger.key
cat > keys.txt <<'T'
# role state name file
catalogue active test-catalogue k/catalogue.pub
package   active test-release   k/release.pub
T
cat > store.txt <<'T'
app Zeta-1.0.0.nxpkg
developer NeolyxOS
summary The last app
description One line,
description and another.

app Alpha-1.2.0.nxpkg
developer NeolyxOS
summary The first app
min-version 1.1.0
min-abi 1.4
T
T=1800000000

no "no key list yet"          "keys.nxk"       "$NXSTORE" build store.txt -k k/catalogue.key --roots roots -o v1
ok "key list"                                  "$NXSTORE" keys keys.txt -k k/root.key -o v1/keys.nxk --issued $T
ok "catalogue"                                 "$NXSTORE" build store.txt -k k/catalogue.key --roots roots -o v1 --issued $T
ok "the store checks out"                      "$NXSTORE" check v1 --roots roots --now $((T + 60))
said "apps are listed"                         "org.neolyx.test.alpha 1.2.0"
ok "two packages, one icon file"               test "$(ls v1/p | wc -l) $(ls v1/icons-*.bin | wc -l)" = "2 1"
for f in v1/p/*.nxpkg; do
    ok "a package is named by its hash"        test "$(sha256sum "$f" | cut -c1-64).nxpkg" = "$(basename "$f")"
done
ok "signed again"                              "$NXSTORE" build store.txt -k k/catalogue.key --roots roots -o v1 --issued $((T + 86400))
said "the serial went up"                      "catalogue 2,"

no "expired after 14 days"    "catalogue has expired" "$NXSTORE" check v1 --roots roots --now $((T + 16 * 86400))
no "keys expired"             "key list has expired"  "$NXSTORE" check v1 --roots roots --now $((T + 91 * 86400))
no "too long valid"           "valid for too long"    "$NXSTORE" build store.txt -k k/catalogue.key --roots roots -o v1 --days 15
no "signed by a package key"  "refuse this catalogue" "$NXSTORE" build store.txt -k k/release.key --roots roots -o v1
mkdir -p other && cp k/stranger.pub other/
no "another root"             "not trusted"           "$NXSTORE" check v1 --roots other
chmod 644 k/catalogue.key
no "a readable secret key"    "chmod 600"             "$NXSTORE" build store.txt -k k/catalogue.key --roots roots -o v1
chmod 600 k/catalogue.key
printf 'app Foreign-1.0.0.nxpkg\ndeveloper X\nsummary Y\n' > bad.txt
no "a package of a stranger"  "not trusted"           "$NXSTORE" build bad.txt -k k/catalogue.key --roots roots -o v1
printf 'app Alpha-1.2.0.nxpkg\ndeveloper X\nsummary Y\nmin-version 1.3.0\n' > bad.txt
no "it withdraws itself"      "withdraws itself"      "$NXSTORE" build bad.txt -k k/catalogue.key --roots roots -o v1
printf 'app Alpha-1.2.0.nxpkg\nsummary Y\n' > bad.txt
no "no developer"             "required"              "$NXSTORE" build bad.txt -k k/catalogue.key --roots roots -o v1
printf 'app Alpha-1.2.0.nxpkg\ndeveloper X\nsummary Y\napp Alpha-1.2.0.nxpkg\ndeveloper X\nsummary Y\n' > bad.txt
no "an app twice"             "listed twice"          "$NXSTORE" build bad.txt -k k/catalogue.key --roots roots -o v1
printf 'app Alpha-1.2.0.nxpkg\nprice 5\n' > bad.txt
no "an unknown line"          "unknown line"          "$NXSTORE" build bad.txt -k k/catalogue.key --roots roots -o v1
ok "refused builds changed nothing"                   "$NXSTORE" check v1 --roots roots --now $((T + 86401))

one=$(ls v1/p/*.nxpkg | head -1)
cp "$one" keep && printf 'X' | dd of="$one" bs=1 seek=300 conv=notrunc status=none
no "a damaged package"        "is damaged"            "$NXSTORE" check v1 --roots roots --now $((T + 86401))
cp keep "$one"
sed 's/package   active/package revoked/' keys.txt > keys2.txt
ok "the package key is revoked"                       "$NXSTORE" keys keys2.txt -k k/root.key -o v1/keys.nxk --issued $T
no "its packages are refused" "not trusted"           "$NXSTORE" build store.txt -k k/catalogue.key --roots roots -o v1

echo "[NXSTORE] $CHECKS checks, $FAILS failures"
[ "$FAILS" -eq 0 ] && echo "RESULT: PASS" || { echo "RESULT: FAIL"; exit 1; }
