#!/bin/bash
#
# NeolyxOS - Shut Down and Restart keep files and end the machine (S9).
#
# On one private copy of the image, three boots:
#   boot 1: run /apps/powertest (writes a token, fsyncs it), then pick
#           Shut Down... in the desktop's system menu and confirm. QEMU must
#           exit by itself (ACPI S5) within the time limit.
#   boot 2: run /apps/powertest: it must FIND boot 1's token. It writes a
#           new one; then Restart... from the system menu. QEMU runs with
#           -no-reboot, so a reset also ends it by itself.
#   boot 3: run /apps/powertest: it must FIND boot 2's token.
#
# Pointer: the system menu (power symbol) is at the far left of the menu
# bar; the pointer is pushed to the top-left corner first, so the screen
# size does not matter. The menu is then walked with the arrow keys and
# the dialog confirmed with Return (its default button).
#
# Usage: scripts/qemu_power_test.sh [--image FILE] [--out DIR] [--off-timeout SEC]
# Output in --out: serial-1.log, serial-2.log, serial-3.log, summary.txt.
# Exit status: 0 when every check passed, 1 otherwise, 2 on bad usage.
#
# Needs: qemu-system-x86_64, OVMF, mtools, nc (OpenBSD netcat).
#
# Copyright (c) 2025 KetiveeAI

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IMAGE="$ROOT/neolyx.img"
OUT="$ROOT/build/qemu-power"
BOOT_TIMEOUT=300
OFF_TIMEOUT=90
READY_LINE='[DESKTOP] Initial render complete'

log()  { echo "[QEMU-POWER] $*"; }
fail() { echo "[QEMU-POWER] ERROR: $*" >&2; exit 2; }

while [ $# -gt 0 ]; do
    case "$1" in
        --image)       [ $# -ge 2 ] || fail "--image needs a file"; IMAGE="$2"; shift 2 ;;
        --out)         [ $# -ge 2 ] || fail "--out needs a folder"; OUT="$2"; shift 2 ;;
        --off-timeout) [ $# -ge 2 ] || fail "--off-timeout needs seconds"; OFF_TIMEOUT="$2"; shift 2 ;;
        -h|--help)     sed -n '2,24p' "$0"; exit 0 ;;
        *)             fail "unknown option: $1" ;;
    esac
done
case "$OFF_TIMEOUT" in ''|*[!0-9]*) fail "--off-timeout must be a whole number" ;; esac
[ -f "$IMAGE" ] || fail "image not found: $IMAGE"
for tool in qemu-system-x86_64 mcopy mmd mdir nc; do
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
summary() { echo "$1=$2" >> "$SUMMARY"; }
WORK="$(mktemp -d)"
# A socket path must be shorter than 108 bytes, so not below TMPDIR
SOCKDIR="$(mktemp -d /tmp/nxmon.XXXXXX)" || fail "cannot create a folder for the monitor socket"
MON="$SOCKDIR/monitor.sock"
QEMU_PID=""
cleanup() {
    if [ -n "$QEMU_PID" ] && kill -0 "$QEMU_PID" 2>/dev/null; then
        kill "$QEMU_PID" 2>/dev/null; sleep 1; kill -9 "$QEMU_PID" 2>/dev/null
    fi
    rm -rf "$WORK" "$SOCKDIR"
}
trap cleanup EXIT

cp "$IMAGE" "$WORK/boot.img" || fail "cannot copy $IMAGE"
mdir -i "$WORK/boot.img" ::/System >/dev/null 2>&1 || mmd -i "$WORK/boot.img" ::/System
mdir -i "$WORK/boot.img" ::/System/Config >/dev/null 2>&1 || mmd -i "$WORK/boot.img" ::/System/Config
printf '# NeolyxOS first-run setup marker (written by scripts/qemu_power_test.sh)\n[setup]\n' \
    | mcopy -o -i "$WORK/boot.img" - ::/System/Config/setup_complete.nlc \
    || fail "cannot write the Setup marker"
mdir -i "$WORK/boot.img" ::/apps/powertest >/dev/null 2>&1 \
    || fail "/apps/powertest is not on the image (run ./build_all.sh and ./rebuild_image.sh)"

ACCEL=(-accel tcg)
if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then ACCEL=(-enable-kvm -cpu host); fi

SERIAL=""
boot() {
    SERIAL="$OUT/serial-$1.log"
    : > "$SERIAL"
    rm -f "$MON"
    qemu-system-x86_64 "${ACCEL[@]}" -bios "$OVMF" \
        -machine usb=off \
        -device ahci,id=ahci0 \
        -drive file="$WORK/boot.img",format=raw,if=none,id=boot \
        -device ide-hd,drive=boot,bus=ahci0.0 \
        -m 2G -smp 2 -display none -serial file:"$SERIAL" \
        -monitor unix:"$MON",server,nowait \
        -no-reboot &
    QEMU_PID=$!
    local t=0
    while [ $t -lt "$BOOT_TIMEOUT" ]; do
        kill -0 "$QEMU_PID" 2>/dev/null || return 1
        grep -qF "$READY_LINE" "$SERIAL" && { sleep 3; return 0; }
        sleep 1; t=$((t + 1))
    done
    return 1
}

mon() { printf '%s\n' "$1" | nc -U -N "$MON" >/dev/null 2>&1; }
key() { mon "sendkey $1"; sleep 0.4; }

