#!/bin/bash
#
# NeolyxOS - first-run Setup end to end in QEMU.
#
# Boots a private copy of the image WITHOUT the Setup marker, so the Setup
# assistant opens. Types through every page with QEMU monitor key presses,
# creates the account, and waits for the desktop. Then powers the VM off,
# boots the same disk copy again and checks that:
#   - Setup does not open again (the marker is there),
#   - the account record exists and loads (desktop log line),
#   - the session user is the new account (the Terminal opens for it).
# The image given is never changed.
#
# Usage: scripts/qemu_setup_test.sh [options]
#   --image FILE        image to boot (default: neolyx.img)
#   --out DIR           output folder (default: build/qemu-setup)
#   --boot-timeout SEC  seconds to wait for Setup / the desktop (default: 360)
#   --cpus N            virtual CPUs (default: 2)
#   --mem SIZE          QEMU memory size (default: 2G)
#   --bad-password      first type a password the policy refuses and check
#                       that Setup stays on the account page
#   --block-store       put a plain file where the /System/Security folder
#                       goes, so saving the account fails. Checks that Setup
#                       shows the error, stops, offers Try Again (back to the
#                       account page) and writes no marker. No second boot.
#
# Output in --out: serial-1.log (Setup boot), serial-2.log (second boot),
# setup-done.ppm (Done page), desktop.ppm (desktop after Setup),
# reboot.ppm (desktop after the reboot), terminal.ppm (whoami in the
# Terminal after the reboot), summary.txt.
# Exit status: 0 when every check passed, 1 otherwise, 2 on bad usage.
#
# The test account is "Test User" / testuser with a throwaway password that
# exists only in this script and in the disposable image copy.
#
# Needs: qemu-system-x86_64, OVMF, mtools, nc (OpenBSD netcat, for -U).
#
# Copyright (c) 2025 KetiveeAI

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IMAGE="$ROOT/neolyx.img"
OUT="$ROOT/build/qemu-setup"
BOOT_TIMEOUT=360
CPUS=2
MEM=2G
BAD_PW=0
BLOCK=0

FULL_NAME="Test User"
ACCOUNT="testuser"
PASSWORD="Neolyx-Beta7"      # test value for this disposable VM only
WEAK_PASSWORD="password"     # on the common-password list

log()  { echo "[SETUP-TEST] $*"; }
fail() { echo "[SETUP-TEST] ERROR: $*" >&2; exit 2; }

while [ $# -gt 0 ]; do
    case "$1" in
        --image)        [ $# -ge 2 ] || fail "--image needs a file"; IMAGE="$2"; shift 2 ;;
        --out)          [ $# -ge 2 ] || fail "--out needs a folder"; OUT="$2"; shift 2 ;;
        --boot-timeout) [ $# -ge 2 ] || fail "--boot-timeout needs seconds"; BOOT_TIMEOUT="$2"; shift 2 ;;
        --cpus)         [ $# -ge 2 ] || fail "--cpus needs a number"; CPUS="$2"; shift 2 ;;
        --mem)          [ $# -ge 2 ] || fail "--mem needs a size"; MEM="$2"; shift 2 ;;
        --bad-password) BAD_PW=1; shift ;;
        --block-store)  BLOCK=1; shift ;;
        -h|--help)      sed -n '2,37p' "$0"; exit 0 ;;
        *)              fail "unknown option: $1 (see --help)" ;;
    esac
done

case "$BOOT_TIMEOUT" in ''|*[!0-9]*) fail "--boot-timeout must be a number" ;; esac
case "$CPUS" in ''|*[!0-9]*) fail "--cpus must be a number" ;; esac
case "$MEM" in *[!0-9MG]*|'') fail "--mem must look like 1024M or 2G" ;; esac
[ -f "$IMAGE" ] || fail "image not found: $IMAGE (run ./build_all.sh and ./rebuild_image.sh)"
for tool in qemu-system-x86_64 mcopy mdir mdel mrd nc; do
    command -v "$tool" >/dev/null 2>&1 || fail "'$tool' not found"
done
OVMF=""
for f in /usr/share/ovmf/OVMF.fd /usr/share/OVMF/OVMF.fd /usr/share/qemu/OVMF.fd; do
    [ -f "$f" ] && { OVMF="$f"; break; }
done
[ -n "$OVMF" ] || fail "OVMF firmware not found"

mkdir -p "$OUT" || fail "cannot create $OUT"
SUMMARY="$OUT/summary.txt"
: > "$SUMMARY"
WORK="$(mktemp -d)"
MON="$WORK/monitor.sock"
QEMU_PID=""
STATUS=0

