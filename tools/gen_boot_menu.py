#!/usr/bin/env python3
"""
NeolyxOS - boot menu asset builder

Renders the pictures and letters of the F2 boot menu
(kernel/src/video/boot_menu.c) into one C header:

    kernel/src/video/boot_menu_assets.h
        - our own artwork at 128 px: the NeolyxOS logo and the desktop's
          icons for the disk, Zepra and Settings
        - NXSans at two sizes, the pointer and the two power symbols, all as
          8-bit coverage, so that every edge is smooth

The kernel build never runs Python; the generated header is committed. Run
this again after changing the artwork, the font or the sizes.

Usage:  python3 tools/gen_boot_menu.py [--check]
        --check  rebuild in memory and fail if the committed header differs

Requires: Pillow with FreeType (pip install pillow).

Copyright (c) 2026 KetiveeAI
"""

import os
import sys

from PIL import Image, ImageChops, ImageDraw, ImageFilter, ImageFont

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gen_boot_splash import COVERAGE_GAMMA, FIRST_CH, LAST_CH, MIN_SPACE_EM, ROOT, fmt_array  # noqa: E402

OUT = os.path.join(ROOT, "kernel", "src", "video", "boot_menu_assets.h")
FONT = os.path.join(ROOT, "resources", "fonts", "NXSans", "NXSans-UI.ttf")
NXI = os.path.join(ROOT, "System", "Desktop", "Icons", "%s.nxi")
ICON = 128
ICONS = (("neolyx", os.path.join(ROOT, "icons", "neologo.png")), ("disk", NXI % "device-disk"),
         ("zepra", NXI % "app-browser"), ("options", NXI % "app-settings"))
FONTS = (15, 30)
SYMBOL = 40


