/*
 * Host test for NXVideo colour conversion and scaling
 * (nxvideo/src/convert/convert.c): Y'CbCr -> BGRA against a floating-point
 * reference for BT.601/BT.709 in full and limited range, known colours,
 * packed and grey formats, odd sizes, stride padding (canary bytes), BGRA
 * scaling, convert + scale, letterbox rectangles and bad arguments.
 *
 * Frames are built by hand with malloc'd planes and buf == NULL (borrowed).
 *
 *   gcc -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -Inxvideo/include -Inxvideo/src tests/host/nxvideo_convert_test.c \
 *       nxvideo/src/convert/convert.c nxvideo/src/core/util.c nxvideo/src/core/init.c -lm
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include "nxvideo/nxvideo.h"

static int g_checks, g_failed;
#define CHECK(cond) do {                                                      \
        g_checks++;                                                           \
        if (!(cond)) { g_failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

/* Bulk checks count once per call site so a bad conversion prints one line,
 * not thousands. */
#define CHECK_QUIET(cond, ok) do { if (!(cond)) (ok) = 0; } while (0)

#define CANARY 0xA5
#define PAD    12      /* bytes of padding after each destination row */

/* ---- deterministic pseudo-random numbers ---- */
static uint32_t g_rng = 0x12345678u;
static uint32_t rnd(void) {
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5;
    return g_rng;
}

/* ---- floating-point reference ---- */

static int clamp255(double v) {
    long r = lround(v);
    return r < 0 ? 0 : (r > 255 ? 255 : (int)r);
}

static void coef(int bt709, double *kr, double *kb) {
    *kr = bt709 ? 0.2126 : 0.299;
    *kb = bt709 ? 0.0722 : 0.114;
}

/* Y'CbCr -> RGB, straight from the definitions. */
static void ref_yuv_to_rgb(int bt709, int full, int Y, int U, int V, int rgb[3]) {
    double kr, kb;
    coef(bt709, &kr, &kb);
    double kg = 1.0 - kr - kb;
    double y = full ? Y : (Y - 16) * 255.0 / 219.0;
    double cb = full ? (U - 128) : (U - 128) * 255.0 / 224.0;
    double cr = full ? (V - 128) : (V - 128) * 255.0 / 224.0;
    double r = y + 2.0 * (1.0 - kr) * cr;
    double b = y + 2.0 * (1.0 - kb) * cb;
    double g = (y - kr * r - kb * b) / kg;
    /* g from unclamped r and b, as the matrix defines it */
    rgb[0] = clamp255(r);
    rgb[1] = clamp255(g);
    rgb[2] = clamp255(b);
}

/* RGB -> Y'CbCr, used to make known colours. */
static void ref_rgb_to_yuv(int bt709, int full, int R, int G, int B, int yuv[3]) {
    double kr, kb;
    coef(bt709, &kr, &kb);
    double kg = 1.0 - kr - kb;
    double y = kr * R + kg * G + kb * B;
    double cb = (B - y) / (2.0 * (1.0 - kb));
    double cr = (R - y) / (2.0 * (1.0 - kr));
    if (full) {
        yuv[0] = clamp255(y);
        yuv[1] = clamp255(cb + 128);
        yuv[2] = clamp255(cr + 128);
    } else {
        yuv[0] = clamp255(16 + y * 219.0 / 255.0);
        yuv[1] = clamp255(128 + cb * 224.0 / 255.0);
        yuv[2] = clamp255(128 + cr * 224.0 / 255.0);
    }
}

static int near(int a, int b, int tol) { return abs(a - b) <= tol; }

/* ---- frames and destinations ---- */

typedef struct {
    nxvideo_frame_info_t f;
    uint8_t *planes[3];
} test_frame_t;

/* Allocate planes with extra junk-filled bytes at the end of every row
 * (linesize > needed), filled with random values. */
static int make_frame(test_frame_t *t, nxvideo_pixel_format_t fmt, int w, int h) {
    memset(t, 0, sizeof(*t));
    t->f.format = fmt;
    t->f.width = w;
    t->f.height = h;
    int np = 1, cw = w, ch = h, bpp = 1;
    switch (fmt) {
    case NXVIDEO_PIXEL_YUV420P: np = 3; cw = (w + 1) / 2; ch = (h + 1) / 2; break;
    case NXVIDEO_PIXEL_YUV422P: np = 3; cw = (w + 1) / 2; break;
    case NXVIDEO_PIXEL_YUV444P: np = 3; break;
    case NXVIDEO_PIXEL_RGB24: case NXVIDEO_PIXEL_BGR24: bpp = 3; break;
    case NXVIDEO_PIXEL_RGBA32: case NXVIDEO_PIXEL_BGRA32: bpp = 4; break;
    default: break;
    }
    for (int p = 0; p < np; p++) {
        int pw = (p == 0) ? w * bpp : cw;
        int ph = (p == 0) ? h : ch;
        int ls = pw + 7;
        size_t n = (size_t)ls * (size_t)ph;
        t->planes[p] = (uint8_t *)malloc(n);
        if (!t->planes[p]) return 0;
        for (size_t i = 0; i < n; i++) t->planes[p][i] = (uint8_t)rnd();
        t->f.data[p] = t->planes[p];
        t->f.linesize[p] = ls;
    }
    return 1;
}

