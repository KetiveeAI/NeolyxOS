#!/bin/bash
#
# NeolyxOS - check that no program has memory that is writable and executable.
#
# Usage: scripts/check_elf_segments.sh FILE...
#
# For every ELF file, fails when
#   - a loadable segment is writable and executable, or
#   - two segments share a page and together make it writable and executable
#     (the kernel gives a shared page the rights of both), or
#   - it asks for an executable stack.
# docs/kernel/proposals/memory-protection.md, step 1. build_all.sh runs it on
# the kernel, the desktop and every program of the boot image.
#
# Exit status: 0 all files pass, 1 a file fails or cannot be read, 2 usage.
#
# Copyright (c) 2025 KetiveeAI

set -uo pipefail

[ $# -ge 1 ] || { echo "usage: scripts/check_elf_segments.sh FILE..." >&2; exit 2; }
command -v readelf >/dev/null 2>&1 || { echo "[ELF-CHECK] ERROR: readelf not found (binutils)" >&2; exit 1; }

STATUS=0
for f in "$@"; do
    if ! headers=$(LC_ALL=C readelf -lW -- "$f" 2>&1); then
        echo "[ELF-CHECK] ERROR: cannot read $f" >&2
        STATUS=1
        continue
    fi
    loads=0
    bad=""
    declare -A page_flags=()
    while read -r type _ vaddr _ _ memsz rest; do
        flags="${rest% *}"               # the last word is the alignment
        case "$type" in
            GNU_STACK)
                case "$flags" in *E*) bad+="    asks for an executable stack"$'\n' ;; esac
                continue ;;
            LOAD) ;;
            *) continue ;;
        esac
        loads=$((loads + 1))
        [ $((memsz)) -gt 0 ] || continue
        first=$((vaddr >> 12))
        last=$(((vaddr + memsz - 1) >> 12))
        case "$flags" in
            *W*E*) bad+="    segment at $vaddr is writable and executable"$'\n'; continue ;;
        esac
        # Segments do not overlap, so only their first and last page can be shared
        for p in "$first" "$last"; do
            page_flags[$p]="${page_flags[$p]:-}$flags"
        done
    done <<< "$headers"
    for p in "${!page_flags[@]}"; do
        case "${page_flags[$p]}" in
            *W*E*|*E*W*) bad+="    page $(printf '0x%x' $((p << 12))) holds both code and writable data"$'\n' ;;
        esac
    done
    unset page_flags
    if [ "$loads" -eq 0 ]; then bad+="    has no loadable segment"$'\n'; fi
    if [ -n "$bad" ]; then
        echo "[ELF-CHECK] FAIL $f" >&2
        printf '%s' "$bad" >&2
        STATUS=1
    fi
done
[ "$STATUS" -eq 0 ] && echo "[ELF-CHECK] $# file(s): no writable and executable memory"
exit "$STATUS"
