#!/bin/bash
#
# Regenerates the NXAudio test fixtures in this directory and the checksums
# the host tests compare with. The fixtures and expected.txt are checked in,
# so the tests run without ffmpeg; this script is only needed to change them.
#
# Needs: ffmpeg (with libmp3lame and libshine), python3, md5sum.
#
#   tests/host/data/nxaudio/make_fixtures.sh
#
# ffmpeg is the reference here, never part of NXAudio:
#   - FLAC and PCM files: expected.txt holds the MD5 of ffmpeg's decode
#     (s16le / s24le for FLAC, f32le for WAV and AIFF).
#   - MP3 files: <name>.ref.flac is ffmpeg's float decode (mp3float), stored
#     as 16-bit or 24-bit FLAC. The MP3 test reads it with the FLAC decoder.
#
# Copyright (c) 2025-2026 KetiveeAI
# SPDX-License-Identifier: MIT

set -euo pipefail
cd "$(dirname "$0")"
FF="ffmpeg -v error -y -fflags +bitexact"
OUT="-map_metadata -1 -fflags +bitexact -flags:a +bitexact -metadata_header_padding 0"
rm -f ./*.flac ./*.mp3 ./*.wav ./*.aif ./*.aifc expected.txt
exp=expected.txt
echo "# file md5-of-reference-decode frames channels rate bits" > $exp

# Per-channel test signal: two tones that differ per channel and noise of
# about one step, so the files stay small.
sig() { # channels seconds [noise]
    local e="" c n=${3:-0.00003}
    for c in $(seq 0 $(($1 - 1))); do
        e="$e|0.35*sin(2*PI*(220+110*$c)*t)+0.25*sin(2*PI*(1000+300*$c)*t)+$n*random($c)"
    done
    echo "aevalsrc=${e#|}:d=$2"
}

flac() { # name channels rate fmt(s16|s32) seconds encoder-options...
    local name=$1 ch=$2 rate=$3 fmt=$4 dur=$5; shift 5
    local raw=s16le bits=16 noise=0.00003
    [ "$fmt" = s32 ] && raw=s24le && bits=24 && noise=0.0000002
    $FF -f lavfi -i "$(sig "$ch" "$dur" $noise)" -ar "$rate" -ac "$ch" -c:a flac -sample_fmt "$fmt" "$@" $OUT "$name.flac"
    $FF -i "$name.flac" -f $raw -c:a pcm_$raw /tmp/nxaudio_fixture.raw
    local bytes; bytes=$(stat -c %s /tmp/nxaudio_fixture.raw)
    echo "$name.flac $(md5sum < /tmp/nxaudio_fixture.raw | cut -d' ' -f1) $((bytes / (bits / 8) / ch)) $ch $rate $bits" >> $exp
}

flac f16_mono_8k_l0        1 8000  s16 0.25 -compression_level 0
flac f16_stereo_44k_l5     2 44100 s16 0.20 -compression_level 5
flac f16_stereo_44k_l12    2 44100 s16 0.04 -compression_level 12 -frame_size 256 -lpc_type cholesky -lpc_passes 3 -ch_mode mid_side
flac f16_stereo_32k_ls     2 32000 s16 0.05 -compression_level 5 -frame_size 1152 -ch_mode left_side
flac f16_stereo_32k_rs     2 32000 s16 0.05 -compression_level 5 -frame_size 576 -ch_mode right_side -max_partition_order 0
flac f24_stereo_48k_l8     2 48000 s32 0.10 -compression_level 8
flac f24_mono_96k_b16      1 96000 s32 0.02 -compression_level 5 -frame_size 16
flac f16_3ch_22k_fixed     3 22050 s16 0.05 -compression_level 2 -lpc_type fixed
flac f16_6ch_48k_l5        6 48000 s16 0.03 -compression_level 5
flac f24_8ch_44k_l2        8 44100 s32 0.02 -compression_level 2
flac f16_mono_8k_b16384    1 8000  s16 2.2  -compression_level 5 -frame_size 16384

# Full-scale noise cannot be predicted: verbatim subframes. Silence: constant.
$FF -f lavfi -i "aevalsrc=random(0)*2-1|random(1)*2-1:d=0.03" -ar 22050 -c:a flac -sample_fmt s16 $OUT f16_stereo_22k_noise.flac
$FF -f lavfi -i "anullsrc=r=44100:cl=stereo:d=0.2" -c:a flac -sample_fmt s16 $OUT f16_stereo_44k_silence.flac
for f in f16_stereo_22k_noise f16_stereo_44k_silence; do
    $FF -i $f.flac -f s16le /tmp/nxaudio_fixture.raw
    rate=22050; [ $f = f16_stereo_44k_silence ] && rate=44100
    echo "$f.flac $(md5sum < /tmp/nxaudio_fixture.raw | cut -d' ' -f1) $(($(stat -c %s /tmp/nxaudio_fixture.raw) / 4)) 2 $rate 16" >> $exp
done

# ---- PCM containers ----
pcm() { # file channels rate options...
    local name=$1 ch=$2 rate=$3; shift 3
    $FF -f lavfi -i "$(sig "$ch" 0.02)" -ar "$rate" -ac "$ch" "$@" $OUT "$name"
    $FF -i "$name" -f f32le /tmp/nxaudio_fixture.raw
    echo "$name $(md5sum < /tmp/nxaudio_fixture.raw | cut -d' ' -f1) $(($(stat -c %s /tmp/nxaudio_fixture.raw) / 4 / ch)) $ch $rate 0" >> $exp
}
pcm p_u8_mono.wav      1 8000  -c:a pcm_u8
pcm p_s16_stereo.wav   2 11025 -c:a pcm_s16le
pcm p_s24_stereo.wav   2 8000  -c:a pcm_s24le
pcm p_s32_mono.wav     1 8000  -c:a pcm_s32le
pcm p_f32_stereo.wav   2 8000  -c:a pcm_f32le
pcm p_f64_mono.wav     1 8000  -c:a pcm_f64le
pcm p_s16_6ch.wav      6 8000  -c:a pcm_s16le
pcm p_s8_mono.aif      1 8000  -c:a pcm_s8
pcm p_s16_stereo.aif   2 8000  -c:a pcm_s16be
pcm p_s24_mono.aif     1 8000  -c:a pcm_s24be
pcm p_s32_mono.aif     1 8000  -c:a pcm_s32be
pcm p_sowt_stereo.aifc 2 8000  -c:a pcm_s16le -f aiff
pcm p_fl32_mono.aifc   1 8000  -c:a pcm_f32be -f aiff
pcm p_fl64_mono.aifc   1 8000  -c:a pcm_f64be -f aiff

# ---- MP3 ----
# Tones that switch on and off (this makes the encoder use short blocks) and
# some noise.
msig() { # channels seconds
    if [ "$1" = 1 ]; then
        echo "aevalsrc=0.4*sin(2*PI*(200+900*t)*t)+0.25*sin(2*PI*3100*t)*mod(floor(t*40)\,2)+0.003*random(0):d=$2"
    else
        echo "aevalsrc=0.4*sin(2*PI*(200+900*t)*t)+0.003*random(0)|0.3*sin(2*PI*(3000-700*t)*t)*mod(floor(t*30)\,2)+0.003*random(1):d=$2"
    fi
}
ref() { # name bits [audio filter]
    local af="${3:-anull}"
    if [ "$2" = 24 ]; then
        $FF -c:a mp3float -i "$1.mp3" -af "$af" -c:a flac -sample_fmt s32 -bits_per_raw_sample 24 -compression_level 12 $OUT "$1.ref.flac"
    else
        $FF -c:a mp3float -i "$1.mp3" -af "$af" -c:a flac -sample_fmt s16 -compression_level 12 $OUT "$1.ref.flac"
    fi
}
mp3() { # name channels rate ref-bits seconds encoder-options...
    local name=$1 ch=$2 rate=$3 bits=$4 dur=$5; shift 5
    $FF -f lavfi -i "$(msig "$ch" "$dur")" -ar "$rate" -ac "$ch" -c:a libmp3lame "$@" $OUT "$name.mp3"
    ref "$name" "$bits"
}
mp3 m1_44k_joint_cbr128   2 44100 16 0.12 -b:a 128k -joint_stereo 1
mp3 m1_44k_mono_vbr5      1 44100 24 0.12 -q:a 5
mp3 m1_48k_stereo_vbr2    2 48000 16 0.12 -q:a 2 -joint_stereo 0
mp3 m1_32k_mono_cbr64     1 32000 16 0.12 -b:a 64k
mp3 m1_48k_joint_abr96    2 48000 16 0.12 -b:a 96k -abr 1
mp3 m2_22k_joint_cbr64    2 22050 16 0.20 -b:a 64k -joint_stereo 1
mp3 m2_24k_mono_cbr32     1 24000 16 0.20 -b:a 32k
mp3 m2_16k_stereo_vbr4    2 16000 24 0.20 -q:a 4 -joint_stereo 0
mp3 m25_11k_mono_cbr16    1 11025 16 0.30 -b:a 16k
mp3 m25_12k_joint_cbr32   2 12000 16 0.30 -b:a 32k -joint_stereo 1
mp3 m25_8k_mono_cbr16     1 8000  16 0.30 -b:a 16k
mp3 m25_8k_stereo_vbr6    2 8000  16 0.30 -q:a 6

# A longer file for seeking: 2 s, mono, 8 kHz (about 29 frames).
mp3 m25_8k_mono_long      1 8000  16 2.0 -b:a 8k

# No Xing/LAME frame (libshine writes none), and one with ID3v2 and ID3v1 tags.
$FF -f lavfi -i "$(msig 2 0.12)" -ar 44100 -ac 2 -c:a libshine -b:a 96k $OUT m1_44k_shine_notag.mp3
ref m1_44k_shine_notag 16
$FF -f lavfi -i "$(msig 1 0.12)" -ar 32000 -ac 1 -c:a libmp3lame -b:a 48k -id3v2_version 3 -write_id3v1 1 \
    -metadata title="NXAudio fixture" -metadata artist="make_fixtures.sh" -fflags +bitexact -flags:a +bitexact m1_32k_id3.mp3
# ffmpeg does not cut the encoder padding at the end of this file (it does
# for the others); the source had 3840 samples and that is what NXAudio
# returns, so the reference is cut there.
ref m1_32k_id3 16 atrim=end_sample=3840

# No encoder here writes intensity stereo or mixed blocks. mp3_setbits.py
# sets the intensity bit of every joint stereo frame, or the mixed block flag
# of every short-block granule, in a copy of a normal file. The result is a
# legal stream (it sounds wrong) that ffmpeg and NXAudio must decode alike.
python3 mp3_setbits.py m1_44k_joint_cbr128.mp3 m1_44k_intensity.mp3 intensity
ref m1_44k_intensity 16
python3 mp3_setbits.py m1_32k_mono_cbr64.mp3 m1_32k_mixed.mp3 mixed
python3 mp3_setbits.py m2_24k_mono_cbr32.mp3 m2_24k_mixed.mp3 mixed
# The changed granules are loud (the bits after the flag are read as other
# fields). The reference is stored at 1/8 of the level so that it does not
# clip; the test scales NXAudio's output the same way.
ref m1_32k_mixed 24 volume=0.125
ref m2_24k_mixed 24 volume=0.125

# Layer II: must be reported as unsupported.
$FF -f lavfi -i "$(msig 1 0.1)" -ar 32000 -ac 1 -c:a mp2 -b:a 32k $OUT -f mp2 layer2_unsupported.mp2
# Ogg Vorbis: must be reported as unsupported.
$FF -f lavfi -i "$(msig 1 0.1)" -ar 8000 -ac 1 -c:a libvorbis -q:a 0 $OUT vorbis_unsupported.ogg

rm -f /tmp/nxaudio_fixture.raw
echo "fixtures: $(ls | wc -l) files, $(du -cb ./* | tail -1 | cut -f1) bytes"