def load(path):
    if path.endswith(".nxi"):
        with open(path, "rb") as f:
            data = f.read()
        side = int(((len(data) - 10) // 4) ** 0.5)
        if data[:4] != b"NXIB" or side * side * 4 + 10 != len(data):
            sys.exit("error: not an icon: " + path)
        im = Image.frombytes("RGBA", (side, side), data[10:])
    else:
        im = Image.open(path).convert("RGBA")
    im = im.crop(im.getchannel("A").getbbox())
    k = ICON / max(im.size)
    im = im.resize((round(im.width * k), round(im.height * k)), Image.LANCZOS)
    full = Image.new("RGBA", (ICON, ICON))
    full.paste(im, ((ICON - im.width) // 2, (ICON - im.height) // 2))
    return full


def icon(path):
    im = load(path)
    alpha = im.getchannel("A")
    # Invisible pixels carry any colour: give them one the picture has anyway
    rgb = Image.composite(im.convert("RGB"), Image.new("RGB", im.size, im.getpixel((ICON // 2, ICON // 2))[:3]),
                          alpha.point(lambda a: 255 if a else 0))
    q = rgb.quantize(colors=256, method=Image.MEDIANCUT, dither=Image.FLOYDSTEINBERG)
    p = q.getpalette()
    p += [0] * (768 - len(p))
    runs = []
    for a in alpha.tobytes():
        if runs and runs[-1] == a and runs[-2] < 255:
            runs[-2] += 1
        else:
            runs += [1, a]
    return [(p[i * 3] << 16) | (p[i * 3 + 1] << 8) | p[i * 3 + 2] for i in range(256)], q.tobytes(), runs


def font(px):
    f = ImageFont.truetype(FONT, px)
    glyphs, data = [], []
    for code in range(FIRST_CH, LAST_CH + 1):
        ch = chr(code)
        adv = max(f.getlength(ch), px * MIN_SPACE_EM if ch == " " else 0)
        x0, y0, x1, y1 = f.getbbox(ch)
        w, h = max(x1 - x0, 0), max(y1 - y0, 0)
        glyphs.append((len(data), w, h, x0, y0, round(adv * 64)))
        if w and h:
            im = Image.new("L", (w, h), 0)
            ImageDraw.Draw(im).text((-x0, -y0), ch, font=f, fill=255)
            data += [round(255 * (v / 255) ** COVERAGE_GAMMA) for v in im.tobytes()]
    return sum(f.getmetrics()), glyphs, data


def symbol(kind):
    k = 8
    n = SYMBOL * k
    im = Image.new("L", (n, n), 0)
    d = ImageDraw.Draw(im)
    r, t = 11.5 * k, round(2.6 * k)
    box = [n / 2 - r, n / 2 - r, n / 2 + r, n / 2 + r]
    if kind == "power":
        d.arc(box, -55, 235, fill=255, width=t)
        d.rounded_rectangle([n / 2 - t / 2, n / 2 - r - 2 * k, n / 2 + t / 2, n / 2 - k], t / 2, fill=255)
    else:
        d.arc(box, -20, 290, fill=255, width=t)
        x, y, a = n / 2 + 0.36 * r, n / 2 - 0.89 * r, 5.2 * k     # the open end, pointing on along the circle
        d.polygon([(x - 0.35 * a, y - a), (x + 1.25 * a, y + 0.35 * a), (x - 0.75 * a, y + 0.9 * a)], fill=255)
    return im.resize((SYMBOL, SYMBOL), Image.LANCZOS).tobytes()


def pointer(scale):
    """White arrow, dark edge; (grey, coverage) pairs"""
    k = 8
    w, h = 18 * scale, 26 * scale
    big = (w * k, h * k)
    shape = [(1.5, 1.5), (1.5, 18.6), (5.6, 14.9), (8.3, 21.4), (11.2, 20.2), (8.5, 13.9), (14.0, 13.9)]
    fill = Image.new("L", big, 0)
    ImageDraw.Draw(fill).polygon([(x * scale * k, y * scale * k) for x, y in shape], fill=255)
    edge = fill.filter(ImageFilter.GaussianBlur(0.8 * scale * k)).point(lambda v: 255 if v > 24 else 0)
    cover = ImageChops.lighter(edge, fill).resize((w, h), Image.LANCZOS).tobytes()
    white = fill.resize((w, h), Image.LANCZOS).tobytes()
    out = []
    for a, c in zip(cover, white):
        out += [min(255, round(c * 255 / a)) if a else 0, a]
    return w, h, out


def array(out, ctype, name, values, form="{}"):
    out.append("static const %s %s[%d] = {" % (ctype, name, len(values)))
    out.append(fmt_array(values, 32 if form == "{}" else 12, form))
    out.append("};")


def render():
    out = ["/*", " * NeolyxOS Kernel - Boot menu assets", " *",
           " * GENERATED by tools/gen_boot_menu.py - do not edit by hand.",
           " * Sources: icons/neologo.png, System/Desktop/Icons (device-disk, app-browser,",
           " * app-settings), resources/fonts/NXSans/NXSans-UI.ttf", " *",
           " * Copyright (c) 2026 KetiveeAI", " */", "",
           "#ifndef NEOLYXOS_BOOT_MENU_ASSETS_H", "#define NEOLYXOS_BOOT_MENU_ASSETS_H", "",
           "#include <stdint.h>", "",
           "#define BMA_ICON %d" % ICON, "#define BMA_SYMBOL %d" % SYMBOL,
           "#define BMA_FIRST %d" % FIRST_CH, "#define BMA_LAST %d" % LAST_CH, "",
           "typedef struct { uint32_t offset; uint8_t w, h; int8_t x, y; uint16_t adv64; } bma_glyph_t;",
           "typedef struct { int px, line; const bma_glyph_t *glyphs; const uint8_t *data; uint32_t size; } bma_font_t;",
           "/* Colours, one index a pixel, and the opacity as (count, value) pairs */",
           "typedef struct { const uint32_t *palette; const uint8_t *pixels; const uint8_t *runs; uint32_t run_bytes; } bma_icon_t;",
           ""]
    for name, path in ICONS:
        pal, pixels, runs = icon(path)
        array(out, "uint32_t", "bma_%s_palette" % name, pal, "0x{:06X}")
        array(out, "uint8_t", "bma_%s_pixels" % name, list(pixels))
        array(out, "uint8_t", "bma_%s_runs" % name, runs)
        out.append("static const bma_icon_t bma_%s = { bma_%s_palette, bma_%s_pixels, bma_%s_runs, sizeof(bma_%s_runs) };"
                   % ((name,) * 5))
        out.append("")
    for px in FONTS:
        line, glyphs, data = font(px)
        out.append("static const bma_glyph_t bma_font%d_glyphs[BMA_LAST - BMA_FIRST + 1] = {" % px)
        out += ["    {%d, %d, %d, %d, %d, %d}," % g for g in glyphs]
        out.append("};")
        array(out, "uint8_t", "bma_font%d_data" % px, data)
        out.append("static const bma_font_t bma_font%d = { %d, %d, bma_font%d_glyphs, bma_font%d_data, sizeof(bma_font%d_data) };"
                   % (px, px, line, px, px, px))
        out.append("")
    for name in ("power", "restart"):
        array(out, "uint8_t", "bma_" + name, list(symbol(name)))
    out.append("")
    out.append("/* Pointer: (grey, coverage) pairs, for 1x and 2x screens */")
    for s in (1, 2):
        w, h, data = pointer(s)
        out.append("#define BMA_POINTER%d_W %d" % (s, w))
        out.append("#define BMA_POINTER%d_H %d" % (s, h))
        array(out, "uint8_t", "bma_pointer%d" % s, data)
    out += ["", "#endif /* NEOLYXOS_BOOT_MENU_ASSETS_H */", ""]
    return "\n".join(out)


def main():
    text = render()
    if "--check" in sys.argv[1:]:
        try:
            with open(OUT, encoding="utf-8") as f:
                same = f.read() == text
        except OSError as e:
            sys.exit("error: cannot read %s: %s" % (OUT, e))
        if not same:
            sys.exit("error: %s is out of date; run tools/gen_boot_menu.py" % OUT)
        print("boot menu assets up to date")
        return 0
    with open(OUT, "w", encoding="utf-8") as f:
        f.write(text)
    print("wrote %s, %d KB" % (os.path.relpath(OUT, ROOT), len(text) // 1024))
    return 0


if __name__ == "__main__":
    sys.exit(main())
