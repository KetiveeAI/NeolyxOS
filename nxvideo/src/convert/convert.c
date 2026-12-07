/*
 * NXVideo - colour conversion and scaling (software, integer arithmetic)
 *
 * Y'CbCr to BGRA for BT.601 and BT.709 in full (JPEG) and limited (16..235 /
 * 16..240) range, packed RGB/BGR(A) and grey to BGRA, and BGRA resizing with
 * nearest or bilinear sampling. No floating point: every coefficient is a
 * 16.16 fixed-point constant, every result is rounded and clamped to 0..255.
 *
 * Everything here works on caller-supplied memory. The only allocations are
 * the column table of the scaler and the temporary picture of
 * nxvideo_frame_to_bgra(); both are freed on every path.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "../nxv_internal.h"

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* ============ Y'CbCr coefficients ============
 *
 * R = ys * (Y - yoff) + rv * (V - 128)
 * G = ys * (Y - yoff) + gu * (U - 128) + gv * (V - 128)
 * B = ys * (Y - yoff) + bu * (U - 128)
 *
 * All five factors are value * 65536, rounded. Full range: ys = 1 and the
 * chroma factors come straight from Kr/Kb. Limited range: luma is stretched
 * by 255/219 and chroma by 255/224. Kr/Kb: BT.601 0.299/0.114,
 * BT.709 0.2126/0.0722. */
typedef struct {
    int32_t ys, rv, gu, gv, bu;
    int32_t yoff;
} nxv_yuv_coef_t;

static const nxv_yuv_coef_t k_bt601_full    = {  65536,  91881, -22553, -46802, 116130,  0 };
static const nxv_yuv_coef_t k_bt601_limited = {  76309, 104597, -25675, -53279, 132201, 16 };
static const nxv_yuv_coef_t k_bt709_full    = {  65536, 103206, -12276, -30679, 121609,  0 };
static const nxv_yuv_coef_t k_bt709_limited = {  76309, 117489, -13975, -34925, 138438, 16 };

/* Round a 16.16 value to the nearest integer and clamp it to 0..255.
 * Negative values are handled before shifting so no right shift of a
 * negative number (implementation-defined in C11) ever happens. */
static inline uint8_t nxv_clamp_fix16(int32_t v) {
    v += 1 << 15;
    if (v <= 0) return 0;
    v >>= 16;
    return (uint8_t)(v > 255 ? 255 : v);
}

/* Choose the coefficient set from the frame's matrix and range.
 * Returns NULL for a matrix value outside nxvideo_matrix_t. */
static const nxv_yuv_coef_t *nxv_pick_coef(const nxvideo_frame_info_t *frame) {
    int bt709;
    switch ((nxvideo_matrix_t)frame->matrix) {
    case NXVIDEO_MATRIX_BT601:       bt709 = 0; break;
    case NXVIDEO_MATRIX_BT709:       bt709 = 1; break;
    case NXVIDEO_MATRIX_UNSPECIFIED: bt709 = (frame->height >= 720); break;
    default:                         return NULL;
    }
    if (frame->full_range) return bt709 ? &k_bt709_full : &k_bt601_full;
    return bt709 ? &k_bt709_limited : &k_bt601_limited;
}

/* Address of row y of a plane. Width and height are bounded by the limits,
 * linesize by int32_t, so the product fits in size_t on 64-bit targets. */
static inline const uint8_t *nxv_row(const uint8_t *plane, int32_t linesize, int32_t y) {
    return plane + (size_t)y * (size_t)linesize;
}

/* ============ Per-format row converters ============ */

/* Planar Y'CbCr. hshift/vshift are 1 where chroma is halved in that
 * direction. The chroma sample of pixel x is x >> hshift, so odd widths and
 * heights reuse the last chroma column / row, which the plane must hold
 * ((w + 1) >> 1 columns, (h + 1) >> 1 rows). */