static void free_frame(test_frame_t *t) {
    for (int p = 0; p < 3; p++) free(t->planes[p]);
}

/* Destination with PAD canary bytes after every row and after the end. */
static uint8_t *make_dst(int w, int h, int *stride) {
    *stride = w * 4 + PAD;
    size_t n = (size_t)*stride * (size_t)h + 64;
    uint8_t *d = (uint8_t *)malloc(n);
    if (d) memset(d, CANARY, n);
    return d;
}

static int canaries_ok(const uint8_t *d, int w, int h, int stride) {
    for (int y = 0; y < h; y++)
        for (int i = w * 4; i < stride; i++)
            if (d[(size_t)y * stride + i] != CANARY) return 0;
    for (int i = 0; i < 64; i++)
        if (d[(size_t)stride * h + i] != CANARY) return 0;
    return 1;
}

/* ---- Y'CbCr against the reference ---- */

static void test_yuv_reference(void) {
    static const nxvideo_pixel_format_t fmts[] = { NXVIDEO_PIXEL_YUV420P, NXVIDEO_PIXEL_YUV422P,
                                                   NXVIDEO_PIXEL_YUV444P };
    static const int sizes[][2] = { { 1, 1 }, { 3, 5 }, { 17, 9 }, { 2, 2 }, { 64, 33 } };
    for (unsigned fi = 0; fi < 3; fi++) {
        int hs = fmts[fi] == NXVIDEO_PIXEL_YUV444P ? 0 : 1;
        int vs = fmts[fi] == NXVIDEO_PIXEL_YUV420P ? 1 : 0;
        for (unsigned si = 0; si < sizeof(sizes) / sizeof(sizes[0]); si++) {
            for (int m = 1; m <= 2; m++) {
                for (int full = 0; full <= 1; full++) {
                    int w = sizes[si][0], h = sizes[si][1];
                    test_frame_t t;
                    CHECK(make_frame(&t, fmts[fi], w, h));
                    t.f.matrix = (uint8_t)m;
                    t.f.full_range = (uint8_t)full;
                    int stride;
                    uint8_t *d = make_dst(w, h, &stride);
                    CHECK(d != NULL);
                    if (!d) { free_frame(&t); continue; }
                    CHECK(nxvideo_convert_to_bgra(&t.f, d, stride) == NXVIDEO_SUCCESS);
                    int ok = 1;
                    for (int y = 0; y < h; y++) {
                        for (int x = 0; x < w; x++) {
                            int Y = t.f.data[0][y * t.f.linesize[0] + x];
                            int U = t.f.data[1][(y >> vs) * t.f.linesize[1] + (x >> hs)];
                            int V = t.f.data[2][(y >> vs) * t.f.linesize[2] + (x >> hs)];
                            int rgb[3];
                            ref_yuv_to_rgb(m == 2, full, Y, U, V, rgb);
                            const uint8_t *p = d + (size_t)y * stride + (size_t)x * 4;
                            CHECK_QUIET(near(p[2], rgb[0], 2) && near(p[1], rgb[1], 2) &&
                                        near(p[0], rgb[2], 2) && p[3] == 255, ok);
                        }
                    }
                    CHECK(ok);
                    CHECK(canaries_ok(d, w, h, stride));
                    free(d);
                    free_frame(&t);
                }
            }
        }
    }
}

/* Every Y, U, V corner and a coarse grid of the whole cube, one pixel each. */
static void test_yuv_cube(void) {
    for (int m = 1; m <= 2; m++) {
        for (int full = 0; full <= 1; full++) {
            int ok = 1;
            for (int Y = 0; Y <= 255; Y += 15) {
                for (int U = 0; U <= 255; U += 15) {
                    for (int V = 0; V <= 255; V += 15) {
                        uint8_t py = (uint8_t)Y, pu = (uint8_t)U, pv = (uint8_t)V, out[4];
                        nxvideo_frame_info_t f;
                        memset(&f, 0, sizeof(f));
                        f.format = NXVIDEO_PIXEL_YUV444P;
                        f.width = 1; f.height = 1;
                        f.data[0] = &py; f.data[1] = &pu; f.data[2] = &pv;
                        f.linesize[0] = f.linesize[1] = f.linesize[2] = 1;
                        f.matrix = (uint8_t)m; f.full_range = (uint8_t)full;
                        int rgb[3];
                        ref_yuv_to_rgb(m == 2, full, Y, U, V, rgb);
                        CHECK_QUIET(nxvideo_convert_to_bgra(&f, out, 4) == NXVIDEO_SUCCESS, ok);
                        CHECK_QUIET(near(out[2], rgb[0], 2) && near(out[1], rgb[1], 2) &&
                                    near(out[0], rgb[2], 2) && out[3] == 255, ok);
                    }
                }
            }
            CHECK(ok);
        }
    }
}

