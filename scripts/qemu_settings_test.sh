#!/bin/bash
#
# NeolyxOS - System Settings as its own process.
#
# Boots a private copy of the image in QEMU twice and checks that:
#   boot 1  Settings opens from the Dock as /apps/Settings, over the desktop's
#           "sys.settings" service; one setting of each kind is changed with
#           the mouse (theme, Night Mode, Dock, volume, a stored switch, a security setting);
#           a second click on the Dock does not start a second copy;
#           bustest: every other app is refused that service;
#           an app with windows titled "System Settings" and "Shell" does
#           not come up when Settings is opened from the Dock or from Search,
#           or Shell from the Dock;
#   boot 2  Settings opens from the App Drawer; the changes are still there;
#           Settings crashes (illegal instruction): the desktop goes on and
#           Settings opens again.
# The crash and the false titles come from patched programs in the private
# copy only. Coordinates are for the default 1280x800 screen.
#
# Usage: scripts/qemu_settings_test.sh [options]
#   --image FILE        image to boot (default: neolyx.img)
#   --out DIR           output folder (default: build/qemu-settings)
#   --boot-timeout SEC  seconds to wait for the desktop (default: 360)
#   --wait-vm SEC       wait up to SEC seconds for other VMs to end (default: 900)
#
# Output in --out: serial1.log, serial2.log, summary.txt, *.ppm screenshots.
# Exit status: 0 when every check passed, 1 otherwise, 2 on bad usage.
#
# Needs: qemu-system-x86_64, OVMF, mtools, nc (OpenBSD netcat, for -U),
#        python3, nm.
#
# Copyright (c) 2025 KetiveeAI

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IMAGE="$ROOT/neolyx.img"
OUT="$ROOT/build/qemu-settings"
BOOT_TIMEOUT=360
WAIT_VM=900

log()  { echo "[SETTINGS-TEST] $*"; }
fail() { echo "[SETTINGS-TEST] ERROR: $*" >&2; exit 2; }

while [ $# -gt 0 ]; do
    case "$1" in
        --image)        [ $# -ge 2 ] || fail "--image needs a file"; IMAGE="$2"; shift 2 ;;
        --out)          [ $# -ge 2 ] || fail "--out needs a folder"; OUT="$2"; shift 2 ;;
        --boot-timeout) [ $# -ge 2 ] || fail "--boot-timeout needs seconds"; BOOT_TIMEOUT="$2"; shift 2 ;;
        --wait-vm)      [ $# -ge 2 ] || fail "--wait-vm needs seconds"; WAIT_VM="$2"; shift 2 ;;
        -h|--help)      sed -n '2,/^# Copyright/p' "$0"; exit 0 ;;
        *)              fail "unknown option: $1 (see --help)" ;;
    esac
done
case "$BOOT_TIMEOUT" in ''|*[!0-9]*) fail "--boot-timeout must be a number" ;; esac
case "$WAIT_VM" in ''|*[!0-9]*) fail "--wait-vm must be a number" ;; esac
[ -f "$IMAGE" ] || fail "image not found: $IMAGE (run ./build_all.sh and ./rebuild_image.sh)"
for tool in qemu-system-x86_64 mcopy mmd mdir mtype nc python3 nm; do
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
# Next to the output, not in /tmp: that is often held in memory
WORK="$(mktemp -d "$OUT/work.XXXXXX")" || fail "cannot create a work folder"
DISK="$WORK/disk.img"
# A socket path must be shorter than 108 bytes, so not below --out
SOCKDIR="$(mktemp -d /tmp/nxsettings.XXXXXX)" || fail "cannot create a folder for the monitor socket"
MON="$SOCKDIR/monitor.sock"
SERIAL=""
QEMU_PID=""
STATUS=0

