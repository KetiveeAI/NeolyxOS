#!/bin/bash
#
# NeolyxOS - make a disk image as the installer leaves a disk: GPT with a FAT32
# EFI partition and a system partition, from the files of neolyx.img. For tests
# and development. The layout: docs/kernel/proposals/installer.md, "The disk
# contract".
#
# Usage: scripts/make_gpt_image.sh [options] [output.img]   (default: neolyx-gpt.img)
#   --image FILE   take the files from this image (default: neolyx.img)
#   --fs nxfs|fat  file system of the system partition (default: nxfs)
#   --size MIB     size of the whole disk (default: 1024, at least 800)
#   --setup-done   add the Setup marker, so it starts on the desktop
#
# Needs: sgdisk (gdisk), mkfs.fat (dosfstools), mtools, gcc for --fs nxfs.
#
# Copyright (c) 2026 KetiveeAI

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SRC="$ROOT/neolyx.img"
OUT="$ROOT/neolyx-gpt.img"
FS=nxfs
SIZE=1024
SETUP_DONE=0

ESP_FIRST=2048
ESP_SECTORS=1048576         # 512 MiB
SYSTEM_TYPE=5346584E-0000-0100-4E45-4F4C59584F53

fail() { echo "[GPT-IMG] ERROR: $*" >&2; exit 1; }

while [ $# -gt 0 ]; do
    case "$1" in
        --image) [ $# -ge 2 ] || fail "--image needs a file"; SRC="$2"; shift 2 ;;
        --fs)    [ $# -ge 2 ] || fail "--fs needs nxfs or fat"; FS="$2"; shift 2 ;;
        --size)  [ $# -ge 2 ] || fail "--size needs a number of MiB"; SIZE="$2"; shift 2 ;;
        --setup-done) SETUP_DONE=1; shift ;;
        -h|--help) sed -n '2,/^# Copyright/p' "$0"; exit 0 ;;
        -*)      fail "unknown option: $1" ;;
        *)       OUT="$1"; shift ;;
    esac
done
case "$FS" in nxfs|fat) ;; *) fail "--fs must be nxfs or fat" ;; esac
case "$SIZE" in ''|*[!0-9]*) fail "--size must be a number of MiB" ;; esac
[ "$SIZE" -ge 800 ] || fail "--size must be at least 800"
case "$OUT" in /dev/*) fail "refusing to write to a device ($OUT)" ;; esac
[ -f "$SRC" ] || fail "$SRC not found: run ./build_all.sh and ./rebuild_image.sh first"
for tool in sgdisk mkfs.fat mcopy; do
    command -v "$tool" >/dev/null 2>&1 || fail "'$tool' not found (install gdisk, dosfstools, mtools)"
done

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" "$OUT.tmp"' EXIT

echo "[GPT-IMG] Copying files out of $SRC..."
mkdir -p "$WORK/system"
mcopy -s -n -i "$SRC" "::/*" "$WORK/system/" >/dev/null
mkdir -p "$WORK/esp"
mv "$WORK/system/EFI" "$WORK/esp/EFI"
rm -f "$WORK/system/kernel.bin" "$WORK/system/INSTALLED.MRK" "$WORK/system/NvVars"
for d in EFI Users Applications Library tmp System/Config; do mkdir -p "$WORK/system/$d"; done
if [ "$SETUP_DONE" -eq 1 ]; then
    printf '# NeolyxOS first-run setup marker (written by scripts/make_gpt_image.sh)\n[setup]\n' \
        > "$WORK/system/System/Config/setup_complete.nlc"
fi

echo "[GPT-IMG] Creating a ${SIZE} MiB disk..."
rm -f "$OUT.tmp"
truncate -s "${SIZE}M" "$OUT.tmp"
SYSTEM_FIRST=$((ESP_FIRST + ESP_SECTORS))
sgdisk --clear --set-alignment=2048 \
       --new=1:$ESP_FIRST:$((SYSTEM_FIRST - 1)) --typecode=1:EF00 --change-name=1:"EFI System" \
       --new=2:$SYSTEM_FIRST:0 --typecode=2:$SYSTEM_TYPE --change-name=2:"NeolyxOS" \
       "$OUT.tmp" >/dev/null || fail "sgdisk failed"
LAST=$(sgdisk --info=2 "$OUT.tmp" | awk '/Last sector:/ {print $3}')
[ -n "$LAST" ] || fail "could not read the partition table"
SYSTEM_SECTORS=$((LAST - SYSTEM_FIRST + 1))

# format_fat FIRST SECTORS LABEL FOLDER
format_fat() {
    mkfs.fat -F 32 -s 8 -n "$3" --offset="$1" "$OUT.tmp" $(($2 / 2)) >/dev/null 2>&1 || fail "mkfs.fat failed"
    mcopy -s -i "$OUT.tmp@@$(($1 * 512))" "$4"/* "::/" || fail "mcopy failed"
}
echo "[GPT-IMG] EFI partition: FAT32, sector $ESP_FIRST, $ESP_SECTORS sectors"
format_fat $ESP_FIRST $ESP_SECTORS NEOLYX-EFI "$WORK/esp"

echo "[GPT-IMG] System partition: $FS, sector $SYSTEM_FIRST, $SYSTEM_SECTORS sectors"
if [ "$FS" = fat ]; then
    # 4 KB clusters: FAT32 needs 65,525 of them, about 257 MiB
    [ "$SYSTEM_SECTORS" -ge 540672 ] || fail "too small for a FAT32 system partition"
    format_fat $SYSTEM_FIRST $SYSTEM_SECTORS NEOLYXOS "$WORK/system"
else
    make -s -C "$ROOT/tools/nxfs" || fail "tools/nxfs does not build"
    nxfs() { "$ROOT/tools/nxfs/build/nxfs" -o $((SYSTEM_FIRST * 512)) -s $((SYSTEM_SECTORS * 512)) "$@"; }
    nxfs format "$OUT.tmp" NeolyxOS || fail "cannot format the system partition"
    nxfs fill "$OUT.tmp" "$WORK/system" || fail "cannot fill the system partition"
    nxfs check "$OUT.tmp" || fail "the finished system partition is damaged"
fi
sgdisk --verify "$OUT.tmp" | grep -q "No problems found" || fail "the finished image has a bad partition table"
mv "$OUT.tmp" "$OUT"
echo "[GPT-IMG] Done: $OUT"
