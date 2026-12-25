#!/bin/bash
#
# NeolyxOS - build and run every host unit test in tests/host/.
#
# Each test is built with the command written in its own header comment
# and passes when it exits 0 (and prints no "RESULT: FAIL").
# A test file that nothing below runs fails this script, so every test
# that lands is run by CI.
#
# Usage: scripts/run_host_tests.sh [--werror] [--out DIR]
#   --werror   also build with the GCC 15 error flags
#              (implicit-function-declaration, implicit-int,
#              int-conversion, incompatible-pointer-types)
#   --out DIR  where binaries and logs go (default: build/host-tests)
#
# Exit status: 0 when every test built and passed, 1 otherwise.
#
# Copyright (c) 2025 KetiveeAI

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="$ROOT/build/host-tests"
EXTRA=()

while [ $# -gt 0 ]; do
    case "$1" in
        --werror) EXTRA=(-Werror=implicit-function-declaration -Werror=implicit-int
                         -Werror=int-conversion -Werror=incompatible-pointer-types); shift ;;
        --out)    [ $# -ge 2 ] || { echo "--out needs a folder" >&2; exit 2; }; OUT="$2"; shift 2 ;;
        -h|--help) sed -n '2,17p' "$0"; exit 0 ;;
        *)        echo "unknown option: $1" >&2; exit 2 ;;
    esac
done

mkdir -p "$OUT" || { echo "cannot create $OUT" >&2; exit 1; }
cd "$ROOT" || exit 1

PASSED=0
FAILED=0
FAILED_NAMES=()
RAN=()          # every name given to run_test, for the check at the end

