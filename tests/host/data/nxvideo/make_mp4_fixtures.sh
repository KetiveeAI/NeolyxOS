#!/bin/sh
# Generates the MP4 / QuickTime fixtures for tests/host/nxvideo_mp4_test.c.
# Run from anywhere; writes next to this script. Needs ffmpeg with libx264
# and the native aac encoder (built with ffmpeg 8.0.1). Every output is a
# few kilobytes. Values the test checks (packet sizes, offsets, times) were
# read with:
#   ffprobe -v error -show_entries packet=stream_index,pts,dts,duration,size,pos,flags \
#           -of compact <file>
# If you regenerate with another ffmpeg, re-read them and update the test.
#
# Copyright (c) 2025-2026 KetiveeAI
# SPDX-License-Identifier: MIT
set -eu
cd "$(dirname "$0")"

FF="ffmpeg -hide_banner -loglevel error -y -bitexact"
SRC="-f lavfi -i testsrc=size=64x48:rate=10"
TONE="-f lavfi -i sine=frequency=440:sample_rate=8000"

# 1. QuickTime: Motion JPEG 64x48, 10 frames at 10 fps + PCM s16le ('sowt') 8 kHz mono, 1 s
$FF $SRC $TONE -t 1 -map 0:v -map 1:a -c:v mjpeg -q:v 10 -frames:v 10 \
    -c:a pcm_s16le -f mov mp4_mjpeg_pcm.mov

# 2. H.264 baseline 64x48, 12 frames, no B-frames, keyframe every 6 frames
$FF $SRC -frames:v 12 -c:v libx264 -profile:v baseline -bf 0 -g 6 -keyint_min 6 \
    -sc_threshold 0 -x264-params threads=1 -pix_fmt yuv420p mp4_h264.mp4

# 3. H.264 main with B-frames (ctts + edit list media_time) + AAC 8 kHz mono
$FF $SRC $TONE -t 1.2 -map 0:v -map 1:a -frames:v 12 -c:v libx264 -profile:v main -bf 2 \
    -g 12 -sc_threshold 0 -x264-params threads=1:b-adapt=0 -pix_fmt yuv420p \
    -c:a aac -b:a 16k mp4_h264_bframes.mp4

# 4. Fragmented: H.264, a fragment at every keyframe (every 4 frames), empty moov
$FF $SRC -frames:v 12 -c:v libx264 -profile:v baseline -bf 0 -g 4 -keyint_min 4 \
    -sc_threshold 0 -x264-params threads=1 -pix_fmt yuv420p \
    -movflags frag_keyframe+empty_moov mp4_frag.mp4

# 5. Leading empty edit: the video starts 0.5 s into the presentation
$FF -itsoffset 0.5 $SRC -frames:v 6 -c:v mjpeg -q:v 10 mp4_edit.mp4
