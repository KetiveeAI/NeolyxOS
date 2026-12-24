#!/bin/bash
# NeolyxOS Full Build Script
# Rebuilds desktop ELF, generates header, and rebuilds kernel
# Usage: ./build_all.sh [clean] [--werror]
#   clean     clean the desktop and kernel first
#   --werror  build every C file with the flags GCC 15 treats as errors
#             (what CI and the owner's machine use); also NX_WERROR=1

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

echo "========================================"
echo "     NeolyxOS Full Build"
echo "========================================"
echo ""

DO_CLEAN=0
WERROR="${NX_WERROR:-0}"
for arg in "$@"; do
    case "$arg" in
        clean)    DO_CLEAN=1 ;;
        --werror) WERROR=1 ;;
        *)        echo "ERROR: unknown argument '$arg' (usage: ./build_all.sh [clean] [--werror])"; exit 2 ;;
    esac
done

# GCC 15 makes these errors by default; GCC 13/14 only warn. Passing them
# through CC keeps every Makefile unchanged.
MAKE_CC=()
if [ "$WERROR" = "1" ]; then
    MAKE_CC=(CC="gcc -Werror=implicit-function-declaration -Werror=implicit-int -Werror=int-conversion -Werror=incompatible-pointer-types")
    echo "Building with the GCC 15 error flags (--werror)"
fi

# Optional clean
if [ "$DO_CLEAN" = "1" ]; then
    echo "[1/5] Cleaning..."
    (cd desktop && make clean 2>/dev/null || true)
    (cd kernel && make clean 2>/dev/null || true)
fi

# Step 1: Build desktop
echo "[1/5] Building desktop..."
cd desktop
make clean >/dev/null 2>&1 || true
make "${MAKE_CC[@]}" 2>&1 | grep -E "(error:|\*\*\*|^Built)" || true
if [ ! -f bin/neolyx-desktop ]; then
    echo "ERROR: Desktop build failed!"
    exit 1
fi
echo "      Desktop built: bin/neolyx-desktop"
# shellcheck source=scripts/lib/no_test_desktop.sh
. ../scripts/lib/no_test_desktop.sh
refuse_test_desktop bin/neolyx-desktop || exit 1

# Step 2: Verify entry point
echo "[2/5] Verifying ELF entry point..."
ENTRY=$(readelf -h bin/neolyx-desktop | grep "Entry point" | awk '{print $4}')
echo "      Entry point: $ENTRY"
if [ "$ENTRY" != "0x1000000" ]; then
    echo "WARNING: Entry point is not 0x1000000! Check user.ld"
fi

# Step 3: Bootloader. The desktop is no longer compiled into the kernel:
# the UEFI loader reads \EFI\BOOT\desktop.elf from the boot image.
echo "[3/5] Building bootloader..."
cd ../boot
# It needs only GCC and binutils (boot/nxefi.mk). The committed BOOTX64.EFI
# is used only on a machine without GCC; a loader that does not build stops
# the build, so an image never carries an older loader by accident.
if command -v gcc >/dev/null 2>&1; then
    BOOT_LOG=$(mktemp)
    if ! make -B "${MAKE_CC[@]}" >"$BOOT_LOG" 2>&1; then
        cat "$BOOT_LOG"
        rm -f "$BOOT_LOG"
        echo "ERROR: Bootloader build failed!"
        exit 1
    fi
    rm -f "$BOOT_LOG"
    echo "      Bootloader built: boot/BOOTX64.EFI"
else
    echo "      WARNING: gcc not found; using the committed boot/BOOTX64.EFI"
fi
if [ ! -s BOOTX64.EFI ]; then
    echo "ERROR: boot/BOOTX64.EFI missing"
    exit 1
fi
cd ../desktop

