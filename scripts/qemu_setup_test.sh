#!/bin/bash
#
# NeolyxOS - first-run Setup, sign-in and the lock screen end to end in QEMU.
#
# Boots a private copy of the image WITHOUT the Setup marker, so the Setup
# assistant opens. Types through every page with QEMU monitor key presses,
# creates the account, and waits for the desktop. Then powers the VM off,
# boots the same disk copy again and checks that:
#   - Setup does not open again (the marker is there),
#   - the account record exists and loads (desktop log line),
#   - sign-in is shown; a wrong password is refused, the right one accepted,
#   - the session user is the new account (the Terminal opens for it).
# Then it locks with NX+L and from the system menu and checks that keys do
# not reach the desktop while locked, that a wrong password is refused, that
# the fifth one costs a 30 s wait the right password does not get past, and
# that the right password unlocks after it. Last come four more boots:
#   - the account file damaged, then deleted, with its backup copy intact: the
#     password is still asked for, and the right one repairs the file,
#   - both copies damaged, then both deleted: sign-in must stay locked.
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
#   --keep-disk FILE    copy the disk with the new account to FILE after boot 1
#   --signed-up FILE    skip boot 1 and use such a disk (sign-in checks only)
#
# Output in --out: serial-1.log (Setup boot), serial-2.log (second boot),
# setup-done.ppm (Done page), desktop.ppm (desktop after Setup),
# signin.ppm, signin-wrong.ppm (sign-in after the reboot), reboot.ppm
# (desktop after sign-in), terminal.ppm (whoami in the Terminal),
# locked.ppm, locked-wait.ppm, unlocked.ppm (lock screen over that Terminal,
# and the Terminal after it), corrupt.ppm and missing.ppm with
# serial-corrupt.log and serial-missing.log (boots 3 and 4), summary.txt.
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
KEEP_DISK=""
SIGNED_UP=""

FULL_NAME="Test User"
ACCOUNT="testuser"
PASSWORD="Neolyx-Beta7"      # test value for this disposable VM only
WEAK_PASSWORD="password"     # on the common-password list
WRONG_PASSWORD="neolyx-Beta7"  # differs in one capital letter only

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
        --keep-disk)    [ $# -ge 2 ] || fail "--keep-disk needs a file"; KEEP_DISK="$2"; shift 2 ;;
        --signed-up)    [ $# -ge 2 ] || fail "--signed-up needs a file"; SIGNED_UP="$2"; shift 2 ;;
        -h|--help)      sed -n '2,/^set -uo/{/^#/p}' "$0"; exit 0 ;;
        *)              fail "unknown option: $1 (see --help)" ;;
    esac
done

case "$BOOT_TIMEOUT" in ''|*[!0-9]*) fail "--boot-timeout must be a number" ;; esac
case "$CPUS" in ''|*[!0-9]*) fail "--cpus must be a number" ;; esac
case "$MEM" in *[!0-9MG]*|'') fail "--mem must look like 1024M or 2G" ;; esac
if [ -n "$SIGNED_UP" ]; then
    [ "$BLOCK" -eq 0 ] && [ "$BAD_PW" -eq 0 ] || fail "--signed-up skips Setup: not with --block-store or --bad-password"
    [ -f "$SIGNED_UP" ] || fail "disk not found: $SIGNED_UP"
    IMAGE="$SIGNED_UP"
fi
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
# A socket path must be shorter than 108 bytes, so not below TMPDIR
SOCKDIR="$(mktemp -d /tmp/nxmon.XXXXXX)" || fail "cannot create a folder for the monitor socket"
MON="$SOCKDIR/monitor.sock"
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
cleanup() { stop_qemu; rm -rf "$WORK" "$SOCKDIR"; }
trap cleanup EXIT

# ---- Private copy without the Setup marker or any account ----
cp "$IMAGE" "$WORK/disk.img" || fail "cannot copy $IMAGE"
[ -n "$SIGNED_UP" ] || for f in ::/System/Config/setup_complete.nlc ::/System/Security/accounts.nlc \
         ::/System/Security/accounts.nlc.new ::/System/Security/accounts-backup.nlc \
         ::/System/Security/accounts-backup.nlc.new; do
    mdel -i "$WORK/disk.img" "$f" >/dev/null 2>&1 || true
done

