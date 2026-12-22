#!/bin/bash
#
# Compares the NXAudio MP3 decoder with ffmpeg's float decoder (mp3float)
# over 108 encodings: 9 sample rates x mono/stereo x CBR low, CBR high,
# VBR q0, VBR q5, ABR and (stereo) joint stereo off / on. Three seconds
# each: a sweep, a tone that switches on and off, and noise.
#
# Not part of the host test run: it needs ffmpeg with libmp3lame. Run it
# from the repository root after changing nxaudio/src/codecs/mp3.c:
#
#   tests/host/data/nxaudio/mp3_matrix.sh
#
# Every line must say PASS (same length, RMS difference below -110 dBFS,
# largest difference below 2e-5). Last full run: 108 of 108, RMS between
# -122.0 and -132.8 dBFS, largest difference 7.9e-6.
#
# Copyright (c) 2025-2026 KetiveeAI
# SPDX-License-Identifier: MIT

set -u
cd "$(dirname "$0")/../../../.."
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
gcc -std=c11 -O2 -Inxaudio/include -Inxaudio/src tests/host/nxaudio_mp3_test.c \
    nxaudio/src/core/[a-z]*.c nxaudio/src/codecs/[a-z]*.c nxaudio/src/dsp/[a-z]*.c nxaudio/src/out/[a-z]*.c \
    -lm -o "$TMP/cmp" || exit 1

SRC1="aevalsrc=0.4*sin(2*PI*(200+900*t)*t)+0.2*sin(2*PI*3100*t)*(mod(floor(t*8)\,2))+0.1*random(0):d=3"
SRC2="aevalsrc=0.4*sin(2*PI*(200+900*t)*t)+0.1*random(0)|0.3*sin(2*PI*(3000-700*t)*t)*(mod(floor(t*6)\,2))+0.1*random(1):d=3"
pass=0; fail=0
for rate in 44100 48000 32000 22050 24000 16000 11025 12000 8000; do
    for ch in 1 2; do
        for mode in cbr_lo cbr_hi vbr0 vbr5 abr js0 js1; do
            lo=64k; hi=320k
            [ $rate -le 24000 ] && lo=32k && hi=160k
            [ $rate -le 12000 ] && lo=16k && hi=64k
            case $mode in
                cbr_lo) opts="-b:a $lo";;
                cbr_hi) opts="-b:a $hi";;
                vbr0)   opts="-q:a 0";;
                vbr5)   opts="-q:a 5";;
                abr)    opts="-b:a $lo -abr 1";;
                js0)    opts="-b:a $lo -joint_stereo 0";;
                js1)    opts="-b:a $lo -joint_stereo 1";;
            esac
            if [ $ch = 1 ]; then
                case $mode in js0|js1) continue;; esac
                src="$SRC1"
            else
                src="$SRC2"
            fi
            f="$TMP/m_${rate}_${ch}_${mode}.mp3"
            # shellcheck disable=SC2086
            ffmpeg -v error -y -f lavfi -i "$src" -ar $rate -ac $ch -c:a libmp3lame $opts "$f" || { echo "encode failed: $f"; fail=$((fail + 1)); continue; }
            ffmpeg -v error -y -c:a mp3float -i "$f" -f f32le "$TMP/ref.f32"
            out="$("$TMP/cmp" "$f" "$TMP/ref.f32")"
            if echo "$out" | grep -q "RESULT: PASS"; then pass=$((pass + 1)); else fail=$((fail + 1)); fi
            echo "$out" | head -1 | sed "s|$TMP/||"
        done
    done
done
echo "mp3_matrix: $pass passed, $fail failed"
[ $fail -eq 0 ]
