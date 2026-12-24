#!/bin/bash
#
# NeolyxOS - the text of a note never reaches the serial log.
#
# Notes names a file after the note's first line, so any log line with a full
# path would print what the user wrote. This test boots a private copy of the
# image in QEMU, types a note with a unique first line, saves it, closes
# Notes, opens it again (the note is loaded from the disk), and checks that:
#   - the note was really saved and reopened: the log says so, and the file
#     with that name is on the disk,
#   - the file-access audit lines are there, with the name hidden,
#   - no word of the note is anywhere in the serial log.
#
# Usage: scripts/qemu_notes_log_test.sh [options]
#   --image FILE        image to boot (default: neolyx.img)
#   --out DIR           output folder (default: build/qemu-notes-log)
#   --boot-timeout SEC  seconds to wait for the desktop (default: 360)
#   --cpus N            virtual CPUs (default: 1)
#   --mem SIZE          QEMU memory size (default: 1G)
#   --wait-vm SEC       wait up to SEC seconds for other VMs to end (default: 900)
#
# Output in --out: serial.log, summary.txt, saved.ppm, reopened.ppm.
# Exit status: 0 when every check passed, 1 otherwise, 2 on bad usage.
#
# Needs: qemu-system-x86_64, OVMF, mtools, nc (OpenBSD netcat, for -U).
#
# Copyright (c) 2025 KetiveeAI

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IMAGE="$ROOT/neolyx.img"
OUT="$ROOT/build/qemu-notes-log"
BOOT_TIMEOUT=360
CPUS=1
MEM=1G
WAIT_VM=900

# Words nothing else in the system prints
TITLE="zebrawood quokka 4711"
BODY="vexillology"
FOLDER="/Users/Documents/Notes"      # nobody is signed in: home is /Users
HIDDEN="$FOLDER/<name:$(( ${#TITLE} + 4 ))>"      # + ".txt"

log()  { echo "[NOTES-LOG] $*"; }
fail() { echo "[NOTES-LOG] ERROR: $*" >&2; exit 2; }

while [ $# -gt 0 ]; do
    case "$1" in
        --image)        [ $# -ge 2 ] || fail "--image needs a file"; IMAGE="$2"; shift 2 ;;
        --out)          [ $# -ge 2 ] || fail "--out needs a folder"; OUT="$2"; shift 2 ;;
        --boot-timeout) [ $# -ge 2 ] || fail "--boot-timeout needs seconds"; BOOT_TIMEOUT="$2"; shift 2 ;;
        --cpus)         [ $# -ge 2 ] || fail "--cpus needs a number"; CPUS="$2"; shift 2 ;;
        --mem)          [ $# -ge 2 ] || fail "--mem needs a size"; MEM="$2"; shift 2 ;;
        --wait-vm)      [ $# -ge 2 ] || fail "--wait-vm needs seconds"; WAIT_VM="$2"; shift 2 ;;
        -h|--help)      sed -n '2,/^# Copyright/p' "$0"; exit 0 ;;
        *)              fail "unknown option: $1 (see --help)" ;;
    esac
done
case "$BOOT_TIMEOUT" in ''|*[!0-9]*) fail "--boot-timeout must be a number" ;; esac
case "$CPUS" in ''|*[!0-9]*) fail "--cpus must be a number" ;; esac
case "$WAIT_VM" in ''|*[!0-9]*) fail "--wait-vm must be a number" ;; esac
case "$MEM" in *[!0-9MG]*|'') fail "--mem must look like 1024M or 2G" ;; esac
[ -f "$IMAGE" ] || fail "image not found: $IMAGE (run ./build_all.sh and ./rebuild_image.sh)"
for tool in qemu-system-x86_64 mcopy mmd mdir nc; do
    command -v "$tool" >/dev/null 2>&1 || fail "'$tool' not found"
done
OVMF=""
for f in /usr/share/ovmf/OVMF.fd /usr/share/OVMF/OVMF.fd /usr/share/qemu/OVMF.fd; do
    [ -f "$f" ] && { OVMF="$f"; break; }
done
[ -n "$OVMF" ] || fail "OVMF firmware not found"

mkdir -p "$OUT" || fail "cannot create $OUT"
SERIAL="$OUT/serial.log"
SUMMARY="$OUT/summary.txt"
: > "$SERIAL"
: > "$SUMMARY"
WORK="$(mktemp -d)"
DISK="$WORK/disk.img"
# A socket path must be shorter than 108 bytes, so not below TMPDIR
SOCKDIR="$(mktemp -d /tmp/nxmon.XXXXXX)" || fail "cannot create a folder for the monitor socket"
MON="$SOCKDIR/monitor.sock"
QEMU_PID=""
STATUS=0

check() {   # check NAME CONDITION-RESULT(0/1)
    if [ "$2" -eq 0 ]; then log "PASS $1"; echo "$1=pass" >> "$SUMMARY"
    else log "FAIL $1"; echo "$1=fail" >> "$SUMMARY"; STATUS=1; fi
}
mon() { printf '%s\n' "$1" | nc -U -N "$MON" >/dev/null 2>&1; }
key() { mon "sendkey $1"; sleep "${2:-0.25}"; }
stop_qemu() {
    if [ -n "$QEMU_PID" ] && kill -0 "$QEMU_PID" 2>/dev/null; then
        mon quit
        for _ in 1 2 3 4 5; do kill -0 "$QEMU_PID" 2>/dev/null || break; sleep 1; done
        kill "$QEMU_PID" 2>/dev/null; sleep 1; kill -9 "$QEMU_PID" 2>/dev/null
    fi
    QEMU_PID=""
}
trap 'stop_qemu; rm -rf "$WORK" "$SOCKDIR"' EXIT