if [ "$BLOCK" -eq 1 ]; then
    mdel -i "$WORK/disk.img" ::/System/Security/accounts.nlc >/dev/null 2>&1 || true
    mdel -i "$WORK/disk.img" ::/System/Security/accounts-backup.nlc >/dev/null 2>&1 || true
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

# Open the system menu with the mouse, press Down $1 times, Return.
system_menu() {
    local i
    for i in 1 2 3 4 5 6 7 8; do mon "mouse_move -400 -400"; sleep 0.1; done
    mon "mouse_move 21 12"; sleep 0.5
    mon "mouse_button 1"; sleep 0.2; mon "mouse_button 0"; sleep 1
    for ((i = 0; i < $1; i++)); do key down; done
    key ret
}

# Type password $1 and Return; 0 when the log then says $2 (seen within 30 s).
try_password() {
    local from
    from=$(lines)
    type_text "$1"; key ret 0.1
    wait_for "$2" 30 "$from"
}
UNLOCKED="[LOCK] unlocked"
REFUSED="[ACCOUNT] verify failed for $ACCOUNT"

# ================= Boot 1: Setup =================
setup_boot() {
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
[ -z "$KEEP_DISK" ] || cp "$WORK/disk.img" "$KEEP_DISK" || fail "cannot write $KEEP_DISK"
}
[ -n "$SIGNED_UP" ] || setup_boot

# ================= Boot 2: same disk =================
log "boot 2: same disk, sign-in instead of Setup"
boot "$OUT/serial-2.log"
if wait_for "[DESKTOP] Initial render complete" "$BOOT_TIMEOUT"; then
    check reboot_desktop_ready 0
else
    check reboot_desktop_ready 1
fi
seen_after 0 "[SETUP] setup-completed marker found, assistant inactive"; check setup_not_rerun $?
seen_after 0 "[ACCOUNT] loaded account $ACCOUNT"; check account_persisted $?
seen_after 0 "[LOCK] sign-in shown"; check signin_shown_at_boot $?
sleep 3
shot signin.ppm
from=$(lines)
key meta_l-spc 0.5; key esc                   # Anveshan must not open; clears the field
try_password "$WRONG_PASSWORD" "$REFUSED"; check boot_wrong_password_refused $?
sleep 1
shot signin-wrong.ppm
key ret 1                                     # empty: refused without a check
! seen_after "$from" "$UNLOCKED"; check boot_still_locked $?
try_password "$PASSWORD" "$UNLOCKED"; check boot_right_password_accepted $?
sleep 4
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

# ---- Lock over the open Terminal ----
from=$(lines)
key meta_l-l 0.5
wait_for "[LOCK] screen locked" 10 "$from"; check nx_l_locks $?
# None of this may show up in the Terminal or open Search. Each Return is a
# wrong password: the text is the first, the space of NX+Space the second.
try_password "typed while locked" "$REFUSED"; check lock_wrong_password_refused_1 $?
sleep 0.5
from2=$(lines)
key meta_l-spc 0.5; key down; key ret 0.1
wait_for "$REFUSED" 30 "$from2"; check lock_wrong_password_refused_2 $?
sleep 1
shot locked.ppm
for n in 3 4; do try_password "$WRONG_PASSWORD" "$REFUSED"; check "lock_wrong_password_refused_$n" $?; sleep 0.5; done
try_password "$WRONG_PASSWORD" "[LOCK] too many wrong passwords: next try in 30 s"; check fifth_failure_waits $?
waited=$(lines)
type_text "$PASSWORD"; key ret 2              # right, but during the wait
shot locked-wait.ppm
! seen_after "$from" "$UNLOCKED"; check wait_not_bypassed $?
wait_for "[LOCK] wait over" 45 "$waited"; check wait_ends $?
sleep 0.5
lock_ok=0
# Typed only while locked: in the Terminal it would be logged as a command.
if seen_after "$from" "$UNLOCKED"; then lock_ok=1; else try_password "$PASSWORD" "$UNLOCKED" || lock_ok=1; fi
check lock_right_password_accepted $lock_ok
! seen_after "$from" "[SHELL] opened"; check no_keys_leak_while_locked $?
sleep 2
shot unlocked.ppm
from=$(lines)
system_menu 4
wait_for "[LOCK] screen locked" 10 "$from"; check menu_locks $?
sleep 1
if seen_after "$from" "[LOCK] screen locked"; then try_password "$PASSWORD" "$UNLOCKED"; else false; fi
check menu_lock_unlocks $?
grep -a '\[LOCK\] password check took' "$SERIAL" | tr -d '\r' > "$OUT/hash-times.txt"
log "hash times:"; cat "$OUT/hash-times.txt"
! grep -aqF -- "$PASSWORD" "$OUT/serial-2.log"; check password_not_logged_reboot $?
stop_qemu

