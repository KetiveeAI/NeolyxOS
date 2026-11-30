#!/bin/bash
#
# NeolyxOS - turn the addresses of a kernel crash report into function names.
#
# The kernel prints raw addresses (it carries no symbol table). This script
# reads a serial log, takes the "RIP:" line and the "Stack trace" entries of
# every crash report in it, and resolves them against the kernel.elf that
# was built together with the kernel that crashed.
#
# Usage: scripts/symbolize.sh SERIAL_LOG [KERNEL_ELF]
#   SERIAL_LOG   serial output of the run (for example build/qemu-run/serial.log)
#   KERNEL_ELF   default: kernel/kernel.elf
#
# Exit status: 0 addresses resolved or none found, 2 usage or missing file.

set -u

fail() { echo "symbolize: $*" >&2; exit 2; }

[ $# -ge 1 ] && [ $# -le 2 ] || fail "usage: scripts/symbolize.sh SERIAL_LOG [KERNEL_ELF]"
LOG="$1"
ELF="${2:-kernel/kernel.elf}"
[ -r "$LOG" ] || fail "cannot read serial log '$LOG'"
[ -r "$ELF" ] || fail "cannot read kernel ELF '$ELF' (build the kernel first)"
command -v addr2line >/dev/null 2>&1 || fail "addr2line not found (install binutils)"

found=0
while IFS= read -r line; do
    addr=$(printf '%s\n' "$line" | grep -oE '0x[0-9A-Fa-f]{16}' | head -1)
    [ -n "$addr" ] || continue
    label=$(printf '%s\n' "$line" | sed -E 's/[[:space:]]*0x[0-9A-Fa-f]{16}.*//; s/^[[:space:]]+//')
    resolved=$(addr2line -f -e "$ELF" "$addr" 2>/dev/null | tr '\n' ' ' | sed 's/ $//')
    [ -n "$resolved" ] || resolved="?? ??:0"
    printf '%-5s %s  %s\n' "$label" "$addr" "$resolved"
    found=$((found + 1))
done < <(tr -d '\r' < "$LOG" | grep -aE '^(RIP:|  #[0-9]+ )')

if [ "$found" -eq 0 ]; then
    echo "symbolize: no crash report addresses in '$LOG'"
fi
exit 0