/* Convert one Y'CbCr pixel (4:4:4) and return BGRA in out. */
static nxvideo_error_t one_pixel(int matrix, int full, int height_hint, int Y, int U, int V, uint8_t out[4]) {
    /* A 1-wide frame of height_hint rows, all the same colour, so the
     * UNSPECIFIED matrix rule (height >= 720) can be exercised. */
    static uint8_t py[1024], pu[1024], pv[1024];
    static uint8_t dst[1024 * 4];
    if (height_hint < 1 || height_hint > 1024) return NXVIDEO_ERROR_INVALID;
    memset(py, Y, sizeof(py)); memset(pu, U, sizeof(pu)); memset(pv, V, sizeof(pv));
    nxvideo_frame_info_t f;
    memset(&f, 0, sizeof(f));
    f.format = NXVIDEO_PIXEL_YUV444P;
    f.width = 1; f.height = height_hint;
    f.data[0] = py; f.data[1] = pu; f.data[2] = pv;
    f.linesize[0] = f.linesize[1] = f.linesize[2] = 1;
    f.matrix = (uint8_t)matrix; f.full_range = (uint8_t)full;
    nxvideo_error_t e = nxvideo_convert_to_bgra(&f, dst, 4);
    memcpy(out, dst + (size_t)(height_hint - 1) * 4, 4);
    return e;
}

static void test_known_colours(void) {
    static const int colours[][3] = {
        { 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 }, { 255, 255, 255 }, { 0, 0, 0 },
        { 128, 128, 128 }, { 255, 255, 0 }, { 0, 255, 255 }, { 255, 0, 255 }, { 64, 32, 200 },
    };
    for (int m = 1; m <= 2; m++) {
        for (int full = 0; full <= 1; full++) {
            for (unsigned i = 0; i < sizeof(colours) / sizeof(colours[0]); i++) {
                int yuv[3];
                uint8_t o[4];
                ref_rgb_to_yuv(m == 2, full, colours[i][0], colours[i][1], colours[i][2], yuv);
                CHECK(one_pixel(m, full, 1, yuv[0], yuv[1], yuv[2], o) == NXVIDEO_SUCCESS);
                CHECK(near(o[2], colours[i][0], 2) && near(o[1], colours[i][1], 2) &&
                      near(o[0], colours[i][2], 2) && o[3] == 255);
            }
        }
    }

    uint8_t o[4];
    /* BT.601 full range: Y=76, U=85, V=255 is red */
    CHECK(one_pixel(NXVIDEO_MATRIX_BT601, 1, 1, 76, 85, 255, o) == NXVIDEO_SUCCESS);
    CHECK(o[2] >= 252 && o[1] <= 2 && o[0] <= 2);
    /* BT.601 limited range: 16/128/128 is black, 235/128/128 white, 126 grey */
    CHECK(one_pixel(NXVIDEO_MATRIX_BT601, 0, 1, 16, 128, 128, o) == NXVIDEO_SUCCESS);
    CHECK(o[0] == 0 && o[1] == 0 && o[2] == 0);
    CHECK(one_pixel(NXVIDEO_MATRIX_BT601, 0, 1, 235, 128, 128, o) == NXVIDEO_SUCCESS);
    CHECK(o[0] == 255 && o[1] == 255 && o[2] == 255);
    CHECK(one_pixel(NXVIDEO_MATRIX_BT709, 0, 1, 0, 128, 128, o) == NXVIDEO_SUCCESS);  /* below black clamps */
    CHECK(o[0] == 0 && o[1] == 0 && o[2] == 0);
    CHECK(one_pixel(NXVIDEO_MATRIX_BT709, 0, 1, 255, 128, 128, o) == NXVIDEO_SUCCESS); /* above white clamps */
    CHECK(o[0] == 255 && o[1] == 255 && o[2] == 255);
    /* full range: neutral chroma passes luma straight through */
    for (int Y = 0; Y < 256; Y += 17) {
        CHECK(one_pixel(NXVIDEO_MATRIX_BT709, 1, 1, Y, 128, 128, o) == NXVIDEO_SUCCESS);
        CHECK(o[0] == Y && o[1] == Y && o[2] == Y);
    }

    /* UNSPECIFIED: BT.601 below 720 rows, BT.709 from 720 rows */
    int yuv601[3], yuv709[3];
    ref_rgb_to_yuv(0, 0, 255, 0, 0, yuv601);
    ref_rgb_to_yuv(1, 0, 255, 0, 0, yuv709);
    CHECK(one_pixel(NXVIDEO_MATRIX_UNSPECIFIED, 0, 719, yuv601[0], yuv601[1], yuv601[2], o) == NXVIDEO_SUCCESS);
    CHECK(near(o[2], 255, 2) && near(o[1], 0, 2) && near(o[0], 0, 2));
    CHECK(one_pixel(NXVIDEO_MATRIX_UNSPECIFIED, 0, 720, yuv709[0], yuv709[1], yuv709[2], o) == NXVIDEO_SUCCESS);
    CHECK(near(o[2], 255, 2) && near(o[1], 0, 2) && near(o[0], 0, 2));
    /* and the BT.601 red really decodes differently with BT.709 */
    CHECK(one_pixel(NXVIDEO_MATRIX_UNSPECIFIED, 0, 720, yuv601[0], yuv601[1], yuv601[2], o) == NXVIDEO_SUCCESS);
    CHECK(!(near(o[1], 0, 2) && near(o[0], 0, 2)));
}