# Show what is on the disk now (names only, never the content).
mdir -i "$WORK/disk.img" ::/System/Security > "$OUT/security-dir.txt" 2>&1 || true

# ================= Boots 3 to 6: the account file is damaged / gone =================
STORE=::/System/Security/accounts.nlc
BACKUP=::/System/Security/accounts-backup.nlc
get() { rm -f "$2"; mcopy -n -i "$WORK/disk.img" "$1" "$2" 2>/dev/null; }
put() { mcopy -o -i "$WORK/disk.img" "$1" "$2" || fail "cannot write $2"; }
backup_boot() {   # backup_boot NAME STORE-STATUS
    log "account file $1, backup intact: the password is needed and repairs it"
    boot "$OUT/serial-backup-$1.log"
    wait_for "[LOCK] sign-in shown" "$BOOT_TIMEOUT"; check "backup_$1_signin_shown" $?
    seen_after 0 "[ACCOUNT] WARNING: using the backup copy, account file is unusable: $2"; check "backup_$1_used" $?
    wait_for "[DESKTOP] Initial render complete" 60
    sleep 3
    shot "backup-$1.ppm"
    try_password "$WRONG_PASSWORD" "$REFUSED"; check "backup_$1_wrong_password_refused" $?
    sleep 0.5
    ! seen_after 0 "$UNLOCKED" && ! seen_after 0 "repaired"; check "backup_$1_not_repaired_yet" $?
    try_password "$PASSWORD" "$UNLOCKED"; check "backup_$1_right_password_accepted" $?
    seen_after 0 "[ACCOUNT] account file repaired from the backup copy"; check "backup_$1_repair_logged" $?
    ! grep -aqF -- "$PASSWORD" "$SERIAL"; check "backup_$1_password_not_logged" $?
    sleep 3
    stop_qemu
    get "$STORE" "$WORK/repaired" && cmp -s "$WORK/repaired" "$WORK/accounts.nlc"; check "backup_$1_file_repaired" $?
}
blocked_boot() {   # blocked_boot NAME STORE-STATUS
    log "both copies $1: sign-in must stay blocked"
    boot "$OUT/serial-$1.log"
    wait_for "[LOCK] sign-in blocked: account store unusable: $2" "$BOOT_TIMEOUT"; check "$1_store_blocks" $?
    wait_for "[DESKTOP] Initial render complete" 60
    sleep 2
    try_password "$PASSWORD" "[LOCK] still blocked: account store unusable: $2"; check "$1_store_try_again_blocks" $?
    sleep 1
    shot "$1.ppm"
    ! seen_after 0 "$UNLOCKED" && ! seen_after 0 "starting first-run setup"; check "$1_store_never_opens" $?
    stop_qemu
}
if get "$STORE" "$WORK/accounts.nlc"; then
    get "$BACKUP" "$WORK/backup.nlc" && cmp -s "$WORK/backup.nlc" "$WORK/accounts.nlc"; check backup_on_disk $?
    cp "$WORK/accounts.nlc" "$WORK/damaged.nlc"
    size=$(stat -c %s "$WORK/damaged.nlc")
    printf '#' | dd of="$WORK/damaged.nlc" bs=1 seek=$((size / 2)) conv=notrunc status=none
    put "$WORK/damaged.nlc" "$STORE"
    backup_boot corrupt "corrupt"
    mdel -i "$WORK/disk.img" "$STORE" || fail "cannot delete the account file"
    backup_boot missing "not found"
    put "$WORK/damaged.nlc" "$STORE"
    put "$WORK/damaged.nlc" "$BACKUP"
    blocked_boot corrupt "corrupt"
    mdel -i "$WORK/disk.img" "$STORE" "$BACKUP" || fail "cannot delete the account files"
    blocked_boot missing "not found"
else
    check account_file_on_disk 1
fi

summary status "$([ "$STATUS" -eq 0 ] && echo pass || echo fail)"
log "summary: $SUMMARY"
exit "$STATUS"
