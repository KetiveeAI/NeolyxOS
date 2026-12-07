#!/usr/bin/env bash
#
# Make the app packages used to test installing on NeolyxOS (stream S7).
#
# Usage: scripts/make_test_packages.sh OUTDIR
#
# Writes into OUTDIR (which must not exist):
#   neolyx-test.pub              a throwaway signing key's public half
#   PackageTest.nxpkg            a valid app, signed by that key: installs
#   PackageTest-tampered.nxpkg   the same file with one byte of the program
#                                changed: refused (damaged)
#   PackageTest-untrusted.nxpkg  signed by a second key the image does not
#                                trust: refused (unknown signer)
#   PackageTest-unsigned.nxpkg   not signed: refused
# Then build a test image with them:
#   NEOLYX_TEST_PACKAGES=OUTDIR ./rebuild_image.sh
# which trusts OUTDIR/*.pub and copies OUTDIR/*.nxpkg to /Users/Shared.
#
# The app is tests/userland/nxuitest (an NxUI window) in a bundle named
# PackageTest with the Installer's icon. The secret keys are made in a
# temporary folder and deleted when the script ends: nothing here can sign
# anything later, and no key is ever written into the repository.
#
# Copyright (c) 2025-2026 KetiveeAI

set -euo pipefail

[ $# -eq 1 ] || { echo "usage: $0 OUTDIR" >&2; exit 2; }
OUT="$1"
[ -e "$OUT" ] && { echo "$OUT exists; give a new folder" >&2; exit 1; }

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
NXPKG="$ROOT/sdk/tools/nxpkg/nxpkg"

make -s -f "$ROOT/sdk/package.mk" -C "$ROOT/sdk" nxpkg-tool
make -s -C "$ROOT/tests/userland/nxuitest"

SECRET="$(mktemp -d)"
trap 'rm -rf "$SECRET"' EXIT
mkdir -p "$OUT"

# The bundle
APP="$SECRET/PackageTest.app"
mkdir -p "$APP/bin" "$APP/resources"
cp "$ROOT/tests/userland/nxuitest/nxuitest" "$APP/bin/packagetest"
cp "$ROOT/desktop/apps/Installer.app/resources/installer.nxi" "$APP/resources/packagetest.nxi"
cat > "$APP/manifest.npa" <<'JSON'
{
    "name": "PackageTest",
    "version": "1.0.0",
    "bundle_id": "org.neolyx.test.packagetest",
    "category": "Utilities",
    "description": "Test app for installing packages (tests/userland/nxuitest)",
    "binary": "bin/packagetest",
    "icon": "resources/packagetest.nxi",
    "permissions": []
}
JSON
"$NXPKG" pack "$APP" -o "$OUT/PackageTest-unsigned.nxpkg"

# Keys: the trusted test key and one the image will not trust
( cd "$SECRET" && "$NXPKG" keygen neolyx-test >/dev/null && "$NXPKG" keygen untrusted >/dev/null )
cp "$SECRET/neolyx-test.pub" "$OUT/neolyx-test.pub"

"$NXPKG" sign "$OUT/PackageTest-unsigned.nxpkg" -k "$SECRET/neolyx-test.key" -o "$OUT/PackageTest.nxpkg"
"$NXPKG" sign "$OUT/PackageTest-unsigned.nxpkg" -k "$SECRET/untrusted.key" -o "$OUT/PackageTest-untrusted.nxpkg"

# Tampered: change one byte of the program inside the signed package
cp "$OUT/PackageTest.nxpkg" "$OUT/PackageTest-tampered.nxpkg"
size=$(stat -c %s "$OUT/PackageTest.nxpkg")
off=$(( size - 128 - 512 ))
orig=$(od -An -tu1 -j "$off" -N1 "$OUT/PackageTest.nxpkg" | tr -d ' ')
printf "$(printf '\\%03o' $(( (orig + 1) % 256 )))" \
    | dd of="$OUT/PackageTest-tampered.nxpkg" bs=1 seek="$off" conv=notrunc status=none

# Check the results the way the desktop will
KEYS="$SECRET/trusted"
mkdir -p "$KEYS"
cp "$OUT/neolyx-test.pub" "$KEYS/"
"$NXPKG" verify "$OUT/PackageTest.nxpkg" --keys "$KEYS" >/dev/null
for bad in tampered untrusted unsigned; do
    if "$NXPKG" verify "$OUT/PackageTest-$bad.nxpkg" --keys "$KEYS" >/dev/null 2>&1; then
        echo "PackageTest-$bad.nxpkg was accepted; it must be refused" >&2
        exit 1
    fi
done
echo "Test packages in $OUT (signed one verified; tampered, untrusted and unsigned refused)"