/* ---- packed and grey ---- */

static void test_packed_and_gray(void) {
    static const nxvideo_pixel_format_t fmts[] = { NXVIDEO_PIXEL_RGB24, NXVIDEO_PIXEL_BGR24,
                                                   NXVIDEO_PIXEL_RGBA32, NXVIDEO_PIXEL_BGRA32,
                                                   NXVIDEO_PIXEL_GRAY8 };
    static const int sizes[][2] = { { 1, 1 }, { 3, 5 }, { 17, 9 } };
    for (unsigned fi = 0; fi < 5; fi++) {
        for (unsigned si = 0; si < 3; si++) {
            for (int full = 0; full <= 1; full++) {
                int w = sizes[si][0], h = sizes[si][1];
                test_frame_t t;
                CHECK(make_frame(&t, fmts[fi], w, h));
                t.f.full_range = (uint8_t)full;
                int stride;
                uint8_t *d = make_dst(w, h, &stride);
                CHECK(d != NULL);
                if (!d) { free_frame(&t); continue; }
                CHECK(nxvideo_convert_to_bgra(&t.f, d, stride) == NXVIDEO_SUCCESS);
                int ok = 1;
                for (int y = 0; y < h; y++) {
                    for (int x = 0; x < w; x++) {
                        const uint8_t *s = t.f.data[0] + (size_t)y * t.f.linesize[0];
                        const uint8_t *p = d + (size_t)y * stride + (size_t)x * 4;
                        int r, g, b;
                        switch (fmts[fi]) {
                        case NXVIDEO_PIXEL_RGB24:  r = s[x*3];   g = s[x*3+1]; b = s[x*3+2]; break;
                        case NXVIDEO_PIXEL_BGR24:  b = s[x*3];   g = s[x*3+1]; r = s[x*3+2]; break;
                        case NXVIDEO_PIXEL_RGBA32: r = s[x*4];   g = s[x*4+1]; b = s[x*4+2]; break;
                        case NXVIDEO_PIXEL_BGRA32: b = s[x*4];   g = s[x*4+1]; r = s[x*4+2]; break;
                        default:
                            r = g = b = full ? s[x] : clamp255((s[x] - 16) * 255.0 / 219.0);
                            break;
                        }
                        int tol = (fmts[fi] == NXVIDEO_PIXEL_GRAY8 && !full) ? 1 : 0;
                        CHECK_QUIET(near(p[2], r, tol) && near(p[1], g, tol) && near(p[0], b, tol) &&
                                    p[3] == 255, ok);
                    }
                }
                CHECK(ok);
                CHECK(canaries_ok(d, w, h, stride));
                free(d);
                free_frame(&t);
            }
        }
    }
}

/* ---- scaling ---- */

static uint8_t *random_bgra(int w, int h, int stride) {
    (void)w;   /* the whole stride is filled, padding included */
    uint8_t *p = (uint8_t *)malloc((size_t)stride * (size_t)h);
    if (p) for (size_t i = 0; i < (size_t)stride * (size_t)h; i++) p[i] = (uint8_t)rnd();
    return p;
}

/* Float bilinear reference with the same sampling (pixel centres, edge
 * clamp). */
static int ref_bilinear(const uint8_t *s, int sw, int sh, int ss, int dw, int dh, int x, int y, int ch) {
    double fx = (x + 0.5) * sw / dw - 0.5, fy = (y + 0.5) * sh / dh - 0.5;
    if (fx < 0) fx = 0;
    if (fy < 0) fy = 0;
    int x0 = (int)fx, y0 = (int)fy;
    double ax = fx - x0, ay = fy - y0;
    if (x0 >= sw - 1) { x0 = sw - 1; ax = 0; }
    if (y0 >= sh - 1) { y0 = sh - 1; ay = 0; }
    int x1 = ax > 0 ? x0 + 1 : x0, y1 = ay > 0 ? y0 + 1 : y0;
    double v = s[y0 * ss + x0 * 4 + ch] * (1 - ax) * (1 - ay) + s[y0 * ss + x1 * 4 + ch] * ax * (1 - ay) +
               s[y1 * ss + x0 * 4 + ch] * (1 - ax) * ay + s[y1 * ss + x1 * 4 + ch] * ax * ay;
    return clamp255(v);
}

