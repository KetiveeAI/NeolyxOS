#!/usr/bin/env bash
#
# Host test for scripts/check_elf_segments.sh: it must accept a program with
# separate code and data, and refuse a writable and executable segment, a page
# shared by code and data, an executable stack and a file that is not ELF.
#
# Usage: tests/host/elf_segments_test.sh   (run by scripts/run_host_tests.sh)
#
# Copyright (c) 2025 KetiveeAI

set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
CHECK="$ROOT/scripts/check_elf_segments.sh"
W="$(mktemp -d)"
trap 'rm -rf "$W"' EXIT
cd "$W" || exit 1

cat > p.c <<'C'
int counter = 1;
int zeroed[4];
const char text[] = "constant";
void _start(void) { counter += zeroed[0] + text[0]; for (;;) { } }
C
gcc -ffreestanding -nostdlib -fno-pie -fcf-protection=none -fno-asynchronous-unwind-tables -c p.c -o p.o || { echo "RESULT: FAIL (compile)"; exit 1; }

# script NAME PHDRS-FLAGS-TEXT DATA-FLAGS ALIGN
script() {
    cat > "$1.ld" <<L
ENTRY(_start)
PHDRS { text PT_LOAD FLAGS($2); data PT_LOAD FLAGS($3); stack PT_GNU_STACK FLAGS($5); }
SECTIONS {
    . = 0x1000000;
    .text : { *(.text*) *(.rodata*) } :text
    . = $4;
    .data : { *(.data*) } :data
    .bss : { *(.bss*) } :data
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
L
    ld -nostdlib -z max-page-size=0x1000 --no-warn-rwx-segments --no-warn-execstack \
        -T "$1.ld" -o "$1" p.o 2>ld.txt || { cat ld.txt; echo "RESULT: FAIL (link $1)"; exit 1; }
}
script good   5 6 "ALIGN(4096)" 6
script wx     7 6 "ALIGN(4096)" 6
script shared 5 6 "ALIGN(16)"   6
script stack  5 6 "ALIGN(4096)" 7
echo "not a program" > notelf

FAILS=0
# want FILE EXIT TEXT
want() {
    "$CHECK" "$1" > out.txt 2>&1
    local rc=$?
    if [ $rc -ne "$2" ] || ! grep -q -- "$3" out.txt; then
        FAILS=$((FAILS + 1)); echo "[ELF-SEGMENTS] FAIL $1 (exit $rc, wanted $2 and '$3')"; sed 's/^/    /' out.txt
    fi
}
want good    0 "no writable and executable memory"
want wx      1 "is writable and executable"
want shared  1 "holds both code and writable data"
want stack   1 "executable stack"
want notelf  1 "FAIL\|ERROR"
want missing 1 "ERROR"
"$CHECK" good wx > out.txt 2>&1 && { FAILS=$((FAILS + 1)); echo "[ELF-SEGMENTS] FAIL one bad file among good ones passed"; }

[ "$FAILS" -eq 0 ] && echo "RESULT: PASS" || { echo "RESULT: FAIL ($FAILS)"; exit 1; }
