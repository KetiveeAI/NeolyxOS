/*
 * NXH264 - inverse transforms and DC scaling (8.5.10 to 8.5.13)
 *
 * Coefficient blocks are stored in raster order (index y * N + x) and are
 * already scaled, except for the DC inputs of the two DC functions.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "h264_internal.h"

static inline int16_t clamp16(int64_t v) {
    return (int16_t)(v < -32768 ? -32768 : (v > 32767 ? 32767 : v));
}

/* 8.5.12.2: 4x4 residual transform; rows first, then columns, then
 * (x + 32) >> 6, added to the prediction in dst. */
void h264_idct4_add(uint8_t *dst, int stride, const int16_t *c) {
    int t[16];
    for (int i = 0; i < 4; i++) {
        const int16_t *r = c + i * 4;
        int e0 = r[0] + r[2], e1 = r[0] - r[2];
        int e2 = (r[1] >> 1) - r[3], e3 = r[1] + (r[3] >> 1);
        t[i * 4 + 0] = e0 + e3;
        t[i * 4 + 1] = e1 + e2;
        t[i * 4 + 2] = e1 - e2;
        t[i * 4 + 3] = e0 - e3;
    }
    for (int j = 0; j < 4; j++) {
        int g0 = t[j] + t[8 + j], g1 = t[j] - t[8 + j];
        int g2 = (t[4 + j] >> 1) - t[12 + j], g3 = t[4 + j] + (t[12 + j] >> 1);
        uint8_t *p = dst + j;
        p[0]          = (uint8_t)h264_clip_u8(p[0] + ((g0 + g3 + 32) >> 6));
        p[stride]     = (uint8_t)h264_clip_u8(p[stride] + ((g1 + g2 + 32) >> 6));
        p[2 * stride] = (uint8_t)h264_clip_u8(p[2 * stride] + ((g1 - g2 + 32) >> 6));
        p[3 * stride] = (uint8_t)h264_clip_u8(p[3 * stride] + ((g0 - g3 + 32) >> 6));
    }
}

/* One dimension of the 8x8 transform (8.5.13.2), in place with stride s. */
static inline void idct8_1d(int *v, int s) {
    int a0 = v[0], a1 = v[s], a2 = v[2 * s], a3 = v[3 * s], a4 = v[4 * s], a5 = v[5 * s], a6 = v[6 * s], a7 = v[7 * s];
    int e0 = a0 + a4;
    int e1 = -a3 + a5 - a7 - (a7 >> 1);
    int e2 = a0 - a4;
    int e3 = a1 + a7 - a3 - (a3 >> 1);
    int e4 = (a2 >> 1) - a6;
    int e5 = -a1 + a7 + a5 + (a5 >> 1);
    int e6 = a2 + (a6 >> 1);
    int e7 = a3 + a5 + a1 + (a1 >> 1);
    int f0 = e0 + e6, f1 = e1 + (e7 >> 2), f2 = e2 + e4, f3 = e3 + (e5 >> 2);
    int f4 = e2 - e4, f5 = (e3 >> 2) - e5, f6 = e0 - e6, f7 = e7 - (e1 >> 2);
    v[0]     = f0 + f7;
    v[s]     = f2 + f5;
    v[2 * s] = f4 + f3;
    v[3 * s] = f6 + f1;
    v[4 * s] = f6 - f1;
    v[5 * s] = f4 - f3;
    v[6 * s] = f2 - f5;
    v[7 * s] = f0 - f7;
}

void h264_idct8_add(uint8_t *dst, int stride, const int16_t *c) {
    int t[64];
    for (int i = 0; i < 64; i++) t[i] = c[i];
    for (int i = 0; i < 8; i++) idct8_1d(t + i * 8, 1);
    for (int j = 0; j < 8; j++) idct8_1d(t + j, 8);
    for (int i = 0; i < 8; i++) {
        uint8_t *p = dst + i * stride;
        for (int j = 0; j < 8; j++) p[j] = (uint8_t)h264_clip_u8(p[j] + ((t[i * 8 + j] + 32) >> 6));
    }
}

/* 8.5.10: Intra16x16 luma DC. dc holds the 4x4 matrix c (raster). The
 * result dcY[i][j] becomes coefficient 0 of the luma block in row i,
 * column j of the macroblock. */
void h264_luma_dc_dequant(int16_t *luma, const int32_t *dc, int qp, int ls00) {
    int64_t t[16], f[16];
    for (int i = 0; i < 4; i++) {
        int64_t a = dc[i * 4], b = dc[i * 4 + 1], c = dc[i * 4 + 2], e = dc[i * 4 + 3];
        t[i * 4 + 0] = a + b + c + e;
        t[i * 4 + 1] = a + b - c - e;
        t[i * 4 + 2] = a - b - c + e;
        t[i * 4 + 3] = a - b + c - e;
    }
    for (int j = 0; j < 4; j++) {
        int64_t a = t[j], b = t[4 + j], c = t[8 + j], e = t[12 + j];
        f[j]      = a + b + c + e;
        f[4 + j]  = a + b - c - e;
        f[8 + j]  = a - b - c + e;
        f[12 + j] = a - b + c - e;
    }
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            int64_t v = f[i * 4 + j] * ls00;
            if (qp >= 36) v = v * ((int64_t)1 << (qp / 6 - 6));
            else v = (v + ((int64_t)1 << (5 - qp / 6))) >> (6 - qp / 6);
            luma[h264_blk_idx[i][j] * 16] = clamp16(v);
        }
}

/* 8.5.11.1 / 8.5.11.2 (4:2:0): chroma DC. dc holds c[0..3] of the 2x2
 * matrix (raster); result goes to coefficient 0 of chroma block 0..3. */
void h264_chroma_dc_dequant(int16_t *chroma, const int32_t *dc, int qp, int ls00) {
    int64_t f[4];
    f[0] = (int64_t)dc[0] + dc[1] + dc[2] + dc[3];
    f[1] = (int64_t)dc[0] - dc[1] + dc[2] - dc[3];
    f[2] = (int64_t)dc[0] + dc[1] - dc[2] - dc[3];
    f[3] = (int64_t)dc[0] - dc[1] - dc[2] + dc[3];
    for (int i = 0; i < 4; i++) {
        int64_t v = (f[i] * ls00) * ((int64_t)1 << (qp / 6));
        chroma[i * 16] = clamp16(v >> 5);
    }
}