static void check_scale_ref(int sw, int sh, int dw, int dh) {
    int ss = sw * 4 + 4;
    uint8_t *s = random_bgra(sw, sh, ss);
    int ds;
    uint8_t *d = make_dst(dw, dh, &ds);
    CHECK(s && d);
    if (s && d) {
        CHECK(nxvideo_scale_bgra(s, sw, sh, ss, d, dw, dh, ds, NXVIDEO_SCALE_BILINEAR) == NXVIDEO_SUCCESS);
        int ok = 1;
        for (int y = 0; y < dh; y++)
            for (int x = 0; x < dw; x++)
                for (int c = 0; c < 4; c++)
                    CHECK_QUIET(near(d[y * ds + x * 4 + c], ref_bilinear(s, sw, sh, ss, dw, dh, x, y, c), 2), ok);
        CHECK(ok);
        CHECK(canaries_ok(d, dw, dh, ds));

        CHECK(nxvideo_scale_bgra(s, sw, sh, ss, d, dw, dh, ds, NXVIDEO_SCALE_NEAREST) == NXVIDEO_SUCCESS);
        ok = 1;
        for (int y = 0; y < dh; y++) {
            int sy = (int)(((2LL * y + 1) * sh) / (2LL * dh));
            for (int x = 0; x < dw; x++) {
                int sx = (int)(((2LL * x + 1) * sw) / (2LL * dw));
                CHECK_QUIET(memcmp(d + y * ds + x * 4, s + sy * ss + sx * 4, 4) == 0, ok);
            }
        }
        CHECK(ok);
        CHECK(canaries_ok(d, dw, dh, ds));
    }
    free(s);
    free(d);
}

static void test_scale(void) {
    /* identity is an exact copy with both filters */
    for (int f = 0; f <= 1; f++) {
        int w = 17, h = 9, ss = w * 4 + 8, ds;
        uint8_t *s = random_bgra(w, h, ss);
        uint8_t *d = make_dst(w, h, &ds);
        CHECK(s && d);
        if (s && d) {
            CHECK(nxvideo_scale_bgra(s, w, h, ss, d, w, h, ds, (nxvideo_scale_filter_t)f) == NXVIDEO_SUCCESS);
            int ok = 1;
            for (int y = 0; y < h; y++) CHECK_QUIET(memcmp(d + y * ds, s + y * ss, (size_t)w * 4) == 0, ok);
            CHECK(ok);
            CHECK(canaries_ok(d, w, h, ds));
        }
        free(s);
        free(d);
    }

    /* 2x up nearest duplicates every pixel; 2x down bilinear averages 2x2 */
    {
        int w = 8, h = 6, ss = w * 4, ds;
        uint8_t *s = random_bgra(w, h, ss);
        uint8_t *d = make_dst(w * 2, h * 2, &ds);
        uint8_t *back = (uint8_t *)malloc((size_t)ss * h);
        CHECK(s && d && back);
        if (s && d && back) {
            CHECK(nxvideo_scale_bgra(s, w, h, ss, d, w * 2, h * 2, ds, NXVIDEO_SCALE_NEAREST) == NXVIDEO_SUCCESS);
            int ok = 1;
            for (int y = 0; y < h * 2; y++)
                for (int x = 0; x < w * 2; x++)
                    CHECK_QUIET(memcmp(d + y * ds + x * 4, s + (y / 2) * ss + (x / 2) * 4, 4) == 0, ok);
            CHECK(ok);
            /* and back down: nearest picks the odd pixel = the original */
            CHECK(nxvideo_scale_bgra(d, w * 2, h * 2, ds, back, w, h, ss, NXVIDEO_SCALE_NEAREST) == NXVIDEO_SUCCESS);
            CHECK(memcmp(back, s, (size_t)ss * h) == 0);
            /* bilinear down of the doubled picture also gives the original */
            CHECK(nxvideo_scale_bgra(d, w * 2, h * 2, ds, back, w, h, ss, NXVIDEO_SCALE_BILINEAR) == NXVIDEO_SUCCESS);
            CHECK(memcmp(back, s, (size_t)ss * h) == 0);
            /* bilinear 2x down of random data averages each 2x2 block */
            uint8_t *big = random_bgra(w * 2, h * 2, ds);
            CHECK(big != NULL);
            if (big) {
                CHECK(nxvideo_scale_bgra(big, w * 2, h * 2, ds, back, w, h, ss, NXVIDEO_SCALE_BILINEAR) == NXVIDEO_SUCCESS);
                ok = 1;
                for (int y = 0; y < h; y++)
                    for (int x = 0; x < w; x++)
                        for (int c = 0; c < 4; c++) {
                            const uint8_t *p = big + (2 * y) * ds + (2 * x) * 4 + c;
                            double avg = (p[0] + p[4] + p[ds] + p[ds + 4]) / 4.0;
                            CHECK_QUIET(fabs(back[y * ss + x * 4 + c] - avg) <= 1.0, ok);
                        }
                CHECK(ok);
                free(big);
            }
            CHECK(canaries_ok(d, w * 2, h * 2, ds));
        }
        free(s);
        free(d);
        free(back);
    }

    /* constant picture stays constant at any size */
    {
        uint8_t s[3 * 4 * 2];
        for (int i = 0; i < (int)sizeof(s); i += 4) { s[i] = 10; s[i+1] = 20; s[i+2] = 30; s[i+3] = 255; }
        int ds;
        uint8_t *d = make_dst(31, 7, &ds);
        CHECK(d != NULL);
        if (d) {
            CHECK(nxvideo_scale_bgra(s, 3, 2, 12, d, 31, 7, ds, NXVIDEO_SCALE_BILINEAR) == NXVIDEO_SUCCESS);
            int ok = 1;
            for (int y = 0; y < 7; y++)
                for (int x = 0; x < 31; x++) {
                    const uint8_t *p = d + y * ds + x * 4;
                    CHECK_QUIET(p[0] == 10 && p[1] == 20 && p[2] == 30 && p[3] == 255, ok);
                }
            CHECK(ok);
            CHECK(canaries_ok(d, 31, 7, ds));
            free(d);
        }
    }

    /* against the float reference, including 1xN, Nx1 and odd ratios */
    check_scale_ref(1, 1, 1, 1);
    check_scale_ref(1, 1, 5, 3);
    check_scale_ref(1, 7, 1, 13);
    check_scale_ref(1, 9, 4, 3);
    check_scale_ref(7, 1, 3, 1);
    check_scale_ref(5, 4, 1, 1);
    check_scale_ref(17, 9, 40, 23);
    check_scale_ref(40, 23, 17, 9);
    check_scale_ref(13, 11, 13, 11);
    check_scale_ref(64, 48, 21, 15);
}