static void nxv_convert_yuv(const nxvideo_frame_info_t *f, const nxv_yuv_coef_t *k,
                            int hshift, int vshift, uint8_t *dst, int32_t dst_stride) {
    for (int32_t y = 0; y < f->height; y++) {
        const uint8_t *yr = nxv_row(f->data[0], f->linesize[0], y);
        const uint8_t *ur = nxv_row(f->data[1], f->linesize[1], y >> vshift);
        const uint8_t *vr = nxv_row(f->data[2], f->linesize[2], y >> vshift);
        uint8_t *d = dst + (size_t)y * (size_t)dst_stride;
        for (int32_t x = 0; x < f->width; x++) {
            int32_t yy = k->ys * ((int32_t)yr[x] - k->yoff);
            int32_t u = (int32_t)ur[x >> hshift] - 128;
            int32_t v = (int32_t)vr[x >> hshift] - 128;
            d[0] = nxv_clamp_fix16(yy + k->bu * u);
            d[1] = nxv_clamp_fix16(yy + k->gu * u + k->gv * v);
            d[2] = nxv_clamp_fix16(yy + k->rv * v);
            d[3] = 255;
            d += 4;
        }
    }
}

/* Grey: luma only. Full range copies, limited range stretches 16..235. */
static void nxv_convert_gray(const nxvideo_frame_info_t *f, uint8_t *dst, int32_t dst_stride) {
    for (int32_t y = 0; y < f->height; y++) {
        const uint8_t *s = nxv_row(f->data[0], f->linesize[0], y);
        uint8_t *d = dst + (size_t)y * (size_t)dst_stride;
        for (int32_t x = 0; x < f->width; x++) {
            uint8_t g = f->full_range ? s[x]
                                      : nxv_clamp_fix16(k_bt601_limited.ys * ((int32_t)s[x] - 16));
            d[0] = g; d[1] = g; d[2] = g; d[3] = 255;
            d += 4;
        }
    }
}

/* Packed 3- or 4-byte pixels. ri/bi are the byte offsets of red and blue
 * within a pixel (green is always at 1); alpha from the source is dropped
 * because the window buffer is opaque. */
static void nxv_convert_packed(const nxvideo_frame_info_t *f, int bpp, int ri, int bi,
                               uint8_t *dst, int32_t dst_stride) {
    for (int32_t y = 0; y < f->height; y++) {
        const uint8_t *s = nxv_row(f->data[0], f->linesize[0], y);
        uint8_t *d = dst + (size_t)y * (size_t)dst_stride;
        for (int32_t x = 0; x < f->width; x++) {
            d[0] = s[bi];
            d[1] = s[1];
            d[2] = s[ri];
            d[3] = 255;
            s += bpp;
            d += 4;
        }
    }
}

/* Check one plane: pointer present, linesize covers need bytes per row. */
static nxvideo_error_t nxv_check_plane(const uint8_t *data, int32_t linesize, int64_t need) {
    if (!data) return NXVIDEO_ERROR_INVALID;
    if (linesize <= 0 || (int64_t)linesize < need) return NXVIDEO_ERROR_INVALID;
    return NXVIDEO_SUCCESS;
}

/* ============ Public: conversion ============ */

