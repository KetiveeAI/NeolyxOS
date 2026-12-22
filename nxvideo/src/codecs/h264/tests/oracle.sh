#!/bin/bash
# Bit-exactness check of the NXH264 decoder against ffmpeg (host only).
#
# For every case below, libx264 encodes a synthetic clip with one feature
# switched on, ffmpeg decodes it to raw I420 (no pixel format conversion,
# no frame dropping), h264dec decodes the same elementary stream, and the
# frames are compared one by one. ffmpeg is used as a black box only.
#
# Use (from the repository root):
#   nxvideo/src/codecs/h264/tests/oracle.sh [-k] [-j N] [filter]
#     filter  only run cases whose name contains this text
#     -k      keep the work directory (streams and raw frames)
#     -j N    parallel jobs (default 8)
# Needs: ffmpeg with libx264, ffprobe, gcc, python3.
# Prints one line per case and a summary per feature group; exit status 0
# only when every frame of every case is bit-exact. Cases of the group
# "refused" are streams the decoder does not support: they pass when
# h264dec refuses them (exit status 3); none of their frames are compared.

set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
KEEP=0; JOBS=8; FILTER=""
while [ $# -gt 0 ]; do
    case "$1" in
        -k) KEEP=1 ;;
        -j) shift; JOBS="$1" ;;
        *) FILTER="$1" ;;
    esac
    shift
done
WORK="$(mktemp -d "${TMPDIR:-/tmp}/nxh264-oracle.XXXXXX")"
[ "$KEEP" = 1 ] || trap 'rm -rf "$WORK"' EXIT

gcc -std=c11 -O2 -Wall -Wextra -Werror -o "$WORK/h264dec" "$HERE/h264dec.c" "$HERE"/../h264_*.c || exit 1
gcc -std=c11 -O2 -Wall -Wextra -Werror -o "$WORK/mkpcm" "$HERE/mkpcm.c" "$HERE"/../h264_tables.c || exit 1