/* ---- convert + scale ---- */

static void test_frame_to_bgra(void) {
    test_frame_t t;
    CHECK(make_frame(&t, NXVIDEO_PIXEL_YUV420P, 17, 9));
    t.f.matrix = NXVIDEO_MATRIX_BT709;
    t.f.full_range = 0;
    int s1, s2;
    uint8_t *a = make_dst(17, 9, &s1);
    uint8_t *b = make_dst(17, 9, &s2);
    CHECK(a && b);
    if (a && b) {
        /* same size: identical to a plain conversion */
        CHECK(nxvideo_convert_to_bgra(&t.f, a, s1) == NXVIDEO_SUCCESS);
        CHECK(nxvideo_frame_to_bgra(&t.f, b, 17, 9, s2, NXVIDEO_SCALE_BILINEAR) == NXVIDEO_SUCCESS);
        CHECK(memcmp(a, b, (size_t)s1 * 9) == 0);

        /* different size: conversion then scaling */
        int ds1, ds2;
        uint8_t *c = make_dst(40, 23, &ds1);
        uint8_t *e = make_dst(40, 23, &ds2);
        CHECK(c && e);
        if (c && e) {
            for (int f = 0; f <= 1; f++) {
                CHECK(nxvideo_frame_to_bgra(&t.f, c, 40, 23, ds1, (nxvideo_scale_filter_t)f) == NXVIDEO_SUCCESS);
                CHECK(nxvideo_scale_bgra(a, 17, 9, s1, e, 40, 23, ds2, (nxvideo_scale_filter_t)f) == NXVIDEO_SUCCESS);
                CHECK(memcmp(c, e, (size_t)ds1 * 23) == 0);
                CHECK(canaries_ok(c, 40, 23, ds1));
            }
            /* errors from the conversion come back through (temporary freed: ASan) */
            nxvideo_frame_info_t bad = t.f;
            bad.data[2] = NULL;
            CHECK(nxvideo_frame_to_bgra(&bad, c, 40, 23, ds1, NXVIDEO_SCALE_BILINEAR) == NXVIDEO_ERROR_INVALID);
            bad = t.f;
            bad.format = NXVIDEO_PIXEL_NV12;
            CHECK(nxvideo_frame_to_bgra(&bad, c, 40, 23, ds1, NXVIDEO_SCALE_NEAREST) == NXVIDEO_ERROR_UNSUPPORTED);
            CHECK(nxvideo_frame_to_bgra(&t.f, c, 40, 23, 40 * 4 - 1, NXVIDEO_SCALE_NEAREST) == NXVIDEO_ERROR_INVALID);
            CHECK(nxvideo_frame_to_bgra(&t.f, c, 40, 23, ds1, (nxvideo_scale_filter_t)7) == NXVIDEO_ERROR_INVALID);
            CHECK(nxvideo_frame_to_bgra(&t.f, c, 0, 23, ds1, NXVIDEO_SCALE_NEAREST) == NXVIDEO_ERROR_INVALID);
            CHECK(nxvideo_frame_to_bgra(&t.f, c, 40, NXVIDEO_MAX_HEIGHT + 1, ds1, NXVIDEO_SCALE_NEAREST) == NXVIDEO_ERROR_LIMIT);
            CHECK(nxvideo_frame_to_bgra(NULL, c, 40, 23, ds1, NXVIDEO_SCALE_NEAREST) == NXVIDEO_ERROR_INVALID);
            CHECK(nxvideo_frame_to_bgra(&t.f, NULL, 40, 23, ds1, NXVIDEO_SCALE_NEAREST) == NXVIDEO_ERROR_INVALID);
        }
        free(c);
        free(e);
    }
    free(a);
    free(b);
    free_frame(&t);
}

