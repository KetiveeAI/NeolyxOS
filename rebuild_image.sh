#!/bin/bash
set -e

# Check if required files exist
if [ ! -f "kernel/kernel.bin" ]; then
    echo "[ERROR] kernel/kernel.bin not found! Run build_all.sh first."
    exit 1
fi

if [ ! -f "boot/BOOTX64.EFI" ]; then
    echo "[ERROR] boot/BOOTX64.EFI not found! Run build_all.sh first."
    exit 1
fi

if [ ! -f "desktop/bin/neolyx-desktop" ]; then
    echo "[ERROR] desktop/bin/neolyx-desktop not found! Run build_all.sh first."
    exit 1
fi

# shellcheck source=scripts/lib/no_test_desktop.sh
. "$(dirname "${BASH_SOURCE[0]}")/scripts/lib/no_test_desktop.sh"
refuse_test_desktop desktop/bin/neolyx-desktop || exit 1

echo "[IMG] Creating new neolyx.img (64MB)..."
dd if=/dev/zero of=neolyx_new.img bs=1M count=64 status=none
mkfs.fat -F 32 neolyx_new.img >/dev/null 2>&1

echo "[IMG] Creating directory structure..."
mmd -i neolyx_new.img ::/EFI
mmd -i neolyx_new.img ::/EFI/BOOT

echo "[IMG] Copying bootloader..."
mcopy -i neolyx_new.img boot/BOOTX64.EFI ::/EFI/BOOT/BOOTX64.EFI

echo "[IMG] Copying kernel..."
mcopy -i neolyx_new.img kernel/kernel.bin ::/EFI/BOOT/kernel.bin
mcopy -i neolyx_new.img kernel/kernel.bin ::/kernel.bin

echo "[IMG] Preallocating the kernel log file..."
# The kernel only overwrites this file in place (exactly 65536 bytes) and
# never creates or resizes it: see kernel/include/core/boot_logfile.h.
mmd -i neolyx_new.img ::/EFI/NEOLYX
BOOTLOG_TMP=$(mktemp)
{ head -c 65535 /dev/zero | tr '\0' ' '; printf '\n'; } > "$BOOTLOG_TMP"
mcopy -i neolyx_new.img "$BOOTLOG_TMP" ::/EFI/NEOLYX/boot.log
rm -f "$BOOTLOG_TMP"

echo "[IMG] Copying desktop..."
mcopy -i neolyx_new.img desktop/bin/neolyx-desktop ::/EFI/BOOT/desktop.elf

echo "[IMG] Installing programs from config/image-apps.list..."
# shellcheck source=scripts/lib/image_apps.sh
. "$(dirname "${BASH_SOURCE[0]}")/scripts/lib/image_apps.sh"
if ! image_apps_load "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"; then
    echo "[ERROR] config/image-apps.list is invalid"
    rm -f neolyx_new.img
    exit 1
fi
mmd -i neolyx_new.img ::/apps
for i in "${!IMAGE_APP_DESTS[@]}"; do
    src="${IMAGE_APP_DIRS[$i]}/${IMAGE_APP_FILES[$i]}"
    dest="${IMAGE_APP_DESTS[$i]}"
    if [ -f "$src" ]; then
        image_apps_mkdirs neolyx_new.img "$dest" || { echo "[ERROR] cannot create the folder for $dest"; rm -f neolyx_new.img; exit 1; }
        mcopy -i neolyx_new.img "$src" "::$dest" || { echo "[ERROR] cannot copy $src"; rm -f neolyx_new.img; exit 1; }
        echo "  ✓ $dest"
    else
        echo "  ✗ $src not built - run build_all.sh ($dest left out)"
    fi
done

