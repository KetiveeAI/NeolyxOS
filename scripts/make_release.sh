#!/bin/bash
#
# NeolyxOS - build and check a release candidate from a clean checkout.
#
# Clones one commit into a new folder, builds the image there, runs the
# checks on that image and writes the results to an output folder:
#
#   neolyxos-LABEL.img         the image, only when every check passed
#   neolyxos-LABEL.img.sha256  its SHA-256 (sha256sum --check reads it)
#   kernel.elf                 the symbols of this kernel, for crash reports
#   build-record.md            commit, tools, host, every check and its result
#   logs/                      the output of every step
#
# It does not tag, upload, publish or sign anything, and changes nothing in
# the checkout it is started from. Those steps are the owner's:
# docs/release/release-procedure.md.
#
# Usage: scripts/make_release.sh --label NAME [options]
#   --label NAME     name of the candidate, such as beta-rc1 (a-z 0-9 . -)
#   --commit REF     what to build (default: origin/main as last fetched)
#   --out DIR        output folder; must be new or empty
#                    (default: build/release/LABEL)
#   --checks SET     full (default): everything a candidate needs, several
#                      hours of VM time
#                    quick: registry, host tests, loader, image contents and
#                      one boot. The record then says NOT A CANDIDATE
#   --work DIR       where the checkout and the disks of the VMs go
#                    (default: /var/tmp; needs about 5 GB, not in memory)
#   --keep-work      keep the checkout afterwards
#
# Exit status: 0 when every check of the set passed, 1 when one failed or
# something did not build, 2 on bad usage.
#
# Needs what build_all.sh and the VM scripts need (GCC 15, REOX, QEMU, OVMF,
# mtools), and network access for the test vectors, nettest and tlstest. Runs one
# VM at a time and waits up to 90 minutes before each step for other VMs.
#
# Copyright (c) 2025 KetiveeAI

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
LABEL=""
REF="origin/main"
OUT=""
CHECKS=full
WORKROOT=/var/tmp
KEEP=0

log()  { echo "[RELEASE] $*"; }
fail() { echo "[RELEASE] ERROR: $*" >&2; exit 2; }

while [ $# -gt 0 ]; do
    case "$1" in
        --label)     [ $# -ge 2 ] || fail "--label needs a name"; LABEL="$2"; shift 2 ;;
        --commit)    [ $# -ge 2 ] || fail "--commit needs a commit"; REF="$2"; shift 2 ;;
        --out)       [ $# -ge 2 ] || fail "--out needs a folder"; OUT="$2"; shift 2 ;;
        --checks)    [ $# -ge 2 ] || fail "--checks needs full or quick"; CHECKS="$2"; shift 2 ;;
        --work)      [ $# -ge 2 ] || fail "--work needs a folder"; WORKROOT="$2"; shift 2 ;;
        --keep-work) KEEP=1; shift ;;
        -h|--help)   sed -n '2,/^# Copyright/p' "$0"; exit 0 ;;
        *)           fail "unknown option: $1 (see --help)" ;;
    esac
done

# ---- Validate input ----
[ -n "$LABEL" ] || fail "--label is required, such as --label beta-rc1"
case "$LABEL" in *[!a-z0-9.-]*|[!a-z0-9]*|*..*) fail "--label may hold a-z, 0-9, dots and dashes" ;; esac
case "$CHECKS" in full|quick) ;; *) fail "--checks must be full or quick" ;; esac
for tool in git gcc make mcopy mdir sha256sum strings pgrep ss; do
    command -v "$tool" > /dev/null 2>&1 || fail "'$tool' not found"
done
# A test image trusts throwaway keys; it must never be built by accident
for v in NEOLYX_TEST_PACKAGES NEOLYX_TEST_STORE NX_SKIP_REOX_APPS NX_SKIP_CXX_APPS KCFLAGS EXTRA_CFLAGS DESKTOP_CRASH_TEST VIRTIO_GPU_TEST PMM_STRESS; do
    [ -z "${!v:-}" ] || fail "$v is set: it changes what is on the image. Unset it first"