/* ---- letterbox ---- */

static void fit(int sw, int sh, int bw, int bh, int ex, int ey, int ew, int eh) {
    int32_t x = -1, y = -1, w = -1, h = -1;
    nxvideo_fit_rect(sw, sh, bw, bh, &x, &y, &w, &h);
    CHECK(x == ex && y == ey && w == ew && h == eh);
    if (!(x == ex && y == ey && w == ew && h == eh))
        printf("    fit(%d,%d,%d,%d) -> %d,%d %dx%d\n", sw, sh, bw, bh, x, y, w, h);
}

static void test_fit_rect(void) {
    fit(1920, 1080, 1920, 1080, 0, 0, 1920, 1080);   /* exact */
    fit(1920, 1080, 960, 540, 0, 0, 960, 540);       /* same shape, smaller */
    fit(1920, 1080, 1000, 1000, 0, 218, 1000, 563);  /* letterbox (562.5 rounds up) */
    fit(1080, 1920, 1000, 1000, 218, 0, 563, 1000);  /* pillarbox */
    fit(4, 3, 1920, 1080, 240, 0, 1440, 1080);       /* 4:3 on 16:9 */
    fit(16, 9, 640, 480, 0, 60, 640, 360);
    fit(1, 1, 7, 3, 2, 0, 3, 3);
    fit(8192, 1, 10, 10, 0, 4, 10, 1);               /* very wide: at least one row */
    fit(1, 8192, 10, 10, 4, 0, 1, 10);
    fit(0, 1080, 100, 100, 0, 0, 0, 0);
    fit(1920, 0, 100, 100, 0, 0, 0, 0);
    fit(1920, 1080, 0, 100, 0, 0, 0, 0);
    fit(1920, 1080, 100, -5, 0, 0, 0, 0);
    fit(-1, -1, 100, 100, 0, 0, 0, 0);
    nxvideo_fit_rect(16, 9, 640, 480, NULL, NULL, NULL, NULL);  /* NULL outputs allowed */
    int32_t h = 0;
    nxvideo_fit_rect(16, 9, 640, 480, NULL, NULL, NULL, &h);
    CHECK(h == 360);
}

/* ---- bad arguments ---- */