drawer_index() {
    grep -a '^\[DRAWER\] Found program /apps/' "$SERIAL" | tr -d '\r' \
        | awk -v want="/apps/$1" '{ if ($4 == want) { print NR - 1; exit } }'
}

# Launch /apps/powertest from the app drawer (same walk as qemu_run.sh)
# and wait for its RESULT line. Prints FOUND/WROTE tokens to stdout as
# "found=<tok|none> wrote=<tok>".
run_powertest() {
    local idx count i before t
    idx=$(drawer_index powertest)
    [ -n "$idx" ] || { log "/apps/powertest is not in the app drawer"; return 1; }
    count=$(grep -ac '^\[DRAWER\] Found program /apps/' "$SERIAL")
    before=$(grep -ac '\[POWERTEST\] RESULT' "$SERIAL")
    key meta_l; sleep 4
    key right
    for ((i = 0; i < count + 2; i++)); do key left; done
    for ((i = 0; i < idx; i++)); do key right; done
    key ret
    for ((t = 0; t < 60; t++)); do
        [ "$(grep -ac '\[POWERTEST\] RESULT' "$SERIAL")" -gt "$before" ] && break
        sleep 1
    done
    grep -aq '\[POWERTEST\] RESULT: PASS' "$SERIAL" || { log "powertest did not pass"; return 1; }
    local found wrote
    if grep -aq '\[POWERTEST\] NONE' "$SERIAL"; then found=none
    else found=$(grep -a '\[POWERTEST\] FOUND ' "$SERIAL" | tail -1 | awk '{print $3}' | tr -d '\r'); fi
    wrote=$(grep -a '\[POWERTEST\] WROTE ' "$SERIAL" | tail -1 | awk '{print $3}' | tr -d '\r')
    echo "found=$found wrote=$wrote"
    sleep 2
    key esc          # the app's window keeps focus otherwise; the system menu does not care
    return 0
}

# Open the system menu and pick item n (Down presses from the top:
# 1 = About, 3 = Restart..., 4 = Shut Down... ; the separator is skipped,
# so Restart is 2 presses and Shut Down 3), then confirm with Return.
power_menu() {
    local downs="$1" i
    for i in 1 2 3 4 5 6 7 8; do mon "mouse_move -400 -400"; sleep 0.1; done
    mon "mouse_move 21 12"; sleep 0.5
    mon "mouse_button 1"; sleep 0.2; mon "mouse_button 0"; sleep 1
    for ((i = 0; i < downs; i++)); do key down; done
    key ret
    sleep 1.5
    key ret          # confirm: the dialog's default button
}

# Wait for QEMU to end by itself; 0 when it did.
wait_exit() {
    local t
    for ((t = 0; t < OFF_TIMEOUT; t++)); do
        kill -0 "$QEMU_PID" 2>/dev/null || { wait "$QEMU_PID" 2>/dev/null; QEMU_PID=""; return 0; }
        sleep 1
    done
    return 1
}

STATUS=0
check() { if [ "$1" -eq 0 ]; then log "PASS: $2"; else log "FAIL: $2"; STATUS=1; fi; summary "$3" "$([ "$1" -eq 0 ] && echo pass || echo fail)"; }

# ---- Boot 1: write, Shut Down ----
boot 1 || { log "boot 1: desktop not ready"; exit 1; }
r1=$(run_powertest) || { log "boot 1: powertest failed"; exit 1; }
tok1="${r1##*wrote=}"
log "boot 1: $r1"
power_menu 3
wait_exit; check $? "Shut Down: QEMU exited by itself" shutdown_exit
grep -aq '\[VFS\] All volumes synced' "$SERIAL"; check $? "Shut Down: every volume synced" shutdown_sync
grep -aq '\[POWER\] Step 1/3: ACPI S5' "$SERIAL" && ! grep -aq 'ACPI S5 did not turn' "$SERIAL"
check $? "Shut Down: ACPI S5 turned the machine off" shutdown_acpi
[ "$STATUS" -eq 0 ] || { kill "$QEMU_PID" 2>/dev/null; exit 1; }

# ---- Boot 2: file intact, write, Restart ----
boot 2 || { log "boot 2: desktop not ready"; exit 1; }
r2=$(run_powertest) || { log "boot 2: powertest failed"; exit 1; }
log "boot 2: $r2"
found2="${r2#found=}"; found2="${found2%% *}"
[ "$found2" = "$tok1" ]; check $? "file written before Shut Down is intact ($tok1)" shutdown_file
tok2="${r2##*wrote=}"
power_menu 2
wait_exit; check $? "Restart: machine reset (QEMU -no-reboot exited)" restart_exit
grep -aq '\[VFS\] All volumes synced' "$SERIAL"; check $? "Restart: every volume synced" restart_sync

# ---- Boot 3: file intact ----
boot 3 || { log "boot 3: desktop not ready"; exit 1; }
r3=$(run_powertest) || { log "boot 3: powertest failed"; exit 1; }
log "boot 3: $r3"
found3="${r3#found=}"; found3="${found3%% *}"
[ "$found3" = "$tok2" ]; check $? "file written before Restart is intact ($tok2)" restart_file

log "summary: $SUMMARY"
exit "$STATUS"