done
COMMIT="$(git -C "$ROOT" rev-parse --verify --quiet "$REF^{commit}")" || fail "no such commit: $REF"
[ -n "$OUT" ] || OUT="$ROOT/build/release/$LABEL"
if [ -e "$OUT" ] && [ -n "$(ls -A "$OUT" 2>&1)" ]; then fail "$OUT is not empty; a candidate is never overwritten"; fi
mkdir -p "$OUT/logs" || fail "cannot create $OUT"
OUT="$(cd "$OUT" && pwd)" || fail "cannot open $OUT"

WORK="$(mktemp -d "$WORKROOT/nxrel.XXXXXX")" || fail "cannot create a folder in $WORKROOT"
cleanup() {
    if [ "$KEEP" -eq 1 ]; then log "checkout kept: $WORK/src"; else rm -rf "$WORK"; fi
}
trap cleanup EXIT
mkdir -p "$WORK/tmp"
export TMPDIR="$WORK/tmp"
SRC="$WORK/src"

STATUS=0
RESULTS=()      # "name|result|seconds|log"
START="$(date -u +%Y-%m-%dT%H:%M:%SZ)"

# step NAME LOG COMMAND...: runs it in the checkout and notes the result
step() {
    local name="$1" file="logs/$2.log" t0 rc
    shift 2
    t0=$(date +%s)
    log "$name ..."
    (cd "$SRC" && "$@") > "$OUT/$file" 2>&1
    rc=$?
    if [ $rc -eq 0 ]; then
        RESULTS+=("$name|PASS|$(( $(date +%s) - t0 ))|$file")
        log "$name: PASS"
        return 0
    fi
    RESULTS+=("$name|**FAIL** (exit $rc)|$(( $(date +%s) - t0 ))|$file")
    log "$name: FAIL, see $OUT/$file"
    STATUS=1
    return 1
}

# Other VMs change the timing, and the largest VM here takes 4 GiB. Waits up
# to WAIT_MIN minutes for no QEMU, GUEST_GB + 6 GB of free memory, and the
# ports of the regression's own servers (8080, 8443).
WAIT_MIN=90
quiet_host() {   # quiet_host GUEST_GB
    local need=$(( ($1 + 6) * 1048576 )) t0=$SECONDS free ports
    while :; do
        free="$(awk '/^MemAvailable:/ { print $2 }' /proc/meminfo)"
        ports="$(ss -Hltn 'sport = :8080 or sport = :8443' | awk '{ print $4 }' | tr '\n' ' ')"
        if ! pgrep -x 'qemu-system-x86' > /dev/null && [ "${free:-0}" -ge "$need" ] && [ -z "$ports" ]; then return 0; fi
        if [ $((SECONDS - t0)) -ge $((WAIT_MIN * 60)) ]; then
            echo "the machine did not get quiet in $WAIT_MIN minutes: $(( ${free:-0} / 1048576 )) GB free, VMs: $(pgrep -c -x 'qemu-system-x86'), ports in use: ${ports:-none}"
            return 1
        fi
        sleep 5
    done
}
# vm_step GUEST_GB NAME LOG COMMAND...: a step that starts VMs
vm_step() {
    local gb="$1"; shift
    local name="$1" file="$2"
    log "waiting for a quiet machine ($gb GiB VM) ..."
    if ! quiet_host "$gb" > "$OUT/logs/$file.log"; then
        cat "$OUT/logs/$file.log"
        RESULTS+=("$name|**NOT RUN**, machine busy|0|logs/$file.log"); STATUS=1
        return 1
    fi
    step "$@"
}

# ---- Checks of our own ----
image_file() { mcopy -n -i "$SRC/neolyx.img" "::$1" -; }

# The loader on the image is the one just built, not the committed copy
check_loader() {
    make -C boot check || return 1
    make -B -C boot || return 1
    image_file /EFI/BOOT/BOOTX64.EFI | cmp - boot/BOOTX64.EFI && echo "the loader on the image was built from this commit"
}