summary() { echo "$1=$2" >> "$SUMMARY"; }
check() {   # check NAME CONDITION-RESULT(0/1)
    if [ "$2" -eq 0 ]; then log "PASS $1"; summary "$1" pass
    else log "FAIL $1"; summary "$1" fail; STATUS=1; fi
}

stop_qemu() {
    if [ -n "$QEMU_PID" ] && kill -0 "$QEMU_PID" 2>/dev/null; then
        printf 'quit\n' | nc -U -N "$MON" >/dev/null 2>&1
        for _ in 1 2 3 4 5; do kill -0 "$QEMU_PID" 2>/dev/null || break; sleep 1; done
        kill "$QEMU_PID" 2>/dev/null; sleep 1; kill -9 "$QEMU_PID" 2>/dev/null
    fi
    QEMU_PID=""
}
cleanup() { stop_qemu; rm -rf "$WORK"; }
trap cleanup EXIT

# ---- Private copy without the Setup marker or any account ----
cp "$IMAGE" "$WORK/disk.img" || fail "cannot copy $IMAGE"
for f in ::/System/Config/setup_complete.nlc ::/System/Security/accounts.nlc \
         ::/System/Security/accounts.nlc.new; do
    mdel -i "$WORK/disk.img" "$f" >/dev/null 2>&1 || true
done

if [ "$BLOCK" -eq 1 ]; then
    mdel -i "$WORK/disk.img" ::/System/Security/accounts.nlc >/dev/null 2>&1 || true
    mrd -i "$WORK/disk.img" ::/System/Security >/dev/null 2>&1 || true
    printf 'not a folder\n' | mcopy -o -i "$WORK/disk.img" - ::/System/Security \
        || fail "cannot place the blocking file"
fi

ACCEL=(-accel tcg)
if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then ACCEL=(-enable-kvm -cpu host); fi

boot() {   # boot SERIAL-FILE
    SERIAL="$1"
    : > "$SERIAL"
    rm -f "$MON"
    qemu-system-x86_64 "${ACCEL[@]}" -bios "$OVMF" \
        -machine usb=off \
        -device ahci,id=ahci0 \
        -drive file="$WORK/disk.img",format=raw,if=none,id=boot \
        -device ide-hd,drive=boot,bus=ahci0.0 \
        -m "$MEM" -smp "$CPUS" \
        -netdev user,id=net0 -device e1000,netdev=net0 \
        -display none -serial file:"$SERIAL" \
        -monitor unix:"$MON",server,nowait \
        -no-reboot &
    QEMU_PID=$!
}

mon() { printf '%s\n' "$1" | nc -U -N "$MON" >/dev/null 2>&1; }
key() { mon "sendkey $1"; sleep "${2:-0.25}"; }

# Lines appended to SERIAL after line $1 contain fixed string $2.
seen_after() { tail -n +"$(( $1 + 1 ))" "$SERIAL" | tr -d '\r' | grep -qF -- "$2"; }
lines() { wc -l < "$SERIAL"; }

wait_for() {   # wait_for TEXT SECONDS [FROM-LINE]
    local text="$1" limit="$2" from="${3:-0}" t0
    t0=$(date +%s)
    while [ $(( $(date +%s) - t0 )) -lt "$limit" ]; do
        seen_after "$from" "$text" && return 0
        kill -0 "$QEMU_PID" 2>/dev/null || return 1
        grep -aqE 'KERNEL EXCEPTION|KERNEL PANIC' "$SERIAL" && return 1
        sleep 1
    done
    return 1
}

# Type a string: lowercase, uppercase (shift), digits, space, '-', '.'.
type_text() {
    local s="$1" i ch
    for ((i = 0; i < ${#s}; i++)); do
        ch="${s:i:1}"
        case "$ch" in
            [a-z0-9]) key "$ch" 0.12 ;;
            [A-Z])    key "shift-$(echo "$ch" | tr 'A-Z' 'a-z')" 0.12 ;;
            ' ')      key spc 0.12 ;;
            '-')      key minus 0.12 ;;
            '.')      key dot 0.12 ;;
            *)        fail "type_text: unsupported character" ;;
        esac
    done
}

# Press Enter and wait for the next "[SETUP] page: NAME" line.
next_page() {   # next_page EXPECTED-PAGE
    local from
    from=$(lines)
    key ret 0.2
    if wait_for "[SETUP] page: $1" 20 "$from"; then sleep 1.2; return 0; fi
    log "page '$1' did not appear"
    return 1
}

shot() { mon "screendump $WORK/$1"; sleep 2; [ -s "$WORK/$1" ] && cp "$WORK/$1" "$OUT/$1"; }

# ================= Boot 1: Setup =================
log "boot 1: fresh disk, expecting Setup"
boot "$OUT/serial-1.log"
if ! wait_for "[SETUP] no setup-completed marker, starting first-run setup" "$BOOT_TIMEOUT"; then
    check setup_opened 1
    exit 1
