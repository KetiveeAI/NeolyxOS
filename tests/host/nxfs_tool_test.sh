#!/usr/bin/env bash
#
# Host test for tools/nxfs: fill a volume and read it back, also in a GPT
# partition, then damage it by hand: "check" must see each kind of damage,
# and must never write to the image.
#
# Usage: tests/host/nxfs_tool_test.sh   (run by scripts/run_host_tests.sh)
#
# Copyright (c) 2026 KetiveeAI

set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
NXFS="$ROOT/tools/nxfs/build/nxfs"
make -s -C "$ROOT/tools/nxfs" || { echo "RESULT: FAIL (build)"; exit 1; }

W="$(mktemp -d)"
trap 'rm -rf "$W"' EXIT
cd "$W" || exit 1
CHECKS=0 FAILS=0
fail() { FAILS=$((FAILS + 1)); echo "[NXFS-TOOL] FAIL $1"; sed 's/^/    /' out.txt; }
# want NAME EXIT TEXT COMMAND...: the exit status, and TEXT in the output
want() {
    local name="$1" code="$2" text="$3"; shift 3
    CHECKS=$((CHECKS + 1))
    "$@" > out.txt 2>&1
    local rc=$?
    { [ $rc -eq "$code" ] && { [ -z "$text" ] || grep -q -- "$text" out.txt; }; } || fail "$name (exit $rc, wanted $code and '$text')"
}

mkdir -p in/a/b in/empty
printf 'hello' > in/a/hello.txt
: > in/a/nothing
head -c 4096 /dev/urandom > in/a/b/one-block
head -c 3000001 /dev/urandom > in/a/b/big
for i in $(seq 120); do echo "$i" > "in/a/a file with a rather long name, number $i"; done

truncate -s 32M v.img
want "format" 0 "" "$NXFS" format v.img TEST
want "fill" 0 "" "$NXFS" fill v.img in
want "check" 0 "RESULT: CLEAN" "$NXFS" check v.img
want "get" 0 "" "$NXFS" get v.img / back
want "the copy is the same" 0 "" diff -r in back
want "replace" 0 "" "$NXFS" put v.img in/a/hello.txt /a/b/big
want "move" 0 "" "$NXFS" mv v.img /a/b/big /a/b/small
want "read" 0 "hello" "$NXFS" get v.img /a/b/small -
want "delete" 0 "" "$NXFS" rm v.img /a/b
want "check after that" 0 "RESULT: CLEAN" "$NXFS" check v.img
want "no such file" 1 "" "$NXFS" get v.img /none -
want "not a volume" 1 "" "$NXFS" check in/a/hello.txt
truncate -s 1M small.img
"$NXFS" format small.img > out.txt 2>&1
mkdir -p twins; echo 1 > twins/Case; echo 2 > twins/case
truncate -s 8M twins.img; "$NXFS" format twins.img
want "names that differ in letter case only are refused" 1 "differ in letter case only" "$NXFS" fill twins.img twins
want "a full volume is an error" 1 "" "$NXFS" fill small.img in

# In a partition: nothing outside it changes
truncate -s 40M disk.img
python3 - disk.img <<'PY'
import struct, sys, zlib
f = open(sys.argv[1], "r+b")
n = 40 * 2048
e = bytes.fromhex("4E584653000000014E454F4C59584F53") + b"\x11" * 16 + struct.pack("<QQQ", 4096, 4096 + 32 * 2048 - 1, 0)
table = (e.ljust(128, b"\0")).ljust(128 * 128, b"\0")
def header(me, other, at):
    h = struct.pack("<8sIIIIQQQQ16sQIII", b"EFI PART", 0x10000, 92, 0, 0, me, other, 34, n - 34, b"\x22" * 16, at, 128, 128, zlib.crc32(table))
    return h[:16] + struct.pack("<I", zlib.crc32(h)) + h[20:]
for at, data in ((512, header(1, n - 1, 2)), (1024, table), ((n - 33) * 512, table), ((n - 1) * 512, header(n - 1, 1, n - 33))):
    f.seek(at); f.write(data)
PY
OFF=$((4096 * 512)) SIZE=$((32 * 1048576))
outside() { head -c $OFF disk.img | sha256sum; tail -c +$((OFF + SIZE + 1)) disk.img | sha256sum; }
before="$(outside)"
want "format a partition" 0 "" "$NXFS" -o $OFF -s $SIZE format disk.img
want "where" 0 "^$OFF $SIZE\$" "$NXFS" where disk.img
want "fill a partition" 0 "" "$NXFS" fill disk.img in
want "check a partition" 0 "RESULT: CLEAN" "$NXFS" check disk.img
CHECKS=$((CHECKS + 1)); [ "$before" = "$(outside)" ] || fail "wrote outside the partition"