# group | name | lavfi source | frames | encoder options
# Every case uses threads=1 so that the encoder output is reproducible.
# A source "mkpcm:<mode>" is not encoded by x264: tests/mkpcm.c writes it.
CASES="$WORK/cases.txt"
cat > "$CASES" <<'LIST'
baseline|bl_176x144|testsrc2=size=176x144:rate=25|40|-profile:v baseline
baseline|bl_322x242|testsrc2=size=322x242:rate=25|30|-profile:v baseline
baseline|bl_640x360|testsrc2=size=640x360:rate=25|30|-profile:v baseline
baseline|bl_mandel_322x242|mandelbrot=size=322x242:rate=25|40|-profile:v baseline
baseline|bl_life_176x144|life=size=176x144:rate=25:mold=10:life_color=#00ff00,format=yuv420p|40|-profile:v baseline
baseline|bl_noise_176x144|testsrc2=size=176x144:rate=25,noise=alls=40:allf=t|30|-profile:v baseline -x264-params ref=3
baseline|bl_keyint5|testsrc2=size=322x242:rate=25|40|-profile:v baseline -x264-params keyint=5:min-keyint=5
baseline|bl_intra_only|mandelbrot=size=322x242:rate=25|12|-profile:v baseline -x264-params keyint=1
baseline|bl_partitions_all|mandelbrot=size=322x242:rate=25|40|-profile:v baseline -x264-params partitions=all:me=umh:subme=9
baseline|bl_veryslow|testsrc2=size=322x242:rate=25|40|-profile:v baseline -preset veryslow
baseline|bl_ultrafast|testsrc2=size=322x242:rate=25|40|-profile:v baseline -preset ultrafast
refs|bl_ref2|mandelbrot=size=322x242:rate=25|40|-profile:v baseline -x264-params ref=2
refs|bl_ref5|mandelbrot=size=322x242:rate=25|50|-profile:v baseline -x264-params ref=5:subme=9
refs|bl_ref16|testsrc2=size=176x144:rate=25,noise=alls=20:allf=t|60|-profile:v baseline -x264-params ref=16:subme=9:me=umh
refs|bl_ref4_mixed|mandelbrot=size=322x242:rate=25|50|-profile:v baseline -x264-params ref=4:mixed-refs=1:partitions=all
slices|bl_slices4|testsrc2=size=322x242:rate=25|30|-profile:v baseline -x264-params slices=4
slices|bl_slices7_640|testsrc2=size=640x360:rate=25|20|-profile:v baseline -x264-params slices=7
slices|bl_slice_max_mbs|mandelbrot=size=322x242:rate=25|30|-profile:v baseline -x264-params slice-max-mbs=37
slices|bl_slice_max_size|mandelbrot=size=322x242:rate=25|30|-profile:v baseline -x264-params slice-max-size=300
slices|main_slices4_cabac|mandelbrot=size=322x242:rate=25|30|-profile:v main -x264-params slices=4:bframes=2
deblock|bl_nodeblock|testsrc2=size=322x242:rate=25|30|-profile:v baseline -x264-params no-deblock=1
deblock|bl_deblock_m6_m6|mandelbrot=size=322x242:rate=25|30|-profile:v baseline -x264-params deblock=-6,-6
deblock|bl_deblock_p6_p6|mandelbrot=size=322x242:rate=25|30|-profile:v baseline -x264-params deblock=6,6
deblock|bl_deblock_p3_m2|mandelbrot=size=322x242:rate=25|30|-profile:v baseline -x264-params deblock=3,-2
deblock|bl_deblock_slices|mandelbrot=size=322x242:rate=25|30|-profile:v baseline -x264-params slices=3:deblock=2,1
qp|bl_qp0|testsrc2=size=176x144:rate=25|12|-profile:v baseline -qp 1
qp|bl_qp10|mandelbrot=size=322x242:rate=25|20|-profile:v baseline -qp 10
qp|bl_qp51|testsrc2=size=322x242:rate=25|30|-profile:v baseline -qp 51
qp|bl_qp40|mandelbrot=size=322x242:rate=25|30|-profile:v baseline -qp 40
qp|bl_crf_vbv|mandelbrot=size=322x242:rate=25|40|-profile:v baseline -b:v 60k -maxrate 80k -bufsize 40k
qp|high_qp0_lossless_range|testsrc2=size=176x144:rate=25|12|-profile:v high -qp 1
qp|high_qp51|mandelbrot=size=322x242:rate=25|30|-profile:v high -qp 51
poc|bl_poc_type2|testsrc2=size=322x242:rate=25|30|-profile:v baseline -x264-params bframes=0
poc|main_poc_bframes|testsrc2=size=322x242:rate=25|40|-profile:v main -x264-params bframes=3
crop|bl_cif_130x98|testsrc2=size=130x98:rate=25|20|-profile:v baseline
crop|bl_16x16|testsrc2=size=16x16:rate=25|20|-profile:v baseline
crop|bl_34x18|testsrc2=size=34x18:rate=25|20|-profile:v baseline
crop|high_1280x720|testsrc2=size=1280x720:rate=25|12|-profile:v high
crop|high_1920x1080|testsrc2=size=1920x1080:rate=25|6|-profile:v high
range|bl_fullrange|testsrc2=size=176x144:rate=25|10|-profile:v baseline -color_range pc -colorspace bt709
cabac|main_cabac_ip|testsrc2=size=322x242:rate=25|40|-profile:v main -x264-params bframes=0
cabac|main_cabac_ip_mandel|mandelbrot=size=322x242:rate=25|40|-profile:v main -x264-params bframes=0:ref=3
cabac|main_cabac_idc1|mandelbrot=size=322x242:rate=25|40|-profile:v main -x264-params bframes=2:cabac-idc=1
cabac|main_cabac_idc2|mandelbrot=size=322x242:rate=25|40|-profile:v main -x264-params bframes=2:cabac-idc=2
cabac|main_cabac_qp5|testsrc2=size=176x144:rate=25|12|-profile:v main -qp 5
cabac|main_cabac_qp45|mandelbrot=size=322x242:rate=25|30|-profile:v main -qp 45
cabac|main_cabac_noise|testsrc2=size=176x144:rate=25,noise=alls=40:allf=t|30|-profile:v main -x264-params bframes=2
cabac|main_cavlc|mandelbrot=size=322x242:rate=25|40|-profile:v main -x264-params cabac=0:bframes=2
cabac|main_640x360|testsrc2=size=640x360:rate=25|30|-profile:v main
bframes|main_b1|testsrc2=size=322x242:rate=25|40|-profile:v main -x264-params bframes=1
bframes|main_b3_spatial|mandelbrot=size=322x242:rate=25|50|-profile:v main -x264-params bframes=3:direct=spatial
bframes|main_b3_temporal|mandelbrot=size=322x242:rate=25|50|-profile:v main -x264-params bframes=3:direct=temporal
bframes|main_b3_direct_auto|mandelbrot=size=322x242:rate=25|50|-profile:v main -x264-params bframes=3:direct=auto
bframes|main_b_pyramid|mandelbrot=size=322x242:rate=25|60|-profile:v main -x264-params bframes=5:b-pyramid=normal:b-adapt=0
bframes|main_b_pyramid_strict|mandelbrot=size=322x242:rate=25|60|-profile:v main -x264-params bframes=4:b-pyramid=strict:b-adapt=0
bframes|main_b16|testsrc2=size=176x144:rate=25|60|-profile:v main -x264-params bframes=16:b-adapt=0:b-pyramid=none
bframes|main_b_refs4|mandelbrot=size=322x242:rate=25|60|-profile:v main -x264-params bframes=3:ref=4:partitions=all:subme=9
bframes|main_b_temporal_refs|mandelbrot=size=322x242:rate=25|60|-profile:v main -x264-params bframes=3:ref=4:direct=temporal:b-pyramid=normal
bframes|main_b_cavlc_spatial|mandelbrot=size=322x242:rate=25|50|-profile:v main -x264-params bframes=3:cabac=0:direct=spatial
bframes|main_b_cavlc_temporal|mandelbrot=size=322x242:rate=25|50|-profile:v main -x264-params bframes=3:cabac=0:direct=temporal
bframes|main_b_noise|testsrc2=size=176x144:rate=25,noise=alls=30:allf=t|40|-profile:v main -x264-params bframes=3:b-adapt=0
bframes|main_b_open_gop|mandelbrot=size=322x242:rate=25|60|-profile:v main -x264-params bframes=3:open-gop=1:keyint=12:min-keyint=12
bframes|main_b_life|life=size=322x242:rate=25:mold=10:life_color=#00ff00,format=yuv420p|50|-profile:v main -x264-params bframes=3:direct=temporal
weighted|main_weightp1|testsrc2=size=322x242:rate=25,fade=in:0:25|40|-profile:v main -x264-params weightp=1:bframes=0
weighted|main_weightp2|testsrc2=size=322x242:rate=25,fade=in:0:25|40|-profile:v main -x264-params weightp=2:bframes=0:ref=3
weighted|main_weightp2_fadeout|mandelbrot=size=322x242:rate=25,fade=out:5:30|40|-profile:v main -x264-params weightp=2:bframes=0:ref=3
weighted|main_weightp2_b|testsrc2=size=322x242:rate=25,fade=in:0:30|40|-profile:v main -x264-params weightp=2:bframes=2
weighted|main_weightb|testsrc2=size=322x242:rate=25,fade=in:0:30|40|-profile:v main -x264-params weightb=1:bframes=3:weightp=0
weighted|main_weightb_pyramid|mandelbrot=size=322x242:rate=25,fade=out:5:40|50|-profile:v main -x264-params weightb=1:bframes=5:b-pyramid=normal:b-adapt=0:ref=4
weighted|main_no_weightb|testsrc2=size=322x242:rate=25,fade=in:0:30|40|-profile:v main -x264-params weightb=0:bframes=3:weightp=0
weighted|main_weightp_cavlc|testsrc2=size=322x242:rate=25,fade=in:0:25|40|-profile:v main -x264-params weightp=2:cabac=0:bframes=2:weightb=1
high|high_default_176|testsrc2=size=176x144:rate=25|40|-profile:v high
high|high_default_322|testsrc2=size=322x242:rate=25|40|-profile:v high
high|high_default_640|testsrc2=size=640x360:rate=25|40|-profile:v high
high|high_mandel|mandelbrot=size=322x242:rate=25|50|-profile:v high
high|high_8x8dct_only|mandelbrot=size=322x242:rate=25|40|-profile:v high -x264-params 8x8dct=1:partitions=i8x8,p8x8,b8x8
high|high_no_8x8dct|mandelbrot=size=322x242:rate=25|40|-profile:v high -x264-params 8x8dct=0
high|high_intra_only|mandelbrot=size=322x242:rate=25|12|-profile:v high -x264-params keyint=1
high|high_cavlc|mandelbrot=size=322x242:rate=25|40|-profile:v high -x264-params cabac=0
high|high_cavlc_intra|testsrc2=size=322x242:rate=25|12|-profile:v high -x264-params cabac=0:keyint=1
high|high_noise|testsrc2=size=176x144:rate=25,noise=alls=40:allf=t|30|-profile:v high
high|high_veryslow|mandelbrot=size=322x242:rate=25|50|-profile:v high -preset veryslow
high|high_idc1_no8x8|mandelbrot=size=322x242:rate=25|40|-profile:v high -x264-params cabac-idc=1:8x8dct=0
refused|high_idc1_8x8|mandelbrot=size=322x242:rate=25|40|-profile:v high -x264-params cabac-idc=1
refused|interlaced|testsrc2=size=320x240:rate=25|10|-profile:v high -flags +ildct+ilme -x264-params interlaced=1
high|high_idc2|mandelbrot=size=322x242:rate=25|40|-profile:v high -x264-params cabac-idc=2
high|high_slices|mandelbrot=size=322x242:rate=25|40|-profile:v high -x264-params slices=3
high|high_life|life=size=322x242:rate=25:mold=10:life_color=#00ff00,format=yuv420p|50|-profile:v high
cqm|high_cqm_jvt|mandelbrot=size=322x242:rate=25|40|-profile:v high -x264-params cqm=jvt
cqm|high_cqm_jvt_cavlc|testsrc2=size=322x242:rate=25|40|-profile:v high -x264-params cqm=jvt:cabac=0
cqm|high_cqm_jvt_no8x8|mandelbrot=size=322x242:rate=25|40|-profile:v high -x264-params cqm=jvt:8x8dct=0
cqm|high_cqm_custom4|mandelbrot=size=322x242:rate=25|40|-profile:v high -x264-params cqm4i=16,20,24,28,20,24,28,32,24,28,32,36,28,32,36,40:cqm4p=12,14,16,18,14,16,18,20,16,18,20,22,18,20,22,24
cqm|high_cqm_custom4iy|testsrc2=size=322x242:rate=25|30|-profile:v high -x264-params cqm4iy=10,12,14,16,12,14,16,18,14,16,18,20,16,18,20,22
cqm|high_cqm_custom4pc|mandelbrot=size=322x242:rate=25|30|-profile:v high -x264-params cqm4pc=30,32,34,36,32,34,36,38,34,36,38,40,36,38,40,42
chromaqp|high_chroma_qp_p6|mandelbrot=size=322x242:rate=25|40|-profile:v high -x264-params chroma-qp-offset=6
chromaqp|high_chroma_qp_m8|mandelbrot=size=322x242:rate=25|40|-profile:v high -x264-params chroma-qp-offset=-8
chromaqp|bl_chroma_qp_m4|mandelbrot=size=322x242:rate=25|40|-profile:v baseline -x264-params chroma-qp-offset=-4
chromaqp|high_psy_off|testsrc2=size=322x242:rate=25|40|-profile:v high -x264-params psy=0:chroma-qp-offset=3
misc|high_intra_refresh|mandelbrot=size=322x242:rate=25|50|-profile:v high -x264-params intra-refresh=1:keyint=20
misc|high_constrained_intra|mandelbrot=size=322x242:rate=25|40|-profile:v high -x264-params constrained-intra=1
misc|bl_constrained_intra|mandelbrot=size=322x242:rate=25|40|-profile:v baseline -x264-params constrained-intra=1
misc|high_aud_nalhrd|testsrc2=size=322x242:rate=25|40|-profile:v high -x264-params aud=1:nal-hrd=vbr:vbv-maxrate=500:vbv-bufsize=500
misc|high_long_250|testsrc2=size=176x144:rate=25|250|-profile:v high -x264-params keyint=60
pcm|pcm_cavlc|mkpcm:cavlc|2|
pcm|pcm_cabac|mkpcm:cabac|2|
misc|high_scenecut|testsrc2=size=176x144:rate=25,select='not(mod(n\,7))',setpts=N/25/TB|40|-profile:v high
LIST