static void test_bad_args(void) {
    test_frame_t t;
    CHECK(make_frame(&t, NXVIDEO_PIXEL_YUV420P, 17, 9));
    t.f.matrix = NXVIDEO_MATRIX_BT601;
    int stride;
    uint8_t *d = make_dst(17, 9, &stride);
    CHECK(d != NULL);
    if (!d) { free_frame(&t); return; }
    nxvideo_frame_info_t f;

    CHECK(nxvideo_convert_to_bgra(NULL, d, stride) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_convert_to_bgra(&t.f, NULL, stride) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_convert_to_bgra(&t.f, d, 17 * 4 - 1) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_convert_to_bgra(&t.f, d, 0) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_convert_to_bgra(&t.f, d, -68) == NXVIDEO_ERROR_INVALID);

    f = t.f; f.width = 0;                     CHECK(nxvideo_convert_to_bgra(&f, d, stride) == NXVIDEO_ERROR_INVALID);
    f = t.f; f.height = -3;                   CHECK(nxvideo_convert_to_bgra(&f, d, stride) == NXVIDEO_ERROR_INVALID);
    f = t.f; f.width = NXVIDEO_MAX_WIDTH + 1; CHECK(nxvideo_convert_to_bgra(&f, d, INT32_MAX) == NXVIDEO_ERROR_LIMIT);
    f = t.f; f.width = 8192; f.height = 8192; CHECK(nxvideo_convert_to_bgra(&f, d, INT32_MAX) == NXVIDEO_ERROR_LIMIT);
    f = t.f; f.data[0] = NULL;                CHECK(nxvideo_convert_to_bgra(&f, d, stride) == NXVIDEO_ERROR_INVALID);
    f = t.f; f.data[1] = NULL;                CHECK(nxvideo_convert_to_bgra(&f, d, stride) == NXVIDEO_ERROR_INVALID);
    f = t.f; f.linesize[0] = 16;              CHECK(nxvideo_convert_to_bgra(&f, d, stride) == NXVIDEO_ERROR_INVALID);
    f = t.f; f.linesize[1] = 8;               CHECK(nxvideo_convert_to_bgra(&f, d, stride) == NXVIDEO_ERROR_INVALID);
    f = t.f; f.linesize[2] = -9;              CHECK(nxvideo_convert_to_bgra(&f, d, stride) == NXVIDEO_ERROR_INVALID);
    f = t.f; f.linesize[1] = 9;               CHECK(nxvideo_convert_to_bgra(&f, d, stride) == NXVIDEO_SUCCESS); /* (17+1)/2 */
    f = t.f; f.matrix = 3;                    CHECK(nxvideo_convert_to_bgra(&f, d, stride) == NXVIDEO_ERROR_INVALID);
    f = t.f; f.format = NXVIDEO_PIXEL_NV12;   CHECK(nxvideo_convert_to_bgra(&f, d, stride) == NXVIDEO_ERROR_UNSUPPORTED);
    f = t.f; f.format = NXVIDEO_PIXEL_P010;   CHECK(nxvideo_convert_to_bgra(&f, d, stride) == NXVIDEO_ERROR_UNSUPPORTED);
    f = t.f; f.format = (nxvideo_pixel_format_t)99; CHECK(nxvideo_convert_to_bgra(&f, d, stride) == NXVIDEO_ERROR_INVALID);
    f = t.f; f.format = NXVIDEO_PIXEL_RGB24;  CHECK(nxvideo_convert_to_bgra(&f, d, stride) == NXVIDEO_ERROR_INVALID); /* 24 < 51 */
    f = t.f; f.format = NXVIDEO_PIXEL_GRAY8;  CHECK(nxvideo_convert_to_bgra(&f, d, stride) == NXVIDEO_SUCCESS);
    CHECK(canaries_ok(d, 17, 9, stride));

    /* scaling */
    uint8_t src[4 * 4 * 4];
    memset(src, 1, sizeof(src));
    CHECK(nxvideo_scale_bgra(NULL, 4, 4, 16, d, 4, 4, stride, NXVIDEO_SCALE_NEAREST) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_scale_bgra(src, 4, 4, 16, NULL, 4, 4, stride, NXVIDEO_SCALE_NEAREST) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_scale_bgra(src, 0, 4, 16, d, 4, 4, stride, NXVIDEO_SCALE_NEAREST) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_scale_bgra(src, 4, 4, 16, d, 4, -1, stride, NXVIDEO_SCALE_NEAREST) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_scale_bgra(src, 4, 4, 15, d, 4, 4, stride, NXVIDEO_SCALE_NEAREST) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_scale_bgra(src, 4, 4, 16, d, 4, 4, 15, NXVIDEO_SCALE_NEAREST) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_scale_bgra(src, 4, 4, 16, d, 4, 4, stride, (nxvideo_scale_filter_t)2) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_scale_bgra(src, NXVIDEO_MAX_WIDTH + 1, 1, INT32_MAX, d, 4, 4, stride, NXVIDEO_SCALE_NEAREST) == NXVIDEO_ERROR_LIMIT);
    CHECK(nxvideo_scale_bgra(src, 4, 4, 16, d, 5000, 5000, INT32_MAX, NXVIDEO_SCALE_BILINEAR) == NXVIDEO_ERROR_LIMIT);
    /* overlapping buffers */
    CHECK(nxvideo_scale_bgra(d, 4, 4, stride, d + 8, 4, 4, stride, NXVIDEO_SCALE_BILINEAR) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_scale_bgra(d, 4, 4, stride, d, 2, 2, stride, NXVIDEO_SCALE_NEAREST) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_scale_bgra(src, 4, 4, 16, d, 4, 4, stride, NXVIDEO_SCALE_BILINEAR) == NXVIDEO_SUCCESS);

    free(d);
    free_frame(&t);
}

int main(void) {
    printf("[nxvideo_convert_test] NXVideo colour conversion and scaling\n");
    test_yuv_reference();
    test_yuv_cube();
    test_known_colours();
    test_packed_and_gray();
    test_scale();
    test_frame_to_bgra();
    test_fit_rect();
    test_bad_args();
    printf("nxvideo_convert_test: %d checks, %d failed -> %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    printf("RESULT: %s\n", g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