lines() { wc -l < "$SERIAL"; }
wait_for() {   # wait_for TEXT SECONDS [FROM-LINE]
    local t0
    t0=$(date +%s)
    while [ $(( $(date +%s) - t0 )) -lt "$2" ]; do
        tail -n +"$(( ${3:-0} + 1 ))" "$SERIAL" | tr -d '\r' | grep -aqF -- "$1" && return 0
        kill -0 "$QEMU_PID" 2>/dev/null || return 1
        grep -aqE 'KERNEL EXCEPTION|KERNEL PANIC' "$SERIAL" && return 1
        sleep 1
    done
    return 1
}
type_text() {   # lowercase letters, digits and spaces
    local i ch
    for ((i = 0; i < ${#1}; i++)); do
        ch="${1:i:1}"
        [ "$ch" = ' ' ] && ch=spc
        key "$ch" 0.12
    done
}
shot() { mon "screendump $WORK/$1"; sleep 2; [ -s "$WORK/$1" ] && cp "$WORK/$1" "$OUT/$1"; }
open_notes() {  # through Search (NX+Space); waits for the window
    local from
    from=$(lines)
    key meta_l-spc 1
    type_text notes
    sleep 1
    key down 0.5
    key ret 1
    wait_for "[NOTES] opened window; notes folder" 60 "$from"
}

# ---- Private copy of the image, with the Setup marker ----
cp "$IMAGE" "$DISK" || fail "cannot copy $IMAGE"
mdir -i "$DISK" ::/System >/dev/null 2>&1 || mmd -i "$DISK" ::/System
mdir -i "$DISK" ::/System/Config >/dev/null 2>&1 || mmd -i "$DISK" ::/System/Config
printf '# NeolyxOS first-run setup marker (written by scripts/qemu_notes_log_test.sh)\n[setup]\n' \
    | mcopy -o -i "$DISK" - ::/System/Config/setup_complete.nlc \
    || fail "cannot write the Setup marker into the image copy"

# ---- One VM at a time ----
waited=0
while pgrep -x qemu-system-x86 >/dev/null && [ "$waited" -lt "$WAIT_VM" ]; do
    [ "$waited" -eq 0 ] && log "another QEMU is running; waiting up to ${WAIT_VM} s"
    sleep 1; waited=$((waited + 1))
done

ACCEL=(-accel tcg)
if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then ACCEL=(-enable-kvm -cpu host); fi
qemu-system-x86_64 "${ACCEL[@]}" -bios "$OVMF" \
    -machine usb=off \
    -device ahci,id=ahci0 \
    -drive file="$DISK",format=raw,if=none,id=boot \
    -device ide-hd,drive=boot,bus=ahci0.0 \
    -m "$MEM" -smp "$CPUS" -nic none \
    -display none -serial file:"$SERIAL" \
    -monitor unix:"$MON",server,nowait \
    -no-reboot &
QEMU_PID=$!

wait_for "[DESKTOP] Initial render complete" "$BOOT_TIMEOUT"; check desktop_ready $?
[ "$STATUS" -eq 0 ] || exit 1
sleep 3

# ---- Write and save ----
open_notes; check notes_opened $?
sleep 2
key ctrl-n 1
from=$(lines)
type_text "$TITLE"
key ret
type_text "$BODY"
key ctrl-s 0.5
wait_for "[NOTES] saved $HIDDEN" 30 "$from"; check note_saved $?
sleep 2
shot saved.ppm

# ---- Close and reopen: a new process loads the note from the disk ----
from=$(lines)
key meta_l-w 2
wait_for "('Notes') exited" 30 "$from"; check notes_closed $?
from=$(lines)
open_notes; check notes_reopened $?
wait_for "[NOTES] opened $HIDDEN" 10 "$from"; check note_loaded_again $?
wait_for "[VFS] Opened: $HIDDEN inode " 5 "$from"; check open_is_audited $?
sleep 2
shot reopened.ppm
stop_qemu

# ---- The name is on the disk, and not in the log ----
mdir -b -i "$DISK" "::$FOLDER" 2>/dev/null | grep -qF "$TITLE.txt"; check note_on_disk $?
tr -d '\r' < "$SERIAL" > "$WORK/serial.txt"
grep -aqF "[VFS] Renamed: $FOLDER/<name:" "$WORK/serial.txt"; check rename_is_audited $?
for word in $TITLE $BODY; do
    ! grep -aqiF -- "$word" "$WORK/serial.txt"; check "not_logged_$word" $?
done
! grep -aqE '^\[(VFS_RESOLVE|VFS_FIND_MOUNT|RAMFS_FINDDIR)\]' "$WORK/serial.txt"; check no_lookup_debug_lines $?

echo "status=$([ "$STATUS" -eq 0 ] && echo pass || echo fail)" >> "$SUMMARY"
log "summary: $SUMMARY"
exit "$STATUS"