# Damage. break.py IMAGE KIND changes the raw blocks
cat > break.py <<'PY'
import struct, sys, zlib
BS, NOTE = 4096, 240     # the note of a move is at byte 240 of the superblock
f = open(sys.argv[1], "r+b")
def rd(at, n): f.seek(at); return f.read(n)
def wr(at, b): f.seek(at); f.write(b)
s = rd(0, BS)
total, _, inodes, _, table, bmap, imap, root = struct.unpack_from("<8Q", s, 16)
def ino(n): return (table + n // 15) * BS + n % 15 * 272
def extent(n): return struct.unpack("<QII", rd(ino(n) + 64, 16))
def bit(m, n, on):
    at = m * BS + n // 8
    b = rd(at, 1)[0]
    wr(at, bytes([b | 1 << n % 8 if on else b & ~(1 << n % 8)]))
def names(n):
    start, count, _ = extent(n)
    for b in range(start, start + count):
        d, p = rd(b * BS, BS), 0
        while p < BS:
            i, rl, nl, _t = struct.unpack_from("<QHBB", d, p)
            if i: yield d[p + 12:p + 12 + nl].decode(), i, b * BS + p
            p += rl
top = {n: (i, at) for n, i, at in names(root)}
x, y = top["x"], top["y"]
kind = sys.argv[2]
if kind == "twice": wr(ino(y[0]) + 64, struct.pack("<Q", extent(x[0])[0]))
elif kind == "two-names": wr(y[1], struct.pack("<Q", x[0]))
elif kind in ("moving", "moving-elsewhere", "bad-note"):
    # /x also in the folder /d, as a move cut off half way leaves it
    d = top["d"][0]
    last = [(n, i, at) for n, i, at in names(d)][-1]    # "..": split its record
    rl, = struct.unpack("<H", rd(last[2] + 8, 2))
    wr(last[2] + 8, struct.pack("<H", 16))
    wr(last[2] + 16, struct.pack("<QHBB", x[0], rl - 16, 1, 1) + b"x")
    note = struct.pack("<QQQ", x[0], 1, 1 if kind == "moving-elsewhere" else d)
    wr(NOTE, note + struct.pack("<I", zlib.crc32(note, 0xFFFFFFFF) ^ (kind == "bad-note")))
elif kind == "marked-free": bit(bmap, extent(x[0])[0], False)
elif kind == "inode-free": bit(imap, x[0], False)
elif kind == "lost-block": bit(bmap, total - 2, True)
elif kind == "lost-inode": bit(imap, inodes - 2, True)
elif kind == "outside": wr(ino(x[0]) + 64, struct.pack("<Q", total + 5))
elif kind == "tables": wr(ino(x[0]) + 64, struct.pack("<Q", table))
elif kind == "names": wr(x[1] + 8, struct.pack("<H", 3))
elif kind == "same-name": wr(y[1] + 12, b"x")
elif kind == "other-case": wr(y[1] + 12, b"X")
elif kind == "slash": wr(y[1] + 12, b"/")
elif kind == "count": wr(ino(x[0]) + 24, struct.pack("<Q", 9))
elif kind == "tail": wr(ino(x[0]) + 16, struct.pack("<Q", 0))
elif kind == "superblock": wr(80, b"\x01")
else: sys.exit("unknown kind")
PY
truncate -s 8M ok.img
"$NXFS" format ok.img
echo one > x; echo two > y
"$NXFS" put ok.img x /x
"$NXFS" put ok.img y /y
"$NXFS" mkdir ok.img /d
want "before the damage" 0 "RESULT: CLEAN" "$NXFS" check ok.img
broken() {
    cp ok.img bad.img
    python3 break.py bad.img "$1" > out.txt 2>&1 || { fail "break.py $1"; return; }
    local sum; sum="$(sha256sum < bad.img)"
    want "$1" "$2" "$3" "$NXFS" check bad.img
    CHECKS=$((CHECKS + 1)); [ "$sum" = "$(sha256sum < bad.img)" ] || fail "check wrote to the image ($1)"
}
broken twice       1 "used twice"
broken two-names   1 "two names"
broken moving      0 "RESULT: CLEAN"
want "the next mount ends the move" 0 "" "$NXFS" ls bad.img /
want "after it" 0 "RESULT: CLEAN" "$NXFS" check bad.img
want "one name left" 0 "/d/x" "$NXFS" ls bad.img /d
broken moving-elsewhere 1 "two names"
broken bad-note    1 "note of an unfinished move is damaged"
broken marked-free 1 "marked as free"
broken inode-free  1 "is marked as free"
broken lost-block  3 "LOST: 1 blocks (4 KB) and 0 inodes"
broken lost-inode  3 "LOST: 0 blocks (0 KB) and 1 inodes"
broken outside     1 "outside the volume"
broken tables      1 "outside the data area"
broken names       1 "list of names"
broken same-name   1 "has the name x twice"
broken other-case  0 "x and X differ in letter case only"
broken slash       1 "no path can reach"
broken count       1 "and says 9"
broken tail        1 "behind its end"
broken superblock  1 "superblock checksum"

echo "$CHECKS checks, $FAILS failed"
[ $FAILS -eq 0 ] && echo "RESULT: PASS" || { echo "RESULT: FAIL"; exit 1; }