fi
check setup_opened 0
wait_for "[DESKTOP] Initial render complete" 120 || true
sleep 3

flow_ok=0
{
    next_page language && next_page region && next_page accessibility &&
    next_page network && next_page account
} && flow_ok=1

if [ "$flow_ok" -eq 1 ]; then
    type_text "$FULL_NAME"; key tab              # account name is derived: testuser
    key tab                                     # password
    if [ "$BAD_PW" -eq 1 ]; then
        type_text "$WEAK_PASSWORD"; key tab; type_text "$WEAK_PASSWORD"
        from=$(lines); key ret 0.5
        wait_for "[SETUP] continue blocked by validation" 10 "$from"; check weak_password_refused $?
        # Focus is still on Verify: clear it, then Password.
        for ((i = 0; i < ${#WEAK_PASSWORD}; i++)); do key backspace 0.08; done
        key shift-tab
        for ((i = 0; i < ${#WEAK_PASSWORD}; i++)); do key backspace 0.08; done
    fi
    type_text "$PASSWORD"; key tab              # verify
    type_text "$PASSWORD"
    { next_page ketivee-id && next_page privacy && next_page appearance && next_page setting-up; } || flow_ok=0
fi
check setup_pages_walked $(( flow_ok == 1 ? 0 : 1 ))

if [ "$flow_ok" -eq 1 ] && [ "$BLOCK" -eq 1 ]; then
    wait_for "[SETUP] account not saved, waiting for the user to try again" 60; check save_failure_reported $?
    sleep 3
    ! seen_after 0 "[SETUP] page: done"; check stays_on_setting_up $?
    ! seen_after 0 "setup-completed marker written"; check no_marker_after_failure $?
    shot setup-failed.ppm
    from=$(lines)
    key ret 0.2
    wait_for "[SETUP] page: account" 20 "$from"; check try_again_returns_to_account $?
    sleep 2
    shot account-retry.ppm
    ! grep -aqF -- "$PASSWORD" "$OUT/serial-1.log"; check password_not_logged $?
    stop_qemu
    mdir -i "$WORK/disk.img" ::/System/Config/setup_complete.nlc >/dev/null 2>&1
    [ $? -ne 0 ]; check marker_absent_on_disk $?
    summary status "$([ "$STATUS" -eq 0 ] && echo pass || echo fail)"
    log "summary: $SUMMARY"
    exit "$STATUS"
fi

if [ "$flow_ok" -eq 1 ]; then
    wait_for "[SETUP] page: done" 60; check setup_reached_done $?
    seen_after 0 "[SETUP] account created"; check account_created $?
    ! seen_after 0 "accounts service unavailable"; check no_unsupported_account $?
    sleep 2
    shot setup-done.ppm
    from=$(lines)
    key ret 0.2
    wait_for "[SETUP] assistant closed" 20 "$from"; check setup_closed $?
    sleep 4
    shot desktop.ppm
fi

# Secrets must never reach the log.
! grep -aqF -- "$PASSWORD" "$OUT/serial-1.log"; check password_not_logged $?
summary boot1_lines "$(wc -l < "$OUT/serial-1.log")"
sleep 3
stop_qemu

# ================= Boot 2: same disk =================
log "boot 2: same disk, Setup must not open"
boot "$OUT/serial-2.log"
if wait_for "[DESKTOP] Initial render complete" "$BOOT_TIMEOUT"; then
    check reboot_desktop_ready 0
else
    check reboot_desktop_ready 1
fi
seen_after 0 "[SETUP] setup-completed marker found, assistant inactive"; check setup_not_rerun $?
seen_after 0 "[ACCOUNT] loaded account $ACCOUNT"; check account_persisted $?
sleep 5
shot reboot.ppm
# The Terminal's shell takes the session user from the saved settings:
# open it with NX+Space, "shell", Down, Return, and run whoami.
from=$(lines)
key meta_l-spc 1
type_text "shell"
sleep 1
key down 0.5                                  # select the first result (Shell)
key ret 1
wait_for "[SHELL] opened for $ACCOUNT" 30 "$from"; check terminal_user_is_account $?
sleep 2
type_text "whoami"; key ret 1
sleep 2
shot terminal.ppm
! grep -aqF -- "$PASSWORD" "$OUT/serial-2.log"; check password_not_logged_reboot $?
stop_qemu

# Show what is on the disk now (names only, never the content).
mdir -i "$WORK/disk.img" ::/System/Security > "$OUT/security-dir.txt" 2>&1 || true

summary status "$([ "$STATUS" -eq 0 ] && echo pass || echo fail)"
log "summary: $SUMMARY"
exit "$STATUS"