nxvideo_error_t nxvideo_convert_to_bgra(const nxvideo_frame_info_t *frame, uint8_t *dst, int32_t dst_stride) {
    if (!frame || !dst) return NXVIDEO_ERROR_INVALID;

    nxvideo_error_t err = nxv_check_dimensions(frame->width, frame->height);
    if (err != NXVIDEO_SUCCESS) return err;

    const int64_t w = frame->width;
    if (dst_stride <= 0 || (int64_t)dst_stride < w * 4) return NXVIDEO_ERROR_INVALID;

    switch (frame->format) {
    case NXVIDEO_PIXEL_YUV420P:
    case NXVIDEO_PIXEL_YUV422P:
    case NXVIDEO_PIXEL_YUV444P: {
        const int hshift = (frame->format == NXVIDEO_PIXEL_YUV444P) ? 0 : 1;
        const int vshift = (frame->format == NXVIDEO_PIXEL_YUV420P) ? 1 : 0;
        const int64_t cw = (w + hshift) >> hshift;
        const nxv_yuv_coef_t *k = nxv_pick_coef(frame);
        if (!k) return NXVIDEO_ERROR_INVALID;
        if ((err = nxv_check_plane(frame->data[0], frame->linesize[0], w)) != NXVIDEO_SUCCESS) return err;
        if ((err = nxv_check_plane(frame->data[1], frame->linesize[1], cw)) != NXVIDEO_SUCCESS) return err;
        if ((err = nxv_check_plane(frame->data[2], frame->linesize[2], cw)) != NXVIDEO_SUCCESS) return err;
        nxv_convert_yuv(frame, k, hshift, vshift, dst, dst_stride);
        return NXVIDEO_SUCCESS;
    }
    case NXVIDEO_PIXEL_GRAY8:
        if ((err = nxv_check_plane(frame->data[0], frame->linesize[0], w)) != NXVIDEO_SUCCESS) return err;
        nxv_convert_gray(frame, dst, dst_stride);
        return NXVIDEO_SUCCESS;
    case NXVIDEO_PIXEL_RGB24:
    case NXVIDEO_PIXEL_BGR24:
        if ((err = nxv_check_plane(frame->data[0], frame->linesize[0], w * 3)) != NXVIDEO_SUCCESS) return err;
        if (frame->format == NXVIDEO_PIXEL_RGB24) nxv_convert_packed(frame, 3, 0, 2, dst, dst_stride);
        else                                      nxv_convert_packed(frame, 3, 2, 0, dst, dst_stride);
        return NXVIDEO_SUCCESS;
    case NXVIDEO_PIXEL_RGBA32:
    case NXVIDEO_PIXEL_BGRA32:
        if ((err = nxv_check_plane(frame->data[0], frame->linesize[0], w * 4)) != NXVIDEO_SUCCESS) return err;
        if (frame->format == NXVIDEO_PIXEL_RGBA32) nxv_convert_packed(frame, 4, 0, 2, dst, dst_stride);
        else                                       nxv_convert_packed(frame, 4, 2, 0, dst, dst_stride);
        return NXVIDEO_SUCCESS;
    case NXVIDEO_PIXEL_NV12:
    case NXVIDEO_PIXEL_P010:
        return NXVIDEO_ERROR_UNSUPPORTED;
    default:
        return NXVIDEO_ERROR_INVALID;
    }
}

/* ============ Public: scaling ============ */

/* Byte span [start, end) covered by a w x h picture with the given stride. */
static void nxv_span(const uint8_t *p, int32_t w, int32_t h, int32_t stride, uintptr_t *start, uintptr_t *end) {
    *start = (uintptr_t)p;
    *end = (uintptr_t)p + (uintptr_t)((size_t)(h - 1) * (size_t)stride + (size_t)w * 4);
}

/* Source coordinate for destination index i in 16.16 fixed point, sampling
 * pixel centres: (i + 0.5) * src / dst - 0.5, clamped at 0. 64-bit math:
 * (2 * 8192 + 1) * 8192 * 65536 is far below 2^63. */
static int64_t nxv_src_pos_fix16(int32_t i, int32_t src_n, int32_t dst_n) {
    int64_t p = (((int64_t)(2 * i + 1) * src_n) << 16) / (2 * (int64_t)dst_n) - 32768;
    return p < 0 ? 0 : p;
}