# Step 4: Build kernel
echo "[4/5] Building kernel..."
cd ../kernel
rm -f main.o kernel.bin 2>/dev/null || true
# -B: object files are committed to git, so their timestamps cannot be
# trusted after a checkout; always rebuild every kernel object.
make -B "${MAKE_CC[@]}" 2>&1 | grep -E "(error:|\*\*\*|^objcopy .*kernel\.bin)" | awk 'NR <= 20' || true
if [ ! -f kernel.bin ]; then
    echo "ERROR: Kernel build failed!"
    exit 1
fi
# The loader places the raw kernel at 1 MB; firmware memory can start at
# 8 MB (OVMF puts ACPI NVS there), so the image must stay below 7 MB.
KSIZE=$(stat -c%s kernel.bin)
if [ "$KSIZE" -gt $((7 * 1024 * 1024)) ]; then
    echo "ERROR: kernel.bin is $KSIZE bytes; it must stay below 7 MB to load at 1 MB"
    exit 1
fi
echo "      Kernel built: kernel.bin"

cd ..

# Step 4b: Build the programs installed on the boot image.
# The list is config/image-apps.list; add programs there, not here.
echo "[4b] Building user programs (config/image-apps.list)..."
# shellcheck source=scripts/lib/image_apps.sh
. "$SCRIPT_DIR/scripts/lib/image_apps.sh"
if ! image_apps_load "$SCRIPT_DIR"; then
    echo "ERROR: config/image-apps.list is invalid"
    exit 1
fi
# REOX apps (their Makefile lists REOX_SRCS for sdk/reox.mk) need reoxc and the REOX
# runtime library from the REOX checkout (REOX_ROOT, see sdk/toolchain.env).
# A missing toolchain stops the build: an image without its apps is not a
# NeolyxOS image. NX_SKIP_REOX_APPS=1 leaves them out on purpose, with a
# warning, for kernel or desktop work on a machine without REOX.
# C++ apps (their Makefile includes sdk/cxx/nxcxx.mk) need g++ 15 (g++ or
# g++-15 on PATH). NX_SKIP_CXX_APPS=1 leaves them out on purpose, with a
# warning, on a machine without it (CI's Ubuntu 24.04 has GCC 13).
REOX_RUNTIME_BUILT=0
SKIP_DESTS=()
have_gxx15() {
    [ "$(g++ -dumpversion 2>/dev/null | cut -d. -f1)" = "15" ] || command -v g++-15 >/dev/null 2>&1
}
for i in "${!IMAGE_APP_DESTS[@]}"; do
    dir="${IMAGE_APP_DIRS[$i]}"
    file="${IMAGE_APP_FILES[$i]}"
    if grep -q 'sdk/cxx/nxcxx.mk' "$dir/Makefile" 2>/dev/null && ! have_gxx15; then
        if [ "${NX_SKIP_CXX_APPS:-0}" = "1" ]; then
            echo "      WARNING: NX_SKIP_CXX_APPS=1: ${IMAGE_APP_DESTS[$i]} is NOT on this image (no g++ 15)"
            SKIP_DESTS+=("${IMAGE_APP_DESTS[$i]}")
            continue
        fi
        echo "ERROR: $dir is a C++ app and needs g++ 15 (g++ or g++-15 on PATH)."
        echo "       Install GCC 15, or set NX_SKIP_CXX_APPS=1 to build an image without the C++ apps."
        exit 1
    fi
    if grep -q '^REOX_SRCS' "$dir/Makefile" 2>/dev/null; then
        if [ "${NX_SKIP_REOX_APPS:-0}" = "1" ]; then
            echo "      WARNING: NX_SKIP_REOX_APPS=1: ${IMAGE_APP_DESTS[$i]} is NOT on this image"
            SKIP_DESTS+=("${IMAGE_APP_DESTS[$i]}")
            continue
        fi
        if [ "$REOX_RUNTIME_BUILT" = "0" ]; then
            if ! make -C "$dir" "${MAKE_CC[@]}" reox-runtime >/dev/null; then
                echo "ERROR: the REOX runtime did not build for $dir."
                echo "       Set REOX_ROOT to your REOX checkout (now: ${REOX_ROOT:-sdk/toolchain.env default}),"
                echo "       or NX_SKIP_REOX_APPS=1 to build an image without the REOX apps."
                exit 1
            fi
            REOX_RUNTIME_BUILT=1
        fi
        # No -B here: it would remake the runtime library, which reox.mk
        # only reports as missing. clean drops the generated C and objects.
        make -C "$dir" clean >/dev/null 2>&1 || true
        if ! make -C "$dir" "${MAKE_CC[@]}" >/dev/null || [ ! -f "$dir/$file" ]; then
            echo "ERROR: $dir/$file build failed! (run 'make -C $dir' for details;"
            echo "       reoxc comes from 'cargo build --release' in REOX_ROOT)"
            exit 1
        fi
        echo "      Built $dir/$file (REOX)"
        continue
    fi
    # -B: object files are committed for some programs, so their
    # timestamps cannot be trusted after a checkout.
    if ! make -B -C "$dir" "${MAKE_CC[@]}" >/dev/null || [ ! -f "$dir/$file" ]; then
        echo "ERROR: $dir/$file build failed! (run 'make -C $dir' for details)"
        exit 1
    fi
    echo "      Built $dir/$file"