check_contents() {
    local bad=0 dest dir key
    # shellcheck source=scripts/lib/image_apps.sh disable=SC1091
    . scripts/lib/image_apps.sh
    image_apps_load "$SRC" || return 1
    for dest in "${IMAGE_APP_DESTS[@]}"; do
        mdir -i neolyx.img "::$dest" > /dev/null 2>&1 || { echo "missing on the image: $dest"; bad=1; }
    done
    # Only the keys committed in config/ may be trusted
    for dir in packages store; do
        while read -r key; do
            [ -n "$key" ] || continue
            if [ "$dir" = packages ]; then set -- "config/package-keys/$key"; else set -- "config/store/roots/$key"; fi
            image_file "/System/Library/Keys/$dir/$key" | cmp -s - "$1" || { echo "a key that is not in config/: $dir/$key"; bad=1; }
        done < <(mdir -b -i neolyx.img "::/System/Library/Keys/$dir" 2> /dev/null | tr -d '\r' | sed 's|.*/||')
    done
    for f in /System/Config/setup_complete.nlc /System/Security/accounts.nlc /EFI/BOOT/diagnose.flg; do
        if mdir -i neolyx.img "::$f" > /dev/null 2>&1; then echo "must not be on a release image: $f"; bad=1; fi
    done
    # Nothing about the person who built it
    if strings -n 6 neolyx.img | grep -F -e "$HOME/" -e "/home/" | sort -u | grep .; then
        echo "paths from the build machine are on the image"; bad=1
    fi
    [ $bad -eq 0 ] && echo "image contents are as listed"
}

# This test needs a desktop with crash keys. It is built in a second checkout,
# so the image that is handed over never has them.
check_crash() {
    local copy="$WORK/crash"
    git clone -q --no-checkout "$SRC" "$copy" && git -C "$copy" checkout -q --detach "$COMMIT" || return 1
    cd "$copy" || return 1
    EXTRA_CFLAGS=-DDESKTOP_CRASH_TEST DESKTOP_CRASH_TEST=1 ./build_all.sh clean \
        && DESKTOP_CRASH_TEST=1 ./rebuild_image.sh \
        && scripts/qemu_setup_test.sh --cpus 1 --mem 1G --out "$OUT/logs/crash-setup" --keep-disk "$WORK/account.img" \
        && scripts/qemu_desktop_crash_test.py --image "$copy/neolyx.img" --account-image "$WORK/account.img" --out "$OUT/logs/crash"
}

# ---- Clean checkout and build ----
log "$LABEL from $COMMIT, checks: $CHECKS"
if ! git clone -q --no-checkout "$ROOT" "$SRC" > "$OUT/logs/checkout.log" 2>&1 \
    || ! git -C "$SRC" checkout -q --detach "$COMMIT" >> "$OUT/logs/checkout.log" 2>&1; then
    cat "$OUT/logs/checkout.log" >&2
    fail "cannot check out $COMMIT"
fi
SHA=""
if step "Build with the GCC 15 error flags" build ./build_all.sh --werror \
    && step "Boot image" image ./rebuild_image.sh; then
    SHA="$(sha256sum "$SRC/neolyx.img" | cut -d' ' -f1)"
    cp "$SRC/neolyx.img" "$WORK/release.img" && cp "$SRC/kernel/kernel.elf" "$OUT/kernel.elf" || STATUS=1

    # ---- Checks ----
    step "Loader built from source, own code only" loader check_loader
    step "Image contents" contents check_contents
    step "Syscall registry" registry scripts/check_syscall_registry.sh
    if [ "$CHECKS" = quick ]; then
        step "Host tests" host-tests scripts/run_host_tests.sh --werror --out "$OUT/logs/host-tests"
        vm_step 1 "One boot, 1 CPU and 1 GiB" boot scripts/qemu_run.sh --wait-vm $((WAIT_MIN * 60)) --cpus 1 --mem 1G --run fdtest --run wintest:300 --out "$OUT/logs/boot"
    else
        # Includes the host tests
        vm_step 4 "Regression, profiles low and normal" regression scripts/regression.sh --skip-build --wait-vm $((WAIT_MIN * 60)) --out "$OUT/logs/regression"
        vm_step 1 "Setup, sign-in and lock screen" setup scripts/qemu_setup_test.sh --cpus 1 --mem 1G --out "$OUT/logs/setup"
        vm_step 2 "Shut Down and Restart" power scripts/qemu_power_test.sh --out "$OUT/logs/power"
        vm_step 2 "Power cut during an app install" powercut scripts/qemu_install_powercut_test.py --out "$OUT/logs/powercut"
        vm_step 2 "Removing an app" uninstall scripts/qemu_uninstall_test.py --out "$OUT/logs/uninstall"
        vm_step 2 "The desktop comes back after a crash" crash check_crash
        vm_step 2 "Store downloads" store scripts/qemu_store_test.py --out "$OUT/logs/store"
        vm_step 2 "Store app" store-app scripts/qemu_store_app_test.py --out "$OUT/logs/store-app"
    fi
    # The tests boot copies. What is handed over is what was built.
    if [ "$(sha256sum "$SRC/neolyx.img" | cut -d' ' -f1)" != "$SHA" ]; then
        RESULTS+=("Image unchanged by the checks|**FAIL**|0|-"); STATUS=1
    else
        RESULTS+=("Image unchanged by the checks|PASS|0|-")
    fi