nxvideo_error_t nxvideo_scale_bgra(const uint8_t *src, int32_t src_w, int32_t src_h, int32_t src_stride,
                                   uint8_t *dst, int32_t dst_w, int32_t dst_h, int32_t dst_stride,
                                   nxvideo_scale_filter_t filter) {
    if (!src || !dst) return NXVIDEO_ERROR_INVALID;
    if (filter != NXVIDEO_SCALE_NEAREST && filter != NXVIDEO_SCALE_BILINEAR) return NXVIDEO_ERROR_INVALID;

    nxvideo_error_t err = nxv_check_dimensions(src_w, src_h);
    if (err != NXVIDEO_SUCCESS) return err;
    if ((err = nxv_check_dimensions(dst_w, dst_h)) != NXVIDEO_SUCCESS) return err;
    if (src_stride <= 0 || (int64_t)src_stride < (int64_t)src_w * 4) return NXVIDEO_ERROR_INVALID;
    if (dst_stride <= 0 || (int64_t)dst_stride < (int64_t)dst_w * 4) return NXVIDEO_ERROR_INVALID;

    /* Overlapping buffers would read already-written pixels. */
    uintptr_t s0, s1, d0, d1;
    nxv_span(src, src_w, src_h, src_stride, &s0, &s1);
    nxv_span(dst, dst_w, dst_h, dst_stride, &d0, &d1);
    if (s0 < d1 && d0 < s1) return NXVIDEO_ERROR_INVALID;

    /* Column table: source column and (bilinear) weight 0..256 of the right
     * neighbour for every destination column. dst_w <= NXVIDEO_MAX_WIDTH. */
    int32_t *colx = (int32_t *)malloc((size_t)dst_w * 2 * sizeof(int32_t));
    if (!colx) return NXVIDEO_ERROR_NO_MEMORY;
    int32_t *colw = colx + dst_w;

    if (filter == NXVIDEO_SCALE_NEAREST) {
        for (int32_t x = 0; x < dst_w; x++) {
            int64_t sx = ((int64_t)(2 * x + 1) * src_w) / (2 * (int64_t)dst_w);
            colx[x] = (int32_t)(sx < src_w ? sx : src_w - 1);
            colw[x] = 0;
        }
        for (int32_t y = 0; y < dst_h; y++) {
            int64_t sy = ((int64_t)(2 * y + 1) * src_h) / (2 * (int64_t)dst_h);
            if (sy >= src_h) sy = src_h - 1;
            const uint8_t *s = src + (size_t)sy * (size_t)src_stride;
            uint8_t *d = dst + (size_t)y * (size_t)dst_stride;
            for (int32_t x = 0; x < dst_w; x++) {
                memcpy(d + (size_t)x * 4, s + (size_t)colx[x] * 4, 4);
            }
        }
        free(colx);
        return NXVIDEO_SUCCESS;
    }

    for (int32_t x = 0; x < dst_w; x++) {
        int64_t p = nxv_src_pos_fix16(x, src_w, dst_w);
        int32_t x0 = (int32_t)(p >> 16);
        int32_t wx = (int32_t)((p & 0xFFFF) >> 8);
        if (x0 >= src_w - 1) { x0 = src_w - 1; wx = 0; }   /* edge clamp */
        colx[x] = x0;
        colw[x] = wx;
    }

    for (int32_t y = 0; y < dst_h; y++) {
        int64_t p = nxv_src_pos_fix16(y, src_h, dst_h);
        int32_t y0 = (int32_t)(p >> 16);
        int32_t wy = (int32_t)((p & 0xFFFF) >> 8);
        if (y0 >= src_h - 1) { y0 = src_h - 1; wy = 0; }
        int32_t y1 = (wy > 0) ? y0 + 1 : y0;
        const uint8_t *r0 = src + (size_t)y0 * (size_t)src_stride;
        const uint8_t *r1 = src + (size_t)y1 * (size_t)src_stride;
        uint8_t *d = dst + (size_t)y * (size_t)dst_stride;
        for (int32_t x = 0; x < dst_w; x++) {
            int32_t wx = colw[x];
            const uint8_t *a = r0 + (size_t)colx[x] * 4;
            const uint8_t *c = r1 + (size_t)colx[x] * 4;
            /* Right neighbours: only read when they carry weight, so the
             * last column never reads past the row. */
            const uint8_t *b = (wx > 0) ? a + 4 : a;
            const uint8_t *e = (wx > 0) ? c + 4 : c;
            int32_t w00 = (256 - wx) * (256 - wy);
            int32_t w01 = wx * (256 - wy);
            int32_t w10 = (256 - wx) * wy;
            int32_t w11 = wx * wy;
            for (int ch = 0; ch < 4; ch++) {
                int32_t v = a[ch] * w00 + b[ch] * w01 + c[ch] * w10 + e[ch] * w11;
                d[ch] = (uint8_t)((v + 32768) >> 16);   /* v >= 0, max 255 * 65536 */
            }
            d += 4;
        }
    }
    free(colx);
    return NXVIDEO_SUCCESS;
}

