#!/bin/bash
#
# NeolyxOS C++ runtime - regenerate the _GLIBCXX_HAVE_* corrections in
# include/bits/c++config.h.
#
# The compiler's libstdc++ c++config.h is generated for glibc. For every
# "_GLIBCXX_HAVE_<NAME> 1" it sets, this script checks nxlibc
# (sdk/libc/include): a <NAME>_H header must exist as a file, any other
# name must be declared (as a lower-case word) in nxlibc's headers. Missing
# ones are written as #undef lines between the GENERATED markers. Run it
# after adding functions or headers to nxlibc, or with a new GCC.
#
# Usage: sdk/cxx/tools/gen_have_list.sh [g++]
#
# Copyright (c) 2025-2026 KetiveeAI
# SPDX-License-Identifier: MIT

set -euo pipefail

CXX="${1:-g++}"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
LIBC_INC="$HERE/../libc/include"
CONFIG="$HERE/include/bits/c++config.h"
MAJOR="$("$CXX" -dumpversion | cut -d. -f1)"
TRIPLE="$("$CXX" -dumpmachine)"
HOST_CONFIG="/usr/include/$TRIPLE/c++/$MAJOR/bits/c++config.h"
[ -f "$HOST_CONFIG" ] || { echo "gen_have_list: no $HOST_CONFIG" >&2; exit 1; }

# Compiler-provided headers and properties of the compiler, not of the C library
KEEP=" AS_SYMVER_DIRECTIVE ATOMIC_LOCK_POLICY C99_FLT_EVAL_TYPES EXCEPTION_PTR_SINCE_GCC46 FLOAT_H STDALIGN_H STDBOOL_H STDINT_H SYMVER_SYMBOL_RENAMING_RUNTIME_SUPPORT "

block="$(mktemp)"
trap 'rm -f "$block"' EXIT
{
    echo "/* GENERATED BEGIN (sdk/cxx/tools/gen_have_list.sh; do not edit by hand)"
    echo " * Every _GLIBCXX_HAVE_* the glibc configuration sets for a function or"
    echo " * header nxlibc does not have. Most matter only to the compiled library;"
    echo " * the long double math functions and C headers among them matter to"
    echo " * <cmath>, <cstdio> and friends. */"
    for m in $(grep -o '^#define _GLIBCXX_HAVE_[A-Z0-9_]* 1' "$HOST_CONFIG" | awk '{print $2}' | sed 's/_GLIBCXX_HAVE_//'); do
        case "$KEEP" in *" $m "*) continue ;; esac
        case "$m" in
            *_H) f="$(echo "${m%_H}" | tr 'A-Z_' 'a-z/').h"
                 [ -f "$LIBC_INC/$f" ] || echo "#undef _GLIBCXX_HAVE_$m" ;;
            *)   fn="$(echo "$m" | tr 'A-Z' 'a-z')"
                 grep -rqw -- "$fn" "$LIBC_INC" || echo "#undef _GLIBCXX_HAVE_$m" ;;
        esac
    done
    echo "/* GENERATED END */"
} > "$block"

python3 - "$CONFIG" "$block" <<'PY'
import sys
cfg, blk = sys.argv[1], open(sys.argv[2]).read()
s = open(cfg).read()
b = s.find("/* GENERATED BEGIN")
e = s.find("/* GENERATED END */")
if b < 0 or e < 0:
    sys.exit("gen_have_list: GENERATED markers missing in " + cfg)
e += len("/* GENERATED END */\n")
open(cfg, "w").write(s[:b] + blk + s[e:])
PY
echo "gen_have_list: $(grep -c '^#undef' "$block") corrections written to $CONFIG"
