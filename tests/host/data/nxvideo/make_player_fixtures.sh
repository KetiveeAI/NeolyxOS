#!/bin/sh
# Fixtures for tests/host/nxvideo_player_test.c (run from this directory).
#
# player_gap.avi: 32x24 Motion JPEG at a 10 fps AVI rate with only every
# other frame stored: the gaps are empty "00dc" chunks (AVI's "show the
# previous picture again"). Pictures at 0, 0.2, 0.4 and 0.6 s, each 0.1 s.
#
# The player test also uses avi_mjpeg_pcm.avi, avi_raw_bgra.avi,
# avi_pcm_u8.avi, avi_h264.avi (make_avi_fixtures.sh) and
# mp4_mjpeg_pcm.mov (make_mp4_fixtures.sh).
#
# Copyright (c) 2025-2026 KetiveeAI
# SPDX-License-Identifier: MIT
set -e
FF="ffmpeg -hide_banner -loglevel error -y"
BX="-fflags +bitexact -flags:v +bitexact -map_metadata -1"

$FF -f lavfi -i testsrc=size=32x24:rate=5 -frames:v 4 $BX \
    -vf "settb=1/10,setpts=N*2" -fps_mode passthrough -enc_time_base 1/10 \
    -c:v mjpeg -q:v 10 player_gap.avi

echo "== player_gap.avi $(wc -c < player_gap.avi) bytes"
ffprobe -v error -show_entries packet=pts_time,duration_time,size -of compact player_gap.avi