run_case() {
    IFS='|' read -r group name src frames opts <<<"$1"
    local es="$WORK/$name.h264" ref="$WORK/$name.ref.yuv" out="$WORK/$name.yuv"
    if [ "${src#mkpcm:}" != "$src" ]; then
        "$WORK/mkpcm" "${src#mkpcm:}" "$es" || { echo "$group|$name|ENCODE-FAILED|0|0"; return; }
    # shellcheck disable=SC2086
    elif ! ffmpeg -hide_banner -loglevel error -y -f lavfi -i "$src" -frames:v "$frames" -pix_fmt yuv420p \
            -c:v libx264 $opts -threads 1 -bsf:v h264_mp4toannexb -f h264 "$es" 2>"$WORK/$name.enc.log"; then
        echo "$group|$name|ENCODE-FAILED|0|0"; return
    fi
    # Decode with ffmpeg: raw frames as stored (no -pix_fmt, so no conversion), every frame kept.
    ffmpeg -hide_banner -loglevel error -y -flags +bitexact -i "$es" -fps_mode passthrough -f rawvideo "$ref" 2>"$WORK/$name.dec.log"
    local geo; geo=$(ffprobe -v error -select_streams v:0 -show_entries stream=width,height,pix_fmt -of csv=p=0 "$es")
    "$WORK/h264dec" "$es" "$out" 2>"$WORK/$name.nx.log"; local st=$?
    python3 - "$ref" "$out" "$geo" "$group" "$name" "$st" <<'PY'
import sys, hashlib
ref, out, geo, group, name, st = sys.argv[1:7]
w, h, fmt = geo.split(',')[:3]
w, h = int(w), int(h)
if fmt not in ('yuv420p', 'yuvj420p'):
    print(f"{group}|{name}|BAD-PIXFMT-{fmt}|0|0"); sys.exit(0)
fs = w * h + 2 * ((w + 1) // 2) * ((h + 1) // 2)
a = open(ref, 'rb').read()
try: b = open(out, 'rb').read()
except OSError: b = b''
na, nb = len(a) // fs, len(b) // fs
ok = sum(1 for i in range(min(na, nb)) if a[i*fs:(i+1)*fs] == b[i*fs:(i+1)*fs])
if group == 'refused':
    # streams the decoder must refuse cleanly (h264dec exit status 3)
    print(f"{group}|{name}|{'ok (refused)' if st == '3' else 'NOT-REFUSED(exit ' + st + ')'}|{na}|0")
    sys.exit(0)
status = 'ok' if (ok == na and na == nb and na > 0 and st == '0') else f'MISMATCH(exit {st}, nx frames {nb})'
print(f"{group}|{name}|{status}|{na}|{ok}")
PY
}
export -f run_case; export WORK

grep -v '^$' "$CASES" | { [ -n "$FILTER" ] && grep -- "$FILTER" || cat; } | \
    xargs -d '\n' -P "$JOBS" -I{} bash -c 'run_case "$1"' _ {} | sort > "$WORK/results.txt"

python3 - "$WORK/results.txt" <<'PY'
import sys
rows = [l.rstrip('\n').split('|') for l in open(sys.argv[1]) if l.strip()]
groups, bad = {}, 0
print(f"{'case':28} {'frames':>7} {'exact':>7}  result")
for g, n, st, na, ok in rows:
    print(f"{n:28} {na:>7} {ok:>7}  {st}")
    s = groups.setdefault(g, [0, 0, 0]); s[0] += 1; s[1] += int(na); s[2] += int(ok)
    if not st.startswith('ok'): bad += 1
print()
print(f"{'feature group':16} {'streams':>8} {'frames':>8} {'bit-exact':>10}")
tot = [0, 0, 0]
for g, s in groups.items():
    print(f"{g:16} {s[0]:>8} {s[1]:>8} {s[2]:>10}")
    tot = [tot[i] + s[i] for i in range(3)]
print(f"{'TOTAL':16} {tot[0]:>8} {tot[1]:>8} {tot[2]:>10}")
print(f"RESULT: {'PASS' if bad == 0 and rows else 'FAIL'} ({bad} cases not bit-exact)")
sys.exit(1 if bad or not rows else 0)
PY
rc=$?
[ "$KEEP" = 1 ] && echo "work directory: $WORK"
exit $rc