/* ============ Public: convert + scale ============ */

nxvideo_error_t nxvideo_frame_to_bgra(const nxvideo_frame_info_t *frame, uint8_t *dst, int32_t dst_w, int32_t dst_h,
                                      int32_t dst_stride, nxvideo_scale_filter_t filter) {
    if (!frame || !dst) return NXVIDEO_ERROR_INVALID;
    if (filter != NXVIDEO_SCALE_NEAREST && filter != NXVIDEO_SCALE_BILINEAR) return NXVIDEO_ERROR_INVALID;

    nxvideo_error_t err = nxv_check_dimensions(dst_w, dst_h);
    if (err != NXVIDEO_SUCCESS) return err;
    if ((err = nxv_check_dimensions(frame->width, frame->height)) != NXVIDEO_SUCCESS) return err;
    if (dst_stride <= 0 || (int64_t)dst_stride < (int64_t)dst_w * 4) return NXVIDEO_ERROR_INVALID;

    if (dst_w == frame->width && dst_h == frame->height) {
        return nxvideo_convert_to_bgra(frame, dst, dst_stride);
    }

    /* frame size is within NXVIDEO_MAX_PIXELS, so this fits in size_t */
    const int32_t tmp_stride = frame->width * 4;
    uint8_t *tmp = (uint8_t *)malloc((size_t)tmp_stride * (size_t)frame->height);
    if (!tmp) return NXVIDEO_ERROR_NO_MEMORY;

    err = nxvideo_convert_to_bgra(frame, tmp, tmp_stride);
    if (err == NXVIDEO_SUCCESS) {
        err = nxvideo_scale_bgra(tmp, frame->width, frame->height, tmp_stride,
                                 dst, dst_w, dst_h, dst_stride, filter);
    }
    free(tmp);
    return err;
}

/* ============ Public: letterbox rectangle ============ */

void nxvideo_fit_rect(int32_t src_w, int32_t src_h, int32_t box_w, int32_t box_h,
                      int32_t *x, int32_t *y, int32_t *w, int32_t *h) {
    int32_t rx = 0, ry = 0, rw = 0, rh = 0;
    if (src_w > 0 && src_h > 0 && box_w > 0 && box_h > 0) {
        /* Compare aspect ratios without division: box is relatively taller
         * (or equal) when box_h * src_w >= box_w * src_h -> fill the width. */
        if ((int64_t)box_h * src_w >= (int64_t)box_w * src_h) {
            int64_t t = ((int64_t)box_w * src_h + src_w / 2) / src_w;   /* rounded */
            rw = box_w;
            rh = (int32_t)(t < 1 ? 1 : (t > box_h ? box_h : t));
        } else {
            int64_t t = ((int64_t)box_h * src_w + src_h / 2) / src_h;
            rh = box_h;
            rw = (int32_t)(t < 1 ? 1 : (t > box_w ? box_w : t));
        }
        rx = (box_w - rw) / 2;
        ry = (box_h - rh) / 2;
    }
    if (x) *x = rx;
    if (y) *y = ry;
    if (w) *w = rw;
    if (h) *h = rh;
}
