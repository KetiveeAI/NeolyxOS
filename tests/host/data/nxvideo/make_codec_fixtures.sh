#!/bin/sh
# Regenerates the codec_* fixtures used by tests/host/nxvideo_codec_test.c.
#
# JPEG pictures are made with Python PIL (libjpeg) from a deterministic test
# pattern; the reference decodes (*.ref, planar Y then U then V, visible
# size only) are made with ffmpeg's own JPEG decoder:
#
#   ffmpeg -v error -y -i codec_X.jpg -f rawvideo -pix_fmt yuvj420p codec_X.ref   (4:2:0)
#   ffmpeg -v error -y -i codec_X.jpg -f rawvideo -pix_fmt yuvj422p codec_X.ref   (4:2:2)
#   ffmpeg -v error -y -i codec_X.jpg -f rawvideo -pix_fmt yuvj444p codec_X.ref   (4:4:4)
#   ffmpeg -v error -y -i codec_X.jpg -f rawvideo -pix_fmt gray     codec_X.ref   (grayscale)
#
# Each pix_fmt is the picture's native layout, so ffmpeg does no conversion.
#
# Files:
#   codec_420.jpg    64x48 4:2:0, quality 90
#   codec_422.jpg    64x48 4:2:2, quality 85
#   codec_444.jpg    64x48 4:4:4, quality 95
#   codec_odd.jpg    37x23 4:2:0 (sizes that are not whole MCUs)
#   codec_gray.jpg   40x30 one component
#   codec_rst.jpg    64x48 4:2:0 with a restart interval of 3 MCUs
#   codec_nodht.jpg  codec_420.jpg with every DHT segment removed (Motion JPEG
#                    style: the decoder must use the T.81 Annex K tables;
#                    libjpeg wrote exactly those tables since optimize=False)
#   codec_ff422.jpg  48x40 4:2:2 written by ffmpeg (Y 2x2, Cb/Cr 1x2 sampling)
#   codec_ff444.jpg  48x40 4:4:4 written by ffmpeg (Y 1x2, Cb/Cr 1x2 sampling):
#     ffmpeg -v error -y -f lavfi -i testsrc=size=48x40:rate=1 -frames:v 1 \
#            -c:v mjpeg -q:v 2 -pix_fmt yuvj422p codec_ff422.jpg   (yuvj444p for ff444)
#   codec_progressive.jpg  progressive (SOF2): must be refused as unsupported
#
# Run from the repository root:  sh tests/host/data/nxvideo/make_codec_fixtures.sh
set -eu
cd "$(dirname "$0")"

python3 -I - <<'EOF'
import random
from PIL import Image

def pattern(w, h, seed):
    rnd = random.Random(seed)
    im = Image.new("RGB", (w, h))
    px = im.load()
    for y in range(h):
        for x in range(w):
            r = (x * 255) // max(1, w - 1)
            g = (y * 255) // max(1, h - 1)
            b = 255 if ((x // 6) + (y // 6)) % 2 else 0       # hard edges
            if x > w // 2 and y > h // 2:                       # a noisy corner
                r = rnd.randrange(256); g = rnd.randrange(256); b = rnd.randrange(256)
            px[x, y] = (r, g, b)
    return im

def strip_dht(data):
    out = bytearray(data[:2]); i = 2
    while i < len(data):
        assert data[i] == 0xFF
        m = data[i + 1]
        if m == 0xDA:                      # rest is scan data + EOI
            out += data[i:]; break
        ln = (data[i + 2] << 8) | data[i + 3]
        if m != 0xC4:
            out += data[i:i + 2 + ln]
        i += 2 + ln
    return bytes(out)

pattern(64, 48, 1).save("codec_420.jpg", quality=90, subsampling=2, optimize=False)
pattern(64, 48, 2).save("codec_422.jpg", quality=85, subsampling=1, optimize=False)
pattern(64, 48, 3).save("codec_444.jpg", quality=95, subsampling=0, optimize=False)
pattern(37, 23, 4).save("codec_odd.jpg", quality=90, subsampling=2, optimize=False)
pattern(40, 30, 5).convert("L").save("codec_gray.jpg", quality=90, optimize=False)
pattern(64, 48, 6).save("codec_rst.jpg", quality=90, subsampling=2, optimize=False,
                        restart_marker_blocks=3)
pattern(64, 48, 7).save("codec_progressive.jpg", quality=90, progressive=True)
with open("codec_420.jpg", "rb") as f:
    nodht = strip_dht(f.read())
assert b"\xff\xc4" not in nodht[:nodht.index(b"\xff\xda")]
with open("codec_nodht.jpg", "wb") as f:
    f.write(nodht)
EOF

for s in 422 444; do
    ffmpeg -v error -y -f lavfi -i testsrc=size=48x40:rate=1 -frames:v 1 \
           -c:v mjpeg -q:v 2 -pix_fmt yuvj${s}p codec_ff${s}.jpg
done

ref() { ffmpeg -v error -y -i "$1.jpg" -f rawvideo -pix_fmt "$2" "$1.ref"; }
ref codec_420 yuvj420p
ref codec_422 yuvj422p
ref codec_444 yuvj444p
ref codec_odd yuvj420p
ref codec_gray gray
ref codec_rst yuvj420p
ref codec_nodht yuvj420p
ref codec_ff422 yuvj422p
ref codec_ff444 yuvj444p