echo "[IMG] Installing system fonts into /System/Fonts..."
# NxUI apps load their UI face from here at start (NXGFX on NXCanvas);
# without it they fall back to the bitmap font and log why.
mmd -i neolyx_new.img ::/System
mmd -i neolyx_new.img ::/System/Fonts
for font in NXSans-Text.ttf; do
    if [ -f "resources/fonts/NXSans/$font" ]; then
        mcopy -i neolyx_new.img "resources/fonts/NXSans/$font" "::/System/Fonts/$font"
        echo "  ✓ /System/Fonts/$font"
    else
        echo "  ✗ resources/fonts/NXSans/$font missing - NxUI apps will use the bitmap font"
    fi
done

echo "[IMG] Creating user-writable folders..."
# System Integrity Protection lets ordinary processes write only under
# /tmp, /Users and /home; without these folders no app can save a file.
for dir in /tmp /Users /Users/Shared; do
    if ! mmd -i neolyx_new.img "::$dir"; then
        echo "[ERROR] cannot create $dir in the image"
        rm -f neolyx_new.img
        exit 1
    fi
    echo "  ✓ $dir"
done

echo "[IMG] Preparing app installs (S7)..."
# /Applications holds installed bundles (only the desktop may write there,
# SIP_PROT_ADMIN); /Library/Logs holds install.log. The desktop trusts the
# package signing keys in /System/Library/Keys/packages: the release keys
# committed in config/package-keys/*.pub. NEOLYX_TEST_PACKAGES=DIR also
# trusts DIR/*.pub and puts DIR/*.nxpkg in /Users/Shared (test images only;
# scripts/make_test_packages.sh makes such a folder with throwaway keys).
for dir in /Applications /Library /Library/Logs /System/Library /System/Library/Keys /System/Library/Keys/packages; do
    if ! mdir -i neolyx_new.img "::$dir" >/dev/null 2>&1 && ! mmd -i neolyx_new.img "::$dir"; then
        echo "[ERROR] cannot create $dir in the image"
        rm -f neolyx_new.img
        exit 1
    fi
