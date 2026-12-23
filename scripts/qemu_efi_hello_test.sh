#!/bin/bash
#
# NeolyxOS - boot the "hello" UEFI programs (boot/hello/) on OVMF.
#
# Checks our own UEFI headers, library, linker script and elf2pe on real
# firmware code: loadtest.efi starts hello.efi at its preferred address,
# then with that range already in use (the firmware must relocate the
# image), then next to a second loaded copy. No NeolyxOS image is needed.
#
# Usage: scripts/qemu_efi_hello_test.sh [--machine pc|q35] [--out DIR] [--wait-vm SEC]
#   --machine  QEMU machine type (default: both, one after the other)
#   --out      folder for the serial logs (default: build/qemu-efi-hello)
#   --wait-vm  wait up to SEC seconds (default 900) for other VMs to finish
#
# Exit status: 0 when every run ends with "[LOADTEST] RESULT: PASS".
# Needs: gcc, binutils, qemu-system-x86_64, OVMF, mtools, dosfstools.
#
# Copyright (c) 2026 KetiveeAI

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="$ROOT/build/qemu-efi-hello"
MACHINES=(pc q35)
WAIT_VM=900
TIMEOUT=90

fail() { echo "[EFI-HELLO] ERROR: $*" >&2; exit 2; }

while [ $# -gt 0 ]; do
    case "$1" in
        --machine) [ $# -ge 2 ] || fail "--machine needs a type"; MACHINES=("$2"); shift 2 ;;
        --out)     [ $# -ge 2 ] || fail "--out needs a folder"; OUT="$2"; shift 2 ;;
        --wait-vm) [ $# -ge 2 ] || fail "--wait-vm needs seconds"; WAIT_VM="$2"; shift 2 ;;
        -h|--help) sed -n '2,/^# Copyright/p' "$0"; exit 0 ;;
        *)         fail "unknown option: $1" ;;
    esac
done
case "${MACHINES[0]}" in pc|q35) ;; *) fail "--machine must be pc or q35" ;; esac
case "$WAIT_VM" in ''|*[!0-9]*) fail "--wait-vm must be a whole number" ;; esac

OVMF=""
for f in /usr/share/ovmf/OVMF.fd /usr/share/OVMF/OVMF.fd /usr/share/qemu/OVMF.fd; do
    [ -f "$f" ] && { OVMF="$f"; break; }
done
[ -n "$OVMF" ] || fail "OVMF firmware not found (install the ovmf package)"

make -C "$ROOT/boot/hello" >/dev/null || fail "boot/hello did not build"

mkdir -p "$OUT" || fail "cannot create $OUT"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
IMG="$WORK/hello.img"
{ dd if=/dev/zero of="$IMG" bs=1M count=40 status=none && mkfs.fat -F 32 "$IMG" >/dev/null &&
  mmd -i "$IMG" ::/EFI ::/EFI/BOOT &&
  mcopy -i "$IMG" "$ROOT/boot/build/hello/loadtest.efi" ::/EFI/BOOT/BOOTX64.EFI &&
  mcopy -i "$IMG" "$ROOT/boot/build/hello/hello.efi" ::/hello.efi; } || fail "cannot make the test image"

ACCEL=(-accel tcg)
[ -r /dev/kvm ] && [ -w /dev/kvm ] && ACCEL=(-enable-kvm -cpu host)

STATUS=0
for machine in "${MACHINES[@]}"; do
    LOG="$OUT/serial-$machine.log"
    waited=0
    while pgrep -x qemu-system-x86 >/dev/null && [ "$waited" -lt "$WAIT_VM" ]; do
        sleep 1; waited=$((waited + 1))
    done
    : > "$LOG" || fail "cannot write $LOG"
    # A fresh copy each time: OVMF started with -bios may save its boot
    # settings on the disk (NvVars), and the next machine would read them.
    cp "$IMG" "$WORK/boot.img" || fail "cannot copy the test image"
    # loadtest.efi switches the machine off; the timeout is for a hang
    timeout "$TIMEOUT" qemu-system-x86_64 "${ACCEL[@]}" -bios "$OVMF" -machine "$machine",usb=off \
        -m 512M -device ahci,id=ahci0 -drive file="$WORK/boot.img",format=raw,if=none,id=boot \
        -device ide-hd,drive=boot,bus=ahci0.0 -display none -monitor none -net none \
        -serial file:"$LOG" -no-reboot
    tr -d '\r' < "$LOG" | grep -aoE '\[(HELLO|LOADTEST)\].*' | sed "s/^/  $machine  /"
    if tr -d '\r' < "$LOG" | grep -aqF '[LOADTEST] RESULT: PASS'; then
        echo "[EFI-HELLO] $machine: PASS"
    else
        echo "[EFI-HELLO] $machine: FAIL (see $LOG)"
        STATUS=1
    fi
done
exit $STATUS
