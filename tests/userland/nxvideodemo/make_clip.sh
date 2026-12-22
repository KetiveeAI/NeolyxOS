#!/bin/sh
# How clip.avi was made (ffmpeg 6+). 160x120 Motion JPEG, 15 fps, 3 s,
# with 8 kHz mono u8 PCM; about 134 KB.
#
# Copyright (c) 2025-2026 KetiveeAI
# SPDX-License-Identifier: MIT
set -e
cd "$(dirname "$0")"
ffmpeg -hide_banner -loglevel error -y \
    -f lavfi -i testsrc2=size=160x120:rate=15 -f lavfi -i sine=frequency=440:sample_rate=8000 -t 3 \
    -fflags +bitexact -flags:v +bitexact -flags:a +bitexact -map_metadata -1 \
    -c:v mjpeg -q:v 20 -c:a pcm_u8 -ac 1 clip.avi

# clip_h264.mp4: 320x180 H.264 High profile with B-frames, 24 fps, 3 s
# (72 pictures), no sound; about 60 KB. Plays through the NXVideo H.264
# decoder (nxvideo/src/codecs/h264).
ffmpeg -hide_banner -loglevel error -y \
    -f lavfi -i testsrc2=size=320x180:rate=24 -t 3 \
    -fflags +bitexact -flags:v +bitexact -map_metadata -1 \
    -c:v libx264 -profile:v high -preset medium -crf 30 -bf 2 -pix_fmt yuv420p \
    -movflags +faststart clip_h264.mp4