done
for key in config/package-keys/*.pub; do
    [ -f "$key" ] || continue
    mcopy -i neolyx_new.img "$key" "::/System/Library/Keys/packages/$(basename "$key")" \
        || { echo "[ERROR] cannot copy $key"; rm -f neolyx_new.img; exit 1; }
    echo "  ✓ trusted key $(basename "$key")"
done
echo "[IMG] Installing the root certificates (config/root-store)..."
# HTTPS trust store (owner decision D5). Without it no program can check a
# server, so a missing or changed file stops the build.
(cd config/root-store && sha256sum --check --status mozilla-roots.pem.sha256) \
    || { echo "[ERROR] config/root-store/mozilla-roots.pem is missing or does not match its SHA-256"; rm -f neolyx_new.img; exit 1; }
mmd -i neolyx_new.img ::/System/Library/Keys/roots \
    && mcopy -i neolyx_new.img config/root-store/mozilla-roots.pem ::/System/Library/Keys/roots/mozilla-roots.pem \
    || { echo "[ERROR] cannot install the root certificates"; rm -f neolyx_new.img; exit 1; }
echo "  ✓ /System/Library/Keys/roots/mozilla-roots.pem"

if [ -n "${NEOLYX_TEST_PACKAGES:-}" ]; then
    [ -d "$NEOLYX_TEST_PACKAGES" ] || { echo "[ERROR] NEOLYX_TEST_PACKAGES=$NEOLYX_TEST_PACKAGES is not a folder"; rm -f neolyx_new.img; exit 1; }
    echo "  ! TEST IMAGE: trusting the test keys in $NEOLYX_TEST_PACKAGES"
    for key in "$NEOLYX_TEST_PACKAGES"/*.pub; do
        [ -f "$key" ] || continue
        mcopy -i neolyx_new.img "$key" "::/System/Library/Keys/packages/$(basename "$key")" \
            || { echo "[ERROR] cannot copy $key"; rm -f neolyx_new.img; exit 1; }
        echo "  ✓ test key $(basename "$key")"
    done
    for pkg in "$NEOLYX_TEST_PACKAGES"/*.nxpkg; do
        [ -f "$pkg" ] || continue
        mcopy -i neolyx_new.img "$pkg" "::/Users/Shared/$(basename "$pkg")" \
            || { echo "[ERROR] cannot copy $pkg"; rm -f neolyx_new.img; exit 1; }
        echo "  ✓ /Users/Shared/$(basename "$pkg")"
    done
fi

echo "[IMG] Preparing the store (S7)..."
# What the image trusts for the store: root keys, address, a first key list
# and minimum serials, from config/store (see its README). Without a root key
# the store is not set up and every list is refused. NEOLYX_TEST_STORE=DIR
# uses DIR instead (test images only: throwaway keys, a local server).
STORE_DIR=config/store
if [ -n "${NEOLYX_TEST_STORE:-}" ]; then
    STORE_DIR="$NEOLYX_TEST_STORE"
    [ -d "$STORE_DIR/roots" ] || { echo "[ERROR] NEOLYX_TEST_STORE=$STORE_DIR has no roots folder"; rm -f neolyx_new.img; exit 1; }
    echo "  ! TEST IMAGE: trusting the store in $STORE_DIR"
fi
mmd -i neolyx_new.img ::/System/Library/Keys/store ::/System/Library/Store \
    || { echo "[ERROR] cannot create the store folders in the image"; rm -f neolyx_new.img; exit 1; }
STORE_ROOTS=0
for key in "$STORE_DIR"/roots/*.pub; do
    [ -f "$key" ] || continue
    mcopy -i neolyx_new.img "$key" "::/System/Library/Keys/store/$(basename "$key")" \
        || { echo "[ERROR] cannot copy $key"; rm -f neolyx_new.img; exit 1; }
    echo "  ✓ store root key $(basename "$key")"
    STORE_ROOTS=$((STORE_ROOTS + 1))
done
for name in source keys.nxk; do
    [ -f "$STORE_DIR/$name" ] || continue
    mcopy -i neolyx_new.img "$STORE_DIR/$name" "::/System/Library/Store/$name" \
        || { echo "[ERROR] cannot copy $STORE_DIR/$name"; rm -f neolyx_new.img; exit 1; }
    echo "  ✓ /System/Library/Store/$name"
done
# The build time is the time of the commit, so the same commit gives the same
# image. The desktop never believes a clock that is behind it.
STORE_BUILT="${SOURCE_DATE_EPOCH:-$(git log -1 --format=%ct 2>/dev/null || date +%s)}"
{ echo "built $STORE_BUILT"; if [ -f "$STORE_DIR/minimums" ]; then cat "$STORE_DIR/minimums"; fi; } \
    | mcopy -i neolyx_new.img - ::/System/Library/Store/minimums \
    || { echo "[ERROR] cannot write the store minimums"; rm -f neolyx_new.img; exit 1; }
[ "$STORE_ROOTS" -gt 0 ] || echo "  - no store root key: the store is not set up on this image"

echo "[IMG] Creating installation marker..."
echo "NeolyxOS Installed" | mcopy -i neolyx_new.img - ::/INSTALLED.MRK
# This one the kernel looks for: without it there is no F2 boot menu, and so
# no way into NeolyxOS Rescue (docs/RECOVERY.md).
echo "NeolyxOS Installed" | mcopy -i neolyx_new.img - ::/EFI/BOOT/instald.mrk

echo "[IMG] Verifying image contents..."
mdir -i neolyx_new.img ::/EFI/BOOT/ | grep -q "kernel.bin" && echo "  ✓ Kernel verified"
mdir -i neolyx_new.img ::/EFI/BOOT/ | grep -q "BOOTX64.EFI" && echo "  ✓ Bootloader verified"
mdir -i neolyx_new.img ::/EFI/BOOT/ | grep -qi "desktop" && echo "  ✓ Desktop verified"

echo "[IMG] Replacing old image..."
if [ -f "neolyx.img" ]; then
    mv neolyx.img neolyx.img.bak
    echo "  ✓ Backup created: neolyx.img.bak"
fi
mv neolyx_new.img neolyx.img

echo "[IMG] Done! Image rebuilt successfully."
echo ""
echo "To test: ./boot_test.sh"