check() {   # check NAME CONDITION-RESULT(0/1)
    if [ "$2" -eq 0 ]; then log "PASS $1"; echo "$1=pass" >> "$SUMMARY"
    else log "FAIL $1"; echo "$1=fail" >> "$SUMMARY"; STATUS=1; fi
}
mon() { printf '%s\n' "$1" | nc -U -N "$MON" >/dev/null 2>&1; sleep 0.05; }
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
since() { tail -n +"$(( $1 + 1 ))" "$SERIAL" | tr -d '\r'; }
wait_for() {   # wait_for TEXT SECONDS [FROM-LINE]
    local t0
    t0=$(date +%s)
    while [ $(( $(date +%s) - t0 )) -lt "$2" ]; do
        since "${3:-0}" | grep -aF -- "$1" >/dev/null && return 0
        kill -0 "$QEMU_PID" 2>/dev/null || return 1
        sleep 0.5
    done
    return 1
}
type_text() { local i; for ((i = 0; i < ${#1}; i++)); do key "${1:i:1}" 0.12; done; }
shot() { mon "screendump $WORK/$1"; sleep 1; [ -s "$WORK/$1" ] && cp "$WORK/$1" "$OUT/$1"; }
point() {   # move the pointer to X Y: to the corner, then in small steps
    local x=$1 y=$2 dx dy i
    for i in 1 2 3 4 5 6; do mon "mouse_move -400 -400"; done
    while [ "$x" -gt 0 ] || [ "$y" -gt 0 ]; do
        dx=$((x > 100 ? 100 : x)); dy=$((y > 100 ? 100 : y))
        mon "mouse_move $dx $dy"; x=$((x - dx)); y=$((y - dy))
    done
}
click() { point "$1" "$2"; sleep 0.15; mon "mouse_button 1"; sleep 0.12; mon "mouse_button 0"; sleep 0.5; }
search_open() { key meta_l-spc 1; type_text "$1"; sleep 1; key down 0.5; key ret 1; }
# The App Drawer lists /apps programs first, in directory order, and keeps its
# selection (-1 at first): Right once, Left to the start, Right to the program.
drawer_open() {
    local idx count i list
    list="$(tr -d '\r' < "$SERIAL" | grep -a '^\[DRAWER\] Found program /apps/')"
    count=$(printf '%s\n' "$list" | wc -l)
    idx=$(printf '%s\n' "$list" | awk -v want="/apps/$1" '$4 == want { print NR - 1; exit }')
    [ -n "$idx" ] || { log "/apps/$1 is not in the App Drawer"; return 1; }
    key meta_l 3
    key right 0.12
    for ((i = 0; i < count + 2; i++)); do key left 0.12; done
    for ((i = 0; i < idx; i++)); do key right 0.12; done
    key ret 1
}
# change NAME TEXT X Y: a click makes the desktop log TEXT
change() { local from; from=$(lines); click "$3" "$4"; wait_for "$2" 5 "$from"; check "$1" $?; }

boot() {
    local waited=0 accel=(-accel tcg)
    while pgrep -x qemu-system-x86 >/dev/null && [ "$waited" -lt "$WAIT_VM" ]; do
        [ "$waited" -eq 0 ] && log "another QEMU is running; waiting up to ${WAIT_VM} s"
        sleep 1; waited=$((waited + 1))
    done
    pgrep -x qemu-system-x86 >/dev/null && fail "another QEMU is still running"
    SERIAL="$OUT/$1"; : > "$SERIAL"
    if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then accel=(-enable-kvm -cpu host); fi
    qemu-system-x86_64 "${accel[@]}" -bios "$OVMF" -machine usb=off \
        -device ahci,id=ahci0 -drive file="$DISK",format=raw,if=none,id=boot \
        -device ide-hd,drive=boot,bus=ahci0.0 -m 1G -smp 1 -nic none -display none \
        -serial file:"$SERIAL" -monitor unix:"$MON",server,nowait -no-reboot &
    QEMU_PID=$!
    wait_for "[DESKTOP] Initial render complete" "$BOOT_TIMEOUT"
}

# ---- Private copy: Setup done, and nxwtest's windows take Settings' and Shell's titles ----
cp "$IMAGE" "$DISK" || fail "cannot copy $IMAGE"
mdir -i "$DISK" ::/System/Config >/dev/null 2>&1 || { mmd -i "$DISK" ::/System; mmd -i "$DISK" ::/System/Config; } 2>/dev/null
printf '# NeolyxOS first-run setup marker (written by scripts/qemu_settings_test.sh)\n[setup]\n' \
    | mcopy -o -i "$DISK" - ::/System/Config/setup_complete.nlc || fail "cannot write the Setup marker"
mcopy -i "$DISK" ::/apps/nxwtest "$WORK/nxwtest" && mcopy -i "$DISK" ::/apps/Settings "$WORK/Settings" \
    || fail "nxwtest or Settings is not on the image"
python3 - "$WORK/nxwtest" <<'PY' || fail "cannot patch nxwtest"
import sys
d = open(sys.argv[1], 'rb').read()
for a, b in ((b'nxwtest: square\0', b'System Settings\0'), (b'nxwtest: ticks\0', b'Shell'.ljust(15, b'\0'))):
    assert len(a) == len(b) and d.count(a) == 1
    d = d.replace(a, b)
open(sys.argv[1], 'wb').write(d)
PY
mcopy -o -i "$DISK" "$WORK/nxwtest" ::/apps/nxwtest || fail "cannot write nxwtest"

CONNECTED="(/apps/Settings) CONNECT sys.settings -> desktop"
OPEN="[VIEWHOST] System Settings: window open"
SHELL_OPEN="[SHELL] tab opened"

# ================= Boot 1: change =================
boot serial1.log; check desktop_ready $?
[ "$STATUS" -eq 0 ] || exit 1
sleep 2
from=$(lines); click 657 757
wait_for "$OPEN" 20 "$from"; check opens_from_dock $?
wait_for "$CONNECTED" 5 "$from"; check connects_as_its_own_process $?
sleep 1; click 290 458
change theme_changed       "config appearance.mode: (unset) -> light" 818 309
click 290 490
change night_mode_changed  "config display.night_mode: (unset) -> true" 1018 604
click 299 554
change dock_changed        "[DOCK] magnification -> 0" 1018 428
click 275 360
change volume_changed      "config sound.volume: (unset) -> " 763 352
change stored_changed      "config sound.ui_effects: (unset) -> false" 1018 533
shot sound.ppm
click 306 620
change security_changed    "config security.require_password: (unset) -> false" 1018 534
since 0 | grep -aF "AUDIT change of a security setting" >/dev/null; check security_change_audited $?
from=$(lines); click 657 757; sleep 2
! since "$from" | grep -aF "$OPEN" >/dev/null; check one_copy_only $?

# The desktop shows a page in the open window: system menu > About This System
from=$(lines); click 21 12; key down 0.4; key ret 1
wait_for "[SETTINGS] open page: about" 5 "$from" && wait_for "[SETTINGS] pane: about" 5 "$from"
check desktop_opens_a_page $?

from=$(lines); key meta_l-w 1
wait_for "('Settings') exited with code 0" 10 "$from"; check closes_cleanly $?

from=$(lines); drawer_open bustest
wait_for "RESULT: " 40 "$from"; since "$from" | grep -aF "RESULT: PASS" >/dev/null; check other_apps_refused $?
since "$from" | grep -aF "[bustest] ok   CONNECT to sys.settings is refused to other apps" >/dev/null; check refusal_was_tested $?

from=$(lines); drawer_open nxwtest
wait_for "the interactive windows open" 60 "$from"; check false_title_shown $?
sleep 1; shot false_title.ppm
# Each false title has its own Dock item, so the row is two icons (112 px)
# wider and the pinned icons are 56 px further left
from=$(lines); click 601 757
wait_for "$OPEN" 20 "$from"; check false_title_not_used_by_dock $?
from=$(lines); key meta_l-w 1
wait_for "('Settings') exited with code 0" 10 "$from"; check real_settings_closes $?
from=$(lines); search_open settings
wait_for "$OPEN" 20 "$from"; check false_title_not_used $?
from=$(lines); click 657 757
wait_for "$SHELL_OPEN" 20 "$from"; check false_shell_title_not_used $?
sleep 1; shot false_title_dock.ppm
stop_qemu

PREFS="$(mtype -i "$DISK" ::/System/Config/user_defaults.nlc 2>/dev/null | tr -d '\r')"
printf '%s\n' "$PREFS" > "$OUT/user_defaults.nlc"

# ================= Boot 2: kept, crash =================
# Settings' Users page becomes an illegal instruction in this copy
ADDR="$(nm "$WORK/Settings" | awk '$3 == "build_users" { print $1 }')"
[ -n "$ADDR" ] || fail "build_users not found in Settings"
python3 - "$WORK/Settings" "$ADDR" <<'PY' || fail "cannot patch Settings"
import struct, sys
d = bytearray(open(sys.argv[1], 'rb').read())
addr = int(sys.argv[2], 16)
phoff, = struct.unpack_from('<Q', d, 32)
size, num = struct.unpack_from('<HH', d, 54)
for i in range(num):
    t, _, off, va, _, fsz = struct.unpack_from('<IIQQQQ', d, phoff + i * size)
    if t == 1 and va <= addr < va + fsz:
        d[off + addr - va:off + addr - va + 2] = b'\x0f\x0b'
        break
else:
    sys.exit(1)
open(sys.argv[1], 'wb').write(d)
PY
mcopy -o -i "$DISK" "$WORK/Settings" ::/apps/Settings || fail "cannot write Settings"

boot serial2.log; check desktop_ready_again $?
wait_for "[SETTINGS] restored appearance: light" 2; check theme_kept $?
wait_for "[SETTINGS] restored night mode: on" 2; check night_mode_kept $?
sleep 2
from=$(lines); drawer_open Settings
wait_for "$OPEN" 20 "$from"; check opens_from_drawer $?
sleep 1; click 275 360; sleep 1; shot kept_sound.ppm
click 299 554
change dock_kept "[DOCK] magnification -> 1" 1018 428          # it was off
from=$(lines)
key ctrl-f; type_text users; key ret 2
wait_for "('Settings') exited" 10 "$from"; check settings_crashed $?
sleep 2
! grep -aqE "KERNEL PANIC|Process [0-9]+ \\('desktop'\\) exited" "$SERIAL"; check desktop_survived $?
from=$(lines); click 657 757
wait_for "$OPEN" 20 "$from"; check opens_after_crash $?
sleep 1; shot after_crash.ppm
stop_qemu

for want in 'mode = light' 'night_mode = true' 'magnification = false' 'ui_effects = false' 'require_password = false'; do
    grep -qxF "$want" "$OUT/user_defaults.nlc"; check "on_disk_${want%% *}" $?
done

echo "status=$([ "$STATUS" -eq 0 ] && echo pass || echo fail)" >> "$SUMMARY"
log "summary: $SUMMARY"
exit "$STATUS"
