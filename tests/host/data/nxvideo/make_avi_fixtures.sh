#!/bin/sh
# Regenerates the AVI fixtures for tests/host/nxvideo_avi_test.c and prints
# what ffprobe reports for them (the test hard-codes those values).
#
# Run from anywhere: ./tests/host/data/nxvideo/make_avi_fixtures.sh
# Needs ffmpeg + ffprobe (with libx264 for avi_h264.avi). Every file is
# well under 64 KB. Output is deterministic for a given ffmpeg build
# (-fflags +bitexact, -map_metadata -1).
#
# OpenDML (indx / ix##) files are not made here: ffmpeg writes those only
# for files over 1 GB. The test builds one in memory from avi_mjpeg_pcm.avi.
set -eu
cd "$(dirname "$0")"

FF="ffmpeg -hide_banner -loglevel error -y"
BX="-fflags +bitexact -flags:v +bitexact -flags:a +bitexact -map_metadata -1"

# 64x48 Motion JPEG, 10 frames at 10 fps + PCM s16le mono 8 kHz, 1 s
$FF -f lavfi -i testsrc=size=64x48:rate=10 -f lavfi -i sine=frequency=440:sample_rate=8000 -t 1 \
    $BX -c:v mjpeg -q:v 10 -c:a pcm_s16le -ac 1 avi_mjpeg_pcm.avi

# raw video, 16x12, 3 frames at 5 fps, in each layout the AVI reader maps
for pf in bgr24 bgra yuv420p gray yuyv422 uyvy422; do
    $FF -f lavfi -i testsrc=size=16x12:rate=5 -frames:v 3 $BX -c:v rawvideo -pix_fmt $pf avi_raw_$pf.avi
done

# H.264, 64x48, 12 frames at 25 fps, keyframe every 5, no B-frames
$FF -f lavfi -i testsrc=size=64x48:rate=25 -frames:v 12 $BX -c:v libx264 -g 5 -keyint_min 5 \
    -sc_threshold 0 -bf 0 -pix_fmt yuv420p avi_h264.avi

# audio only: u8 stereo 11025 Hz 0.2 s; f32le mono 8 kHz 0.1 s; mu-law mono 8 kHz 0.1 s
$FF -f lavfi -i sine=frequency=440:sample_rate=11025 -t 0.2 $BX -c:a pcm_u8 -ac 2 avi_pcm_u8.avi
$FF -f lavfi -i sine=frequency=440:sample_rate=8000 -t 0.1 $BX -c:a pcm_f32le -ac 1 avi_pcm_f32.avi
$FF -f lavfi -i sine=frequency=440:sample_rate=8000 -t 0.1 $BX -c:a pcm_mulaw -ac 1 avi_pcm_mulaw.avi

for f in avi_*.avi; do
    echo "== $f $(wc -c < "$f") bytes"
    ffprobe -v error -show_entries stream=index,codec_name,codec_tag_string,width,height,pix_fmt,r_frame_rate,sample_rate,channels,bits_per_sample,nb_frames \
        -of compact "$f"
    ffprobe -v error -show_entries packet=stream_index,pts_time,dts_time,duration_time,size,pos,flags -of compact "$f"
done
