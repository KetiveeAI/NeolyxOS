#!/bin/sh
# Generates the H.264 fixtures for tests/host/nxvideo_h264_test.c.
# Run from anywhere; writes next to this script. Needs ffmpeg with libx264
# (built with ffmpeg 8.0.1) and gcc.
#
# For every stream h264_<name>.h264 (Annex B) there is h264_<name>.crc: the
# Adler-32 of each decoded frame (planes Y, U, V at the visible size, in
# display order) as printed by ffmpeg's framecrc muxer. The test decodes
# the stream with NXVideo's own decoder and must get the same numbers.
# The .crc files for the existing container fixtures (mp4_h264.mp4,
# mp4_h264_bframes.mp4, mp4_frag.mp4, avi_h264.avi) are written here too.
#
# h264_unsup_*.h264 are streams the decoder must refuse with a reason.
#
# If you regenerate with another x264, the streams change and so do the
# .crc files; the test only needs the two to belong together.
#
# Copyright (c) 2025-2026 KetiveeAI
# SPDX-License-Identifier: MIT
set -eu
cd "$(dirname "$0")"

FF="ffmpeg -hide_banner -loglevel error -y"
BX="-fflags +bitexact -flags:v +bitexact -map_metadata -1"

# enc <name> <lavfi source> <frames> <encoder options...>
enc() {
    name=$1; src=$2; frames=$3; shift 3
    $FF -f lavfi -i "$src" -frames:v "$frames" -pix_fmt yuv420p $BX -c:v libx264 "$@" \
        -threads 1 -bsf:v h264_mp4toannexb -f h264 "h264_$name.h264"
}
# crc <input file> <output .crc>: per-frame Adler-32 of ffmpeg's decode,
# no pixel format conversion, no frame dropped or repeated
crc() {
    $FF -flags +bitexact -i "$1" -map 0:v:0 -fps_mode passthrough -f framecrc - | grep -v '^#' | \
        awk -F, '{ gsub(/ /, "", $6); print $6 }' > "$2"
}

# 1. Constrained Baseline: CAVLC, two reference frames, two slices per picture, IDR every 6
enc baseline "testsrc2=size=64x48:rate=10" 12 -profile:v baseline -g 6 -keyint_min 6 -sc_threshold 0 \
    -x264-params ref=2:slices=2

# 2. Main: CABAC, B-frames (spatial direct), weighted P prediction on a fade
enc main "testsrc2=size=64x48:rate=10,fade=in:0:8" 14 -profile:v main -g 12 -sc_threshold 0 \
    -x264-params bframes=2:b-adapt=0:weightp=2:direct=spatial:ref=2

# 3. Main: temporal direct, implicit weighted bi-prediction, B-pyramid
enc temporal "testsrc2=size=64x48:rate=10" 14 -profile:v main -g 14 -sc_threshold 0 \
    -x264-params bframes=3:b-adapt=0:b-pyramid=normal:direct=temporal:weightb=1:ref=3

# 4. High: 8x8 transform, intra 8x8, CABAC, cropping on both axes (82x50 in 96x64)
enc high "testsrc2=size=82x50:rate=10" 12 -profile:v high -g 12 -sc_threshold 0 \
    -x264-params bframes=2:b-adapt=0:8x8dct=1:ref=2

# 5. High: JVT scaling matrices, CAVLC with the 8x8 transform, chroma QP offset
enc high_cqm "testsrc2=size=64x48:rate=10" 10 -profile:v high -g 10 -sc_threshold 0 \
    -x264-params cqm=jvt:cabac=0:bframes=1:chroma-qp-offset=4

# 6. Baseline without deblocking, full range, BT.709 signalled in the VUI
enc fullrange "testsrc2=size=32x32:rate=10" 6 -profile:v baseline -color_range pc -colorspace bt709 \
    -x264-params no-deblock=1

# 7. I_PCM macroblocks only, CAVLC and CABAC: written by the decoder's own
#    stream writer (x264 does not produce I_PCM on request)
H264_DIR=../../../../nxvideo/src/codecs/h264
MKPCM="${TMPDIR:-/tmp}/nxh264-mkpcm.$$"
gcc -std=c11 -O2 -Wall -Wextra -o "$MKPCM" "$H264_DIR/tests/mkpcm.c" "$H264_DIR/h264_tables.c"
"$MKPCM" cavlc h264_pcm_cavlc.h264
"$MKPCM" cabac h264_pcm_cabac.h264
rm -f "$MKPCM"

for n in baseline main temporal high high_cqm fullrange pcm_cavlc pcm_cabac; do
    crc "h264_$n.h264" "h264_$n.crc"
done

# Containers: frames as ffmpeg decodes the existing fixtures, and one AVI with B-frames
$FF -f lavfi -i testsrc2=size=64x48:rate=10 -frames:v 12 $BX -c:v libx264 -profile:v main -g 6 -keyint_min 6 \
    -sc_threshold 0 -bf 2 -x264-params threads=1:b-adapt=0 -pix_fmt yuv420p avi_h264_bframes.avi
for f in mp4_h264.mp4 mp4_h264_bframes.mp4 mp4_frag.mp4 avi_h264.avi avi_h264_bframes.avi; do
    crc "$f" "${f%.*}.crc"
done

# Streams the decoder must refuse (a few frames each)
U="-f lavfi -i testsrc2=size=64x48:rate=10 -frames:v 3 $BX -threads 1 -bsf:v h264_mp4toannexb -f h264"
$FF $U -pix_fmt yuv420p -c:v libx264 -profile:v high -flags +ildct+ilme -x264-params interlaced=1 h264_unsup_interlaced.h264
$FF $U -pix_fmt yuv420p10le -c:v libx264 -profile:v high10 h264_unsup_high10.h264
$FF $U -pix_fmt yuv422p -c:v libx264 -profile:v high422 h264_unsup_422.h264
$FF $U -pix_fmt yuv444p -c:v libx264 -profile:v high444 h264_unsup_444.h264

for f in h264_*.h264 avi_h264_bframes.avi; do
    echo "== $f $(wc -c < "$f") bytes"
done