done

# Step 4c: no program may have memory that is both writable and executable
# (docs/kernel/proposals/memory-protection.md, decision 6).
CHECK_ELFS=(kernel/kernel.elf desktop/bin/neolyx-desktop)
for i in "${!IMAGE_APP_DESTS[@]}"; do
    skip=0
    for s in "${SKIP_DESTS[@]}"; do
        if [ "$s" = "${IMAGE_APP_DESTS[$i]}" ]; then skip=1; fi
    done
    if [ "$skip" = "0" ]; then CHECK_ELFS+=("${IMAGE_APP_DIRS[$i]}/${IMAGE_APP_FILES[$i]}"); fi
done
if ! "$SCRIPT_DIR/scripts/check_elf_segments.sh" "${CHECK_ELFS[@]}"; then
    echo "ERROR: a program has writable and executable memory: start its sections on"
    echo "       their own pages in its linker script (see desktop/user.ld)"
    exit 1
fi

# Step 5: Update boot image
echo "[5/5] Updating boot image..."
# NOTE: If mcopy fails ("Bad media types"), run ./rebuild_image.sh first
if mcopy -i neolyx.img -o kernel/kernel.bin ::/EFI/BOOT/kernel.bin 2>/dev/null; then
    mcopy -i neolyx.img -o desktop/bin/neolyx-desktop ::/EFI/BOOT/desktop.elf
    mcopy -i neolyx.img -o boot/BOOTX64.EFI ::/EFI/BOOT/BOOTX64.EFI
    echo "      Boot image updated (kernel.bin, desktop.elf, BOOTX64.EFI)"
    # mmd asks an interactive question when ::/apps already exists (and
    # 2>/dev/null hides it, so the build looks hung): create it only if missing.
    if ! mdir -i neolyx.img ::/apps >/dev/null 2>&1; then
        mmd -i neolyx.img ::/apps || { echo "ERROR: cannot create /apps in neolyx.img"; exit 1; }
    fi
    for i in "${!IMAGE_APP_DESTS[@]}"; do
        src="${IMAGE_APP_DIRS[$i]}/${IMAGE_APP_FILES[$i]}"
        dest="${IMAGE_APP_DESTS[$i]}"
        skip=0
        for s in "${SKIP_DESTS[@]}"; do
            if [ "$s" = "$dest" ]; then skip=1; fi
        done
        if [ "$skip" = "1" ]; then continue; fi
        if ! image_apps_mkdirs neolyx.img "$dest" || ! mcopy -i neolyx.img -o "$src" "::$dest"; then
            echo "ERROR: cannot install $src as $dest in neolyx.img"
            exit 1
        fi
        echo "      Installed $dest"
    done
else
    echo "      mcopy failed - run ./rebuild_image.sh to fix image"
fi

echo ""
echo "========================================"
echo "     Build Complete!"
echo "========================================"
echo ""
echo "Run: ./boot_test.sh"