# run_test <name> <args after the binary> -- <gcc arguments>
# Builds $OUT/<name> from the gcc arguments (paths relative to the root),
# runs it, and checks the exit code and the RESULT line.
run_test() {
    local name="$1"; shift
    RAN+=("$name")
    local run_args=()
    while [ $# -gt 0 ] && [ "$1" != "--" ]; do run_args+=("$1"); shift; done
    [ "${1:-}" = "--" ] && shift
    local bin="$OUT/$name" log="$OUT/$name.log"

    if ! gcc "$@" "${EXTRA[@]}" -o "$bin" > "$OUT/$name.build.log" 2>&1; then
        echo "  FAIL  $name (build; see $OUT/$name.build.log)"
        sed 's/^/        /' "$OUT/$name.build.log" | head -20
        FAILED=$((FAILED + 1)); FAILED_NAMES+=("$name")
        return
    fi
    "$bin" "${run_args[@]}" > "$log" 2>&1
    local rc=$?
    if [ $rc -eq 0 ] && ! grep -q 'RESULT: FAIL' "$log"; then
        echo "  PASS  $name"
        PASSED=$((PASSED + 1))
    else
        echo "  FAIL  $name (exit $rc; see $log)"
        tail -15 "$log" | sed 's/^/        /'
        FAILED=$((FAILED + 1)); FAILED_NAMES+=("$name")
    fi
}

# Tests run by their library's own make target (see the suites below):
#   crypto_*  lib/nxcrypto and lib/nxtls "make test" (crypto_ct_test: "make ct-test")
#   nxhttp_*  lib/nxhttp "make test" (ASan and UBSan, links nxtls and nxcrypto)
#   libc_*    sdk/libc "make check-host" (tests/host/libc.mk)
SUITE_PREFIXES=(crypto_ libc_ nxhttp_)

echo "[HOST-TESTS] building and running tests/host (${EXTRA[*]:-default flags})"

run_test acpi_power_test -- -std=c11 -O1 -Wall -Wextra -Ikernel/include \
    tests/host/acpi_power_test.c kernel/src/core/acpi_tables.c
run_test ahci_cmd_test -- -std=c11 -O1 -Wall -Wextra -Ikernel/include tests/host/ahci_cmd_test.c
run_test kernel_clock_test -- -std=c11 -O1 -Wall -Wextra -Ikernel/include tests/host/kernel_clock_test.c
run_test bootlog_test -- -std=gnu11 -Wall -Wextra -iquote kernel/include -iquote kernel/src/video \
    tests/host/bootlog_test.c kernel/src/video/bootlog.c
run_test cursor_image_test -- -std=c11 -O1 -Wall -Wextra -Ikernel/include \
    tests/host/cursor_image_test.c kernel/src/core/nx_cursor.c
# UEFI loader build (boot/): headers, library, and elf2pe on a file made here
# and on the pairs the "hello" and loader builds make
run_test nxefi_headers_test -- -std=gnu11 -O1 -Wall -Wextra -fshort-wchar -Iboot/include tests/host/nxefi_headers_test.c
run_test nxefi_lib_test -- -std=gnu11 -O1 -Wall -Wextra -fshort-wchar -fsanitize=address,undefined -DNXEFI_HOST_TEST \
    -Iboot/include tests/host/nxefi_lib_test.c boot/lib/nx_init.c boot/lib/nx_print.c boot/lib/nx_mem.c boot/lib/nx_devpath.c
if { make -B -C boot/hello CC="gcc ${EXTRA[*]}" && make -B -C boot build/BOOTX64.EFI NXEFI_BUILD=build CC="gcc ${EXTRA[*]}"; } \
        > "$OUT/nxefi_build.log" 2>&1; then
    run_test elf2pe_test boot/build/hello/hello.elf boot/build/hello/hello.efi boot/build/BOOTX64.elf boot/build/BOOTX64.EFI -- \
        -std=c11 -O1 -Wall -Wextra -fsanitize=address,undefined tests/host/elf2pe_test.c
else
    RAN+=(elf2pe_test)
    echo "  FAIL  elf2pe_test (boot/ build; see $OUT/nxefi_build.log)"
    FAILED=$((FAILED + 1)); FAILED_NAMES+=(elf2pe_test)
fi
run_test fat_alloc_test -- -std=c11 -O1 -Wall -Wextra -Wno-unused-parameter -idirafter kernel/include \
    tests/host/fat_alloc_test.c kernel/src/fs/fat.c
run_test fat_powercut_test -- -std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -idirafter kernel/include \
    tests/host/fat_powercut_test.c kernel/src/fs/fat.c kernel/src/fs/vfs.c
# Known NXFS bugs are listed in the test and do not fail it
run_test nxfs_test -- -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined -idirafter kernel/include \
    tests/host/nxfs_test.c kernel/src/fs/nxfs.c kernel/src/fs/vfs.c
# Partition tables, and which volume is mounted at start, on several disks
run_test gpt_test -- -std=gnu11 -O2 -Wall -Wextra -fsanitize=address,undefined -idirafter kernel/include \
    tests/host/gpt_test.c kernel/src/storage/gpt.c
run_test boot_volume_test -- -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined \
    -idirafter kernel/include tests/host/boot_volume_test.c kernel/src/storage/boot_volume.c kernel/src/storage/gpt.c \
    kernel/src/storage/ahci_block.c kernel/src/fs/vfs.c kernel/src/fs/fat.c kernel/src/fs/nxfs.c
# Installing on another disk; sgdisk and fsck.fat check the result when they are there
run_test install_core_test "$OUT" -- -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined -idirafter kernel/include \
    tests/host/install_core_test.c kernel/src/core/install_core.c kernel/src/storage/gpt.c kernel/src/storage/gpt_write.c \
    kernel/src/storage/ahci_block.c kernel/src/fs/fat.c kernel/src/fs/nxfs.c kernel/src/fs/vfs.c
# The same calls, names and System Integrity Protection doors on FAT32 and NXFS
run_test fs_parity_test -- -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -idirafter kernel/include \
    tests/host/fs_parity_test.c kernel/src/fs/fat.c kernel/src/fs/nxfs.c kernel/src/fs/vfs.c
run_test log_path_test -- -std=gnu11 -O1 -Wall -Wextra -Wno-unused-parameter -idirafter kernel/include \
    tests/host/log_path_test.c kernel/src/fs/fat.c kernel/src/fs/vfs.c
run_test fat_truncate_test -- -std=gnu11 -O1 -Wall -Wextra -Wno-unused-parameter -idirafter kernel/include \
    tests/host/fat_truncate_test.c kernel/src/fs/fat.c kernel/src/fs/vfs.c
run_test vfs_node_test -- -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined \
    -idirafter kernel/include tests/host/vfs_node_test.c kernel/src/fs/fat.c kernel/src/fs/vfs.c
run_test mem_reclaim_test -- -std=c11 -O1 -Wall -Wextra -Ikernel/include tests/host/mem_reclaim_test.c
run_test mmap_area_test -- -std=c11 -O1 -Wall -Wextra -Ikernel/include \
    tests/host/mmap_area_test.c kernel/src/mm/mmap_area.c
run_test nx_display_test -- -std=c11 -O1 -Wall -Wextra -Ikernel/include tests/host/nx_display_test.c
run_test nx_fb_clip_test -- -std=c11 -Wall -Wextra -iquote kernel/include tests/host/nx_fb_clip_test.c
run_test nx_ldisc_test -- -std=c11 -O1 -Wall -Wextra -Ikernel/include \
    tests/host/nx_ldisc_test.c kernel/src/core/nx_ring.c kernel/src/core/nx_ldisc.c
run_test nx_malloc_test -- -std=c11 -O1 -Wall -Wextra -DNX_HOST_PREVIEW -Ikernel/include/core \
    tests/host/nx_malloc_test.c
run_test nx_path_test -- -std=c11 -O1 -Wall -Wextra -Ikernel/include \
    tests/host/nx_path_test.c kernel/src/core/nx_path.c
run_test nxsh_parse_test -- -std=c11 -O1 -Wall -Wextra -Itests/userland/nxsh \
    tests/host/nxsh_parse_test.c tests/userland/nxsh/nxsh_parse.c
run_test nxsh_edit_test -- -std=c11 -O1 -Wall -Wextra -fsanitize=address,undefined -Itests/userland/nxsh -Idesktop/include \
    tests/host/nxsh_edit_test.c tests/userland/nxsh/nxsh_edit.c tests/userland/nxsh/nxsh_parse.c desktop/lib/nxterm.c
run_test nxterm_test -- -std=c11 -O1 -Wall -Wextra -fsanitize=address,undefined -Idesktop/include \
    tests/host/nxterm_test.c desktop/lib/nxterm.c
run_test nxfiles_test -- -std=c11 -O1 -Wall -Wextra -fsanitize=address,undefined -D_DEFAULT_SOURCE \
    -Itests/userland/nxfiles -idirafter sdk/libc/include tests/host/nxfiles_test.c \
    tests/userland/nxfiles/nxf_ops.c tests/userland/nxfiles/nxf_cmds.c
run_test nxgpu_soft_test -- -std=c11 -O1 -Wall -Wextra -ffp-contract=off -Isdk/nxgpu -Isdk/nxgpu/soft \
    tests/host/nxgpu_soft_test.c sdk/nxgpu/nxir_validate.c sdk/nxgpu/soft/nxgpu_soft.c \
    sdk/nxgpu/soft/nxgpu_exec.c -lm
run_test nxgpu_vs_nxcanvas_test -- -std=c11 -O1 -Wall -Wextra -ffp-contract=off -D_POSIX_C_SOURCE=200809L \
    -DNX_HOST_PREVIEW -Isdk/nxgpu -Isdk/nxgpu/soft -Idesktop/include \
    tests/host/nxgpu_vs_nxcanvas_test.c sdk/nxgpu/nxir_validate.c sdk/nxgpu/soft/nxgpu_soft.c \
    sdk/nxgpu/soft/nxgpu_exec.c desktop/lib/nxcanvas/nxc_core.c desktop/lib/nxcanvas/nxc_math.c \
    desktop/lib/nxcanvas/nxc_paint.c desktop/lib/nxcanvas/nxc_shapes.c -lm
run_test nxir_validate_test -- -std=c11 -O1 -Wall -Wextra -Isdk/nxgpu \
    tests/host/nxir_validate_test.c sdk/nxgpu/nxir_validate.c -lm
run_test nxpkg_test -- -std=c11 -O1 -Wall -Wextra -Isdk/nxpkg \
    tests/host/nxpkg_test.c sdk/nxpkg/nxpkg.c sdk/nxpkg/nxmanifest.c
run_test nxinstall_test -- -std=c11 -O1 -Wall -Wextra -Isdk/nxpkg -Ilib/nxcrypto/include \
    tests/host/nxinstall_test.c sdk/nxpkg/nxpkg.c sdk/nxpkg/nxmanifest.c sdk/nxpkg/nxapp.c \
    sdk/nxpkg/nxinstall.c sdk/nxpkg/nxsign.c lib/nxcrypto/src/ed25519.c lib/nxcrypto/src/fe25519.c \
    lib/nxcrypto/src/sha256.c lib/nxcrypto/src/sha512.c lib/nxcrypto/src/util.c
run_test app_install_text_test -- -std=c11 -O1 -Wall -Wextra -fsanitize=address,undefined -Idesktop/include -Isdk/nxpkg \
    tests/host/app_install_text_test.c desktop/shell/app_install_text.c sdk/nxpkg/nxmanifest.c sdk/nxpkg/nxpkg.c
run_test nxcatalogue_test -- -std=c11 -O2 -Wall -Wextra -fsanitize=address,undefined -Isdk/nxpkg -Ilib/nxcrypto/include \
    tests/host/nxcatalogue_test.c sdk/nxpkg/nxcatalogue.c sdk/nxpkg/nxsign.c sdk/nxpkg/nxpkg.c sdk/nxpkg/nxmanifest.c \
    lib/nxcrypto/src/ed25519.c lib/nxcrypto/src/fe25519.c lib/nxcrypto/src/sha256.c lib/nxcrypto/src/sha512.c \
    lib/nxcrypto/src/util.c
run_test nxstore_test -- -std=c11 -O2 -Wall -Wextra -fsanitize=address,undefined -Isdk/nxpkg -Ilib/nxcrypto/include \
    tests/host/nxstore_test.c sdk/nxpkg/nxstore.c sdk/nxpkg/nxcatalogue.c sdk/nxpkg/nxinstall.c sdk/nxpkg/nxapp.c \
    sdk/nxpkg/nxsign.c sdk/nxpkg/nxpkg.c sdk/nxpkg/nxmanifest.c lib/nxcrypto/src/ed25519.c lib/nxcrypto/src/fe25519.c \
    lib/nxcrypto/src/sha256.c lib/nxcrypto/src/sha512.c lib/nxcrypto/src/util.c
# The Store: what it knows and does, with the desktop's real list code
STORE_SDK="sdk/nxpkg/nxstore.c sdk/nxpkg/nxcatalogue.c sdk/nxpkg/nxinstall.c sdk/nxpkg/nxapp.c sdk/nxpkg/nxsign.c
    sdk/nxpkg/nxmanifest.c sdk/nxpkg/nxpkg.c"
# shellcheck disable=SC2086
run_test store_model_test -- -std=c11 -O1 -g -Wall -Wextra -fsanitize=address,undefined -DFETCH_CLIENT_HOST_TEST \
    -Isdk/nxpkg -Isdk/nxbus -Ilib/nxcrypto/include -Idesktop/apps/Store.app/src -Idesktop/apps/Store.app/fetch \
    tests/host/store_model_test.c desktop/apps/Store.app/src/store_model.c desktop/apps/Store.app/fetch/fetch_client.c \
    $STORE_SDK lib/nxcrypto/src/*.c
# Its window, drawn with the real toolkit, clicked, and given random input.
# The files from lib/nxcrypto are compiled apart: they and NXCanvas both
# have an nxc_status_str (see desktop/sources.mk).
# An absolute path: the assets are built from inside desktop/.
mkdir -p "$OUT/store_view_obj"
SV="$(cd "$OUT/store_view_obj" && pwd)"
for f in util sha256 sha512 fe25519 ed25519; do
    gcc -std=c11 -O1 -Ilib/nxcrypto/include -Dnxc_status_str=nxcrypto_status_str -c "lib/nxcrypto/src/$f.c" -o "$SV/$f.o"
done
(cd desktop && gcc -c shell/nxui_assets.S -o "$SV/assets.o" && gcc -c shell/nxicon_pack.S -o "$SV/pack.o")
# shellcheck disable=SC2086
run_test store_view_test -- -std=gnu11 -O1 -g -Wall -Wextra -fsanitize=address,undefined -DNX_HOST_PREVIEW -D__NEOLYXOS__ \
    -DFETCH_CLIENT_HOST_TEST -Idesktop/include -Idesktop/tools/preview -Idesktop/lib/nximage -Isdk/nxpkg -Isdk/nxbus \
    -Ilib/nxcrypto/include -Idesktop/apps/Store.app/src -Idesktop/apps/Store.app/fetch -idirafter kernel/include \
    -idirafter kernel/include/drivers -idirafter kernel/include/core -Iconfig \
    tests/host/store_view_test.c desktop/apps/Store.app/src/store_view.c desktop/apps/Store.app/src/store_model.c \
    desktop/apps/Store.app/fetch/fetch_client.c desktop/tools/preview/host_syscalls.c desktop/shell/nxui.c \
    desktop/shell/nxui_cursor.c desktop/lib/nxframe.c desktop/lib/nxglass.c desktop/lib/nxfont_registry.c \
    desktop/lib/nxicons/*.c desktop/lib/nxcanvas/nxc_*.c desktop/lib/nx_malloc.c $STORE_SDK "$SV"/*.o -lm
# How the Store runs its download program: nothing may be left behind
run_test fetch_client_test -- -std=c11 -O1 -g -Wall -Wextra -fsanitize=address,undefined -DNX_HOST_PREVIEW \
    -Idesktop/include -Ikernel/include/core -Idesktop/apps/Store.app/fetch tests/host/fetch_client_test.c desktop/apps/Store.app/fetch/fetch_client.c
# The Store's download code against a server that misbehaves, over real TCP
run_test nxfetch_test -- -std=c11 -O1 -g -Wall -Wextra -fsanitize=address,undefined -DFETCH_CLIENT_HOST_TEST \
    -Idesktop/apps/Store.app/fetch -Ilib/nxhttp/include -Ilib/nxtls/include -Ilib/nxcrypto/include tests/host/nxfetch_test.c \
    desktop/apps/Store.app/fetch/nxfetch.c desktop/apps/Store.app/fetch/fetch_client.c \
    lib/nxhttp/src/http.c lib/nxhttp/src/url.c lib/nxtls/src/*.c lib/nxcrypto/src/*.c -lpthread
# The store's lists, then the install engine, on the real VFS and FAT driver,
# power cut at every write.
run_test store_powercut_test -- -std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -idirafter kernel/include \
    -Isdk/nxpkg -Ilib/nxcrypto/include tests/host/store_powercut_test.c kernel/src/fs/fat.c kernel/src/fs/vfs.c \
    sdk/nxpkg/nxstore.c sdk/nxpkg/nxcatalogue.c sdk/nxpkg/nxinstall.c sdk/nxpkg/nxapp.c sdk/nxpkg/nxsign.c \
    sdk/nxpkg/nxpkg.c sdk/nxpkg/nxmanifest.c lib/nxcrypto/src/ed25519.c lib/nxcrypto/src/fe25519.c \
    lib/nxcrypto/src/sha256.c lib/nxcrypto/src/sha512.c lib/nxcrypto/src/util.c
# kernel/include has its own stdint.h, so it is searched after the host's.
run_test install_powercut_test -- -std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -idirafter kernel/include \
    -Isdk/nxpkg -Ilib/nxcrypto/include tests/host/install_powercut_test.c kernel/src/fs/fat.c kernel/src/fs/vfs.c \
    sdk/nxpkg/nxpkg.c sdk/nxpkg/nxmanifest.c sdk/nxpkg/nxapp.c sdk/nxpkg/nxinstall.c sdk/nxpkg/nxsign.c \
    lib/nxcrypto/src/ed25519.c lib/nxcrypto/src/fe25519.c lib/nxcrypto/src/sha256.c \
    lib/nxcrypto/src/sha512.c lib/nxcrypto/src/util.c
# Removing an app and its permissions, on the same disk
run_test app_remove_test -- -std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -idirafter kernel/include \
    -Idesktop/include -Isdk/nxpkg -Ilib/nxcrypto/include tests/host/app_remove_test.c desktop/shell/app_remove.c \
    desktop/lib/nxpolicy.c kernel/src/fs/fat.c kernel/src/fs/vfs.c sdk/nxpkg/nxpkg.c sdk/nxpkg/nxmanifest.c \
    sdk/nxpkg/nxapp.c sdk/nxpkg/nxinstall.c sdk/nxpkg/nxsign.c lib/nxcrypto/src/ed25519.c lib/nxcrypto/src/fe25519.c \
    lib/nxcrypto/src/sha256.c lib/nxcrypto/src/sha512.c lib/nxcrypto/src/util.c
# The three above on NXFS, where an installed system keeps its apps
NXFS_CUT="-std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -DPOWERCUT_NXFS -idirafter kernel/include -Idesktop/include
    -Isdk/nxpkg -Ilib/nxcrypto/include kernel/src/fs/nxfs.c kernel/src/fs/vfs.c sdk/nxpkg/nxpkg.c sdk/nxpkg/nxmanifest.c
    sdk/nxpkg/nxapp.c sdk/nxpkg/nxinstall.c sdk/nxpkg/nxsign.c lib/nxcrypto/src/ed25519.c lib/nxcrypto/src/fe25519.c
    lib/nxcrypto/src/sha256.c lib/nxcrypto/src/sha512.c lib/nxcrypto/src/util.c"
# shellcheck disable=SC2086
run_test store_powercut_nxfs_test -- $NXFS_CUT tests/host/store_powercut_test.c sdk/nxpkg/nxstore.c sdk/nxpkg/nxcatalogue.c
# shellcheck disable=SC2086
run_test install_powercut_nxfs_test -- $NXFS_CUT tests/host/install_powercut_test.c
# shellcheck disable=SC2086
run_test app_remove_nxfs_test -- $NXFS_CUT tests/host/app_remove_test.c desktop/shell/app_remove.c desktop/lib/nxpolicy.c
run_test nxconfig_test -- -std=c11 -O1 -Wall -Wextra -Idesktop/include \
    tests/host/nxconfig_test.c desktop/lib/nxconfig.c
run_test nxaccount_test -- -std=c11 -O1 -Wall -Wextra -Idesktop/include -Ilib/nxcrypto/include \
    tests/host/nxaccount_test.c desktop/lib/nxaccount.c desktop/lib/nxpassword.c \
    lib/nxcrypto/src/util.c lib/nxcrypto/src/sha256.c lib/nxcrypto/src/sha512.c lib/nxcrypto/src/hash.c \
    lib/nxcrypto/src/hmac.c lib/nxcrypto/src/pbkdf2.c
run_test lock_flow_test -- -std=gnu11 -O2 -Wall -Wextra -Idesktop/include -Ilib/nxcrypto/include \
    tests/host/lock_flow_test.c desktop/shell/lock_flow.c desktop/lib/nxaccount.c desktop/lib/nxpassword.c \
    lib/nxcrypto/src/util.c lib/nxcrypto/src/sha256.c lib/nxcrypto/src/sha512.c lib/nxcrypto/src/hash.c \
    lib/nxcrypto/src/hmac.c lib/nxcrypto/src/pbkdf2.c
run_test desktop_restart_test -- -std=gnu11 -O1 -Wall -Wextra -idirafter kernel/include -Ilib/nxcrypto/include \
    tests/host/desktop_restart_test.c kernel/src/core/restart_limit.c kernel/src/core/boot_image.c \
    lib/nxcrypto/src/sha256.c lib/nxcrypto/src/util.c
run_test boot_menu_test -- -std=gnu11 -O1 -Wall -Wextra -iquote kernel/include \
    tests/host/boot_menu_test.c kernel/src/video/boot_menu.c
run_test erase_test -- -std=gnu11 -O1 -Wall -Wextra -Idesktop/include \
    tests/host/erase_test.c desktop/shell/erase.c
ERASE_CUT="-std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -D_GNU_SOURCE -idirafter kernel/include -Idesktop/include
    tests/host/erase_powercut_test.c desktop/shell/erase.c kernel/src/fs/vfs.c"
# shellcheck disable=SC2086
run_test erase_powercut_test -- $ERASE_CUT kernel/src/fs/fat.c
# shellcheck disable=SC2086
run_test erase_powercut_nxfs_test -- $ERASE_CUT -DPOWERCUT_NXFS kernel/src/fs/nxfs.c
run_test rescue_flow_test -- -std=c11 -O1 -Wall -Wextra -Idesktop/include \
    tests/host/rescue_flow_test.c desktop/shell/rescue_flow.c
run_test nxsec_test -- -std=c11 -O1 -Wall -Wextra -Idesktop/include \
    tests/host/nxsec_test.c desktop/lib/nxpolicy.c desktop/lib/nxpassword.c
run_test app_drawer_test -- -std=gnu11 -O1 -Wall -Wextra -Wno-unused-function -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -DNX_HOST_PREVIEW -Idesktop/include -Idesktop/shell -Isdk/nxpkg -Ikernel/include/core \
    tests/host/app_drawer_test.c sdk/nxpkg/nxmanifest.c sdk/nxpkg/nxpkg.c
run_test dock_owner_test -- -std=gnu11 -O1 -Wall -Wextra -Wno-unused-function -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -DNX_HOST_PREVIEW -Idesktop/include -Idesktop/shell -Ikernel/include/core -Ikernel/include/drivers tests/host/dock_owner_test.c desktop/lib/nxicons/nxapp_icons.c
run_test nxproc_test -- -std=c11 -O1 -Wall -Wextra -DNX_HOST_PREVIEW -DNXPROC_NO_DEMO -Idesktop/include \
    -Ikernel/include -Ikernel/include/core -Ikernel/include/drivers tests/host/nxproc_test.c desktop/lib/nxproc.c
run_test nxs_clip_test -- -std=c11 -O1 -Wall -Wextra -fsanitize=address,undefined \
    tests/host/nxs_clip_test.c desktop/shell/nxserver/nxs_clip.c desktop/shell/nxserver/nxw_check.c
run_test nxui_cursor_test "$OUT/cursors.ppm" -- -std=c11 -O1 -Wall -Wextra -D_POSIX_C_SOURCE=200809L -DNX_HOST_PREVIEW \
    -Idesktop/include tests/host/nxui_cursor_test.c desktop/shell/nxui_cursor.c desktop/shell/nxserver/nxs_cursor.c \
    desktop/lib/nxcanvas/nxc_core.c desktop/lib/nxcanvas/nxc_math.c desktop/lib/nxcanvas/nxc_paint.c \
    desktop/lib/nxcanvas/nxc_raster.c desktop/lib/nxcanvas/nxc_shapes.c desktop/lib/nxcanvas/nxc_effects.c -lm
run_test nxs_damage_test -- -std=c11 -O1 -Wall -Wextra tests/host/nxs_damage_test.c
run_test nxbus_check_test -- -std=c11 -O1 -Wall -Wextra \
    tests/host/nxbus_check_test.c desktop/shell/nxbus/nxbus_check.c
run_test settings_check_test -- -std=c11 -O1 -Wall -Wextra \
    tests/host/settings_check_test.c desktop/shell/settings_check.c
# NXVideo engine (nxvideo/): containers, decoders, conversion; fixtures in tests/host/data/nxvideo
run_test nxvideo_avi_test -- -std=c11 -O1 -Wall -Wextra -Inxvideo/include -Inxvideo/src tests/host/nxvideo_avi_test.c \
    nxvideo/src/core/io.c nxvideo/src/core/demux.c nxvideo/src/formats/avi.c nxvideo/src/core/util.c nxvideo/src/core/init.c -lm
run_test nxvideo_mp4_test -- -std=c11 -O1 -Wall -Wextra -Inxvideo/include -Inxvideo/src tests/host/nxvideo_mp4_test.c \
    nxvideo/src/formats/mp4.c nxvideo/src/core/util.c nxvideo/src/core/init.c -lm
run_test nxvideo_codec_test -- -std=c11 -O1 -Wall -Wextra -DNXVIDEO_HAVE_H264 -Inxvideo/include -Inxvideo/src tests/host/nxvideo_codec_test.c \
    nxvideo/src/core/frame.c nxvideo/src/core/decoder.c nxvideo/src/codecs/mjpeg.c nxvideo/src/codecs/raw.c \
    nxvideo/src/codecs/pcm.c nxvideo/src/codecs/h264.c nxvideo/src/codecs/h264/*.c nxvideo/src/core/util.c nxvideo/src/core/init.c -lm
run_test nxvideo_convert_test -- -std=c11 -O1 -Wall -Wextra -Inxvideo/include -Inxvideo/src tests/host/nxvideo_convert_test.c \
    nxvideo/src/convert/convert.c nxvideo/src/core/util.c nxvideo/src/core/init.c -lm
run_test nxvideo_player_test -- -std=c11 -O1 -Wall -Wextra -DNXVIDEO_HAVE_H264 -Inxvideo/include -Inxvideo/src tests/host/nxvideo_player_test.c \
    nxvideo/src/core/*.c nxvideo/src/formats/*.c nxvideo/src/codecs/*.c nxvideo/src/codecs/h264/*.c nxvideo/src/convert/*.c -lm
# H.264 decoder: committed streams against ffmpeg checksums, engine decode from MP4 and AVI, damaged input (ASan, UBSan)
run_test nxvideo_h264_test -- -std=c11 -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=undefined \
    -DNXVIDEO_HAVE_H264 -Inxvideo/include -Inxvideo/src tests/host/nxvideo_h264_test.c \
    nxvideo/src/core/*.c nxvideo/src/formats/*.c nxvideo/src/codecs/*.c nxvideo/src/codecs/h264/*.c nxvideo/src/convert/*.c -lm
# NXAudio (nxaudio/): decoders, mixer, output; fixtures in tests/host/data/nxaudio
run_test nxaudio_flac_test -- -std=c11 -O1 -Wall -Wextra -Inxaudio/include -Inxaudio/src tests/host/nxaudio_flac_test.c \
    nxaudio/src/core/*.c nxaudio/src/codecs/*.c nxaudio/src/dsp/*.c nxaudio/src/out/*.c -lm
run_test nxaudio_mp3_test -- -std=c11 -O1 -Wall -Wextra -Inxaudio/include -Inxaudio/src tests/host/nxaudio_mp3_test.c \
    nxaudio/src/core/*.c nxaudio/src/codecs/*.c nxaudio/src/dsp/*.c nxaudio/src/out/*.c -lm
run_test nxaudio_mixer_test -- -std=c11 -O1 -Wall -Wextra -Inxaudio/include -Inxaudio/src tests/host/nxaudio_mixer_test.c \
    nxaudio/src/core/*.c nxaudio/src/codecs/*.c nxaudio/src/dsp/*.c nxaudio/src/out/*.c -lm
run_test nxaudio_hostile_test -- -std=c11 -O1 -Wall -Wextra -Inxaudio/include -Inxaudio/src tests/host/nxaudio_hostile_test.c \
    nxaudio/src/core/*.c nxaudio/src/codecs/*.c nxaudio/src/dsp/*.c nxaudio/src/out/*.c -lm
run_test nxaudio_video_sink_test -- -std=c11 -O1 -Wall -Wextra -Inxaudio/include -Inxaudio/src -Inxvideo/include -Inxvideo/src \
    tests/host/nxaudio_video_sink_test.c nxaudio/src/core/*.c nxaudio/src/codecs/*.c nxaudio/src/dsp/*.c nxaudio/src/out/*.c \
    nxaudio/src/sink/*.c nxvideo/src/core/*.c nxvideo/src/formats/*.c nxvideo/src/codecs/*.c nxvideo/src/convert/*.c -lm
run_test nxw_check_test -- -std=c11 -O1 -Wall -Wextra tests/host/nxw_check_test.c
run_test nxwindow_test -- -std=c11 -O1 -Wall -Wextra -DNX_HOST_PREVIEW -Isdk/nxwindow \
    -Idesktop/include -Ikernel/include/core tests/host/nxwindow_test.c
run_test power_flow_test -- -std=c11 -O1 -Wall -Wextra -Idesktop/include \
    tests/host/power_flow_test.c desktop/shell/power_flow.c
run_test pmm_test -- -std=c11 -O1 -Wall -Wextra -DPMM_HOST_TEST -Ikernel/include -no-pie \
    -Wl,--defsym=_kernel_end=0x200000 tests/host/pmm_test.c
# RAM above 4 GB: the PMM ranges and the page tables built from them (D7)
run_test pmm_high_test -- -std=c11 -O1 -Wall -Wextra -DPMM_HOST_TEST -Ikernel/include -no-pie \
    -Wl,--defsym=_kernel_end=0x200000 tests/host/pmm_high_test.c
run_test page_entry_test -- -std=c11 -O1 -Wall -Wextra -Ikernel/include tests/host/page_entry_test.c
run_test install_confirm_test -- -std=c11 -O1 -Wall -Wextra -Ikernel/include \
    tests/host/install_confirm_test.c kernel/src/core/install_confirm.c
run_test sip_test -- -std=c11 -O1 -Wall -Wextra -Ikernel/include tests/host/sip_test.c
run_test sched_queue_test -- -std=c11 -O1 -Wall -Wextra -Ikernel/include tests/host/sched_queue_test.c
run_test virtio_proto_test -- -std=c11 -O1 -Wall -Wextra -Ikernel/include \
    tests/host/virtio_proto_test.c kernel/src/drivers/graphics/virtio_proto.c

# nxgfx_canvas_test needs the host build of the render library first
if make -C gui/nxrender_c host-test-lib > "$OUT/nxrender_host_lib.log" 2>&1; then
    run_test nxgfx_canvas_test resources/fonts/NXSans/NXSans-Text.ttf "$OUT/nxgfx.ppm" -- \
        -std=c11 -O1 -Wall -Wextra -Igui/nxrender_c/include tests/host/nxgfx_canvas_test.c \
        gui/nxrender_c/build/host/libnxrender_host.a -lm
else
    RAN+=(nxgfx_canvas_test)
    echo "  FAIL  nxgfx_canvas_test (host render library build; see $OUT/nxrender_host_lib.log)"
    FAILED=$((FAILED + 1)); FAILED_NAMES+=(nxgfx_canvas_test)
fi

# run_suite <name> <make arguments>
# Runs a library's own host test target; its log goes to $OUT/<name>.log.
run_suite() {
    local name="$1"; shift
    local log="$OUT/$name.log"
    if make "$@" > "$log" 2>&1; then
        echo "  PASS  $name"
        PASSED=$((PASSED + 1))
    else
        echo "  FAIL  $name (see $log)"
        tail -15 "$log" | sed 's/^/        /'
        FAILED=$((FAILED + 1)); FAILED_NAMES+=("$name")
    fi
}

# Crypto and TLS: known-answer, Wycheproof and handshake tests. The
# Wycheproof vectors are fetched once (tests/host/crypto_fetch_vectors.sh).
run_suite nxcrypto_tests -C lib/nxcrypto test
run_suite nxtls_tests -C lib/nxtls test
# HTTP/1.1 client: canned server answers (truncated, oversized, malformed
# chunked, redirect loops, https -> http), timeouts on a virtual clock
run_suite nxhttp_tests -C lib/nxhttp test
# The constant-time check needs Valgrind; say so when it is missing.
if command -v valgrind > /dev/null 2>&1; then
    run_suite nxcrypto_ct_test -C lib/nxcrypto ct-test
else
    echo "  SKIP  nxcrypto_ct_test (valgrind not installed)"
fi
# run_script <name>: runs tests/host/<name>.sh; its log goes to $OUT/<name>.log.
run_script() {
    local name="$1" log="$OUT/$1.log"
    if "tests/host/$name.sh" > "$log" 2>&1; then
        echo "  PASS  $name"
        PASSED=$((PASSED + 1))
    else
        echo "  FAIL  $name (see $log)"
        tail -15 "$log" | sed 's/^/        /'
        FAILED=$((FAILED + 1)); FAILED_NAMES+=("$name")
    fi
}
# The store tool: builds, signs and checks a small store with throwaway keys
run_script nxstore_tool_test
# The NXFS image tool: round trips, partitions, and damage "check" must see
run_script nxfs_tool_test
# The check for writable and executable memory refuses each kind of bad file
run_script elf_segments_test
# nxlibc: printf, scanf, strtod, math, malloc, stdio, time and ABI checks
run_suite nxlibc_tests -C sdk/libc check-host

# Desktop preview harness (desktop/tools/preview): the real shell compiled
# for this machine (ASan, UBSan) must build and render a frame that is not
# one flat colour. Built from scratch: its Makefile tracks no headers.
preview_check() {
    local dir="$OUT/preview" log="$OUT/desktop_preview.log"
    rm -rf "$dir" && mkdir -p "$dir" && dir="$(cd "$dir" && pwd)" || return 1
    make -j"$(nproc)" -C desktop/tools/preview OBJ="$dir" EXTRA_CFLAGS="${EXTRA[*]}" > "$log" 2>&1 || return 1
    "$dir/preview" -v -n 90 -o "$dir/desktop.png" >> "$log" 2>&1 || return 1
    if grep -q 'runtime error:' "$log"; then echo "UBSan reported an error" >> "$log"; return 1; fi
    # The PNG is stored uncompressed, so its bytes are the pixels
    local values
    values=$(od -An -v -tu1 -w1 "$dir/desktop.png" | sort -u | wc -l)
    if [ "$values" -lt 64 ]; then echo "the frame is blank ($values byte values)" >> "$log"; return 1; fi
}
if preview_check; then
    echo "  PASS  desktop_preview"
    PASSED=$((PASSED + 1))
else
    echo "  FAIL  desktop_preview (see $OUT/desktop_preview.log)"
    grep -E ': error:|fatal error:|undefined reference|runtime error:|FAILED|^the frame|AddressSanitizer' "$OUT/desktop_preview.log" | head -15 | sed 's/^/        /'
    FAILED=$((FAILED + 1)); FAILED_NAMES+=(desktop_preview)
fi

# Every tests/host/*.c must have been run above. The names come from the runs
# themselves: a list kept by hand lost names in merges.
for f in tests/host/*.c; do
    base="$(basename "$f" .c)"
    found=0
    for k in "${RAN[@]}"; do [ "$k" = "$base" ] && found=1; done
    for p in "${SUITE_PREFIXES[@]}"; do [[ "$base" == "$p"* ]] && found=1; done
    if [ $found -eq 0 ]; then
        echo "  FAIL  $base (nothing in scripts/run_host_tests.sh runs tests/host/$base.c)"
        FAILED=$((FAILED + 1)); FAILED_NAMES+=("$base")
    fi
done

echo "[HOST-TESTS] $PASSED passed, $FAILED failed${FAILED_NAMES[*]:+: ${FAILED_NAMES[*]}}"
[ $FAILED -eq 0 ]