fi

# ---- Output ----
IMG="neolyxos-$LABEL.img"
if [ $STATUS -eq 0 ]; then
    if cp "$WORK/release.img" "$OUT/$IMG" && (cd "$OUT" && echo "$SHA  $IMG" > "$IMG.sha256" && sha256sum --check --quiet "$IMG.sha256"); then
        :
    else
        rm -f "$OUT/$IMG" "$OUT/$IMG.sha256"
        STATUS=1
        RESULTS+=("Image written to the output folder|**FAIL**|0|-")
    fi
fi
if [ $STATUS -ne 0 ]; then verdict="FAILED. No image was written"
elif [ "$CHECKS" != full ]; then verdict="NOT A CANDIDATE: only the quick checks ran"
else verdict="every check passed"
fi

REOX="$(. "$SRC/sdk/toolchain.env" 2> /dev/null; echo "${REOX_ROOT:-}")"
[ -n "${REOX_ROOT:-}" ] && REOX="$REOX_ROOT"
reox_commit="$(git -C "$REOX" rev-parse HEAD 2> /dev/null || echo unknown)"
[ -z "$(git -C "$REOX" status --porcelain --untracked-files=no 2> /dev/null)" ] || reox_commit="$reox_commit, **with uncommitted changes**"
reoxc="$(. "$SRC/sdk/toolchain.env" 2> /dev/null; echo "${REOXC_HOST_PATH:-}")"
[ -n "${REOX_ROOT:-}" ] && reoxc="$REOX_ROOT/target/release/reoxc"
on_main="no"
git -C "$ROOT" merge-base --is-ancestor "$COMMIT" origin/main 2> /dev/null && on_main="yes"
{
    echo "# Build record: $LABEL"
    echo
    echo "**Result: $verdict.**"
    echo
    echo "| | |"
    echo "|---|---|"
    echo "| Commit | \`$COMMIT\` |"
    echo "| Subject | $(git -C "$SRC" log -1 --format=%s | tr '|' '/') |"
    echo "| On \`origin/main\` | $on_main |"
    echo "| Image SHA-256 | \`${SHA:-not built}\` |"
    echo "| Loader SHA-256 | \`$(sha256sum "$SRC/boot/BOOTX64.EFI" 2> /dev/null | cut -d' ' -f1)\` |"
    echo "| Checks | $CHECKS |"
    echo "| Started, ended (UTC) | $START, $(date -u +%Y-%m-%dT%H:%M:%SZ) |"
    echo "| REOX checkout | $reox_commit |"
    echo "| reoxc used, SHA-256 | \`$(sha256sum "$reoxc" 2> /dev/null | cut -d' ' -f1)\` |"
    echo "| Tools | GCC $(gcc -dumpfullversion), $(ld --version | head -1), $(qemu-system-x86_64 --version 2> /dev/null | head -1) |"
    echo "| Host | $(uname -sr), $(nproc) CPUs, KVM $([ -w /dev/kvm ] && echo yes || echo no) |"
    echo
    echo "| Check | Result | Seconds | Log |"
    echo "|---|---|---|---|"
    for r in "${RESULTS[@]}"; do echo "| ${r//|/ | } |"; done
    echo
    echo "Building the same commit again gives another SHA-256: the FAT volume number"
    echo "and the file times differ. The checks above ran on the image with this one."
    echo
    echo "Not tagged, signed or published. Next steps: \`docs/release/release-procedure.md\`."
} > "$OUT/build-record.md"

log "$verdict"
log "record: $OUT/build-record.md"
exit $STATUS
