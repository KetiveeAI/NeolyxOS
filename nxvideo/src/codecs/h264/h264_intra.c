/*
 * NXH264 - intra sample prediction (8.3)
 *
 * Each function writes the prediction block at dst and reads the
 * neighbouring samples from the picture around it. `avail` says which
 * neighbours exist: bit 0 left, bit 1 top, bit 2 top-right, bit 3
 * top-left. The caller has already rejected modes whose neighbours are
 * missing, so a missing neighbour is never read; its place in the edge
 * arrays holds 128.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "h264_internal.h"

#define AV_LEFT 1
#define AV_TOP  2
#define AV_TR   4
#define AV_TL   8

/* The nine Intra4x4 / Intra8x8 modes on an n x n block (8.3.1.2.1 to
 * 8.3.1.2.9 and 8.3.2.2.2 to 8.3.2.2.10; the 4x4 formulas are the 8x8
 * ones with n = 4). T[x] = p[x, -1] for x = -1 .. 2n-1 and L[y] = p[-1, y]
 * for y = -1 .. n-1; T[-1] and L[-1] are both p[-1, -1]. */
static void pred_nxn(uint8_t *dst, int stride, int n, int mode, const uint8_t *T, const uint8_t *L, int avail) {
    int x, y;
    switch (mode) {
    case 0:     /* vertical */
        for (y = 0; y < n; y++) memcpy(dst + y * stride, T, (size_t)n);
        break;
    case 1:     /* horizontal */
        for (y = 0; y < n; y++) memset(dst + y * stride, L[y], (size_t)n);
        break;
    case 2: {   /* DC */
        int sum = 0, dc, sh = n == 4 ? 2 : 3;
        if (avail & AV_TOP) for (x = 0; x < n; x++) sum += T[x];
        if (avail & AV_LEFT) for (y = 0; y < n; y++) sum += L[y];
        if ((avail & (AV_TOP | AV_LEFT)) == (AV_TOP | AV_LEFT)) dc = (sum + n) >> (sh + 1);
        else if (avail & (AV_TOP | AV_LEFT)) dc = (sum + n / 2) >> sh;
        else dc = 128;
        for (y = 0; y < n; y++) memset(dst + y * stride, dc, (size_t)n);
        break;
    }
    case 3:     /* diagonal down-left */
        for (y = 0; y < n; y++)
            for (x = 0; x < n; x++) {
                int i = x + y;
                dst[y * stride + x] = (uint8_t)(i == 2 * n - 2 ? (T[i] + 3 * T[i + 1] + 2) >> 2
                                                               : (T[i] + 2 * T[i + 1] + T[i + 2] + 2) >> 2);
            }
        break;
    case 4:     /* diagonal down-right */
        for (y = 0; y < n; y++)
            for (x = 0; x < n; x++) {
                int v;
                if (x > y) v = T[x - y - 2] + 2 * T[x - y - 1] + T[x - y];
                else if (x < y) v = L[y - x - 2] + 2 * L[y - x - 1] + L[y - x];
                else v = T[0] + 2 * T[-1] + L[0];
                dst[y * stride + x] = (uint8_t)((v + 2) >> 2);
            }
        break;
    case 5:     /* vertical-right */
        for (y = 0; y < n; y++)
            for (x = 0; x < n; x++) {
                int z = 2 * x - y, i = x - (y >> 1), v;
                if (z >= 0 && !(z & 1)) v = (T[i - 1] + T[i] + 1) >> 1;
                else if (z >= 0) v = (T[i - 2] + 2 * T[i - 1] + T[i] + 2) >> 2;
                else if (z == -1) v = (L[0] + 2 * L[-1] + T[0] + 2) >> 2;
                else v = (L[y - 2 * x - 1] + 2 * L[y - 2 * x - 2] + L[y - 2 * x - 3] + 2) >> 2;
                dst[y * stride + x] = (uint8_t)v;
            }
        break;
    case 6:     /* horizontal-down */
        for (y = 0; y < n; y++)
            for (x = 0; x < n; x++) {
                int z = 2 * y - x, i = y - (x >> 1), v;
                if (z >= 0 && !(z & 1)) v = (L[i - 1] + L[i] + 1) >> 1;
                else if (z >= 0) v = (L[i - 2] + 2 * L[i - 1] + L[i] + 2) >> 2;
                else if (z == -1) v = (L[0] + 2 * L[-1] + T[0] + 2) >> 2;
                else v = (T[x - 2 * y - 1] + 2 * T[x - 2 * y - 2] + T[x - 2 * y - 3] + 2) >> 2;
                dst[y * stride + x] = (uint8_t)v;
            }
        break;
    case 7:     /* vertical-left */
        for (y = 0; y < n; y++)
            for (x = 0; x < n; x++) {
                int i = x + (y >> 1);
                dst[y * stride + x] = (uint8_t)((y & 1) ? (T[i] + 2 * T[i + 1] + T[i + 2] + 2) >> 2
                                                        : (T[i] + T[i + 1] + 1) >> 1);
            }
        break;
    default:    /* 8: horizontal-up */
        for (y = 0; y < n; y++)
            for (x = 0; x < n; x++) {
                int z = x + 2 * y, i = y + (x >> 1), v;
                if (z > 2 * n - 3) v = L[n - 1];
                else if (z == 2 * n - 3) v = (L[n - 2] + 3 * L[n - 1] + 2) >> 2;
                else if (z & 1) v = (L[i] + 2 * L[i + 1] + L[i + 2] + 2) >> 2;
                else v = (L[i] + L[i + 1] + 1) >> 1;
                dst[y * stride + x] = (uint8_t)v;
            }
        break;
    }
}

/* Neighbouring samples of an n x n block into T[-1 .. 2n-1], L[-1 .. n-1].
 * Missing top-right samples repeat the last top sample (8.3.1.2). */
static void load_edges(const uint8_t *dst, int stride, int n, int avail, uint8_t *T, uint8_t *L) {
    memset(T - 1, 128, (size_t)(2 * n + 1));
    memset(L - 1, 128, (size_t)(n + 1));
    if (avail & AV_TOP) {
        memcpy(T, dst - stride, (size_t)n);
        if (avail & AV_TR) memcpy(T + n, dst - stride + n, (size_t)n);
        else memset(T + n, T[n - 1], (size_t)n);
    }
    if (avail & AV_LEFT)
        for (int y = 0; y < n; y++) L[y] = dst[y * stride - 1];
    if (avail & AV_TL) T[-1] = L[-1] = dst[-stride - 1];
}

void h264_intra4x4_pred(uint8_t *dst, int stride, int mode, int avail) {
    uint8_t tb[10], lb[6];
    load_edges(dst, stride, 4, avail, tb + 1, lb + 1);
    pred_nxn(dst, stride, 4, mode, tb + 1, lb + 1, avail);
}

/* Intra8x8: the reference samples are low-pass filtered first (8.3.2.2.1). */
void h264_intra8x8_pred(uint8_t *dst, int stride, int mode, int avail) {
    uint8_t tb[18], lb[10], tfb[18], lfb[10];
    uint8_t *T = tb + 1, *L = lb + 1, *TF = tfb + 1, *LF = lfb + 1;
    load_edges(dst, stride, 8, avail, T, L);
    memset(tfb, 128, sizeof tfb);
    memset(lfb, 128, sizeof lfb);
    if (avail & AV_TOP) {
        TF[0] = (uint8_t)((avail & AV_TL) ? (T[-1] + 2 * T[0] + T[1] + 2) >> 2 : (3 * T[0] + T[1] + 2) >> 2);
        for (int x = 1; x < 15; x++) TF[x] = (uint8_t)((T[x - 1] + 2 * T[x] + T[x + 1] + 2) >> 2);
        TF[15] = (uint8_t)((T[14] + 3 * T[15] + 2) >> 2);
    }
    if (avail & AV_TL) {
        int v;
        if ((avail & AV_TOP) && (avail & AV_LEFT)) v = (T[0] + 2 * T[-1] + L[0] + 2) >> 2;
        else if (avail & AV_TOP) v = (3 * T[-1] + T[0] + 2) >> 2;
        else if (avail & AV_LEFT) v = (3 * T[-1] + L[0] + 2) >> 2;
        else v = T[-1];
        TF[-1] = LF[-1] = (uint8_t)v;
    }
    if (avail & AV_LEFT) {
        LF[0] = (uint8_t)((avail & AV_TL) ? (L[-1] + 2 * L[0] + L[1] + 2) >> 2 : (3 * L[0] + L[1] + 2) >> 2);
        for (int y = 1; y < 7; y++) LF[y] = (uint8_t)((L[y - 1] + 2 * L[y] + L[y + 1] + 2) >> 2);
        LF[7] = (uint8_t)((L[6] + 3 * L[7] + 2) >> 2);
    }
    pred_nxn(dst, stride, 8, mode, TF, LF, avail);
}

/* Plane prediction (8.3.3.4 for n = 16, 8.3.4.4 for n = 8 chroma 4:2:0). */
static void pred_plane(uint8_t *dst, int stride, int n) {
    const uint8_t *top = dst - stride, *left = dst - 1;
    int half = n / 2, H = 0, V = 0, a, b, c;
    for (int i = 0; i < half; i++) {
        H += (i + 1) * (top[half + i] - top[half - 2 - i]);     /* top[-1] is p[-1, -1] */
        V += (i + 1) * (left[(half + i) * stride] - left[(half - 2 - i) * stride]);
    }
    a = 16 * (left[(n - 1) * stride] + top[n - 1]);
    if (n == 16) {
        b = (5 * H + 32) >> 6;
        c = (5 * V + 32) >> 6;
    } else {
        b = (34 * H + 32) >> 6;
        c = (34 * V + 32) >> 6;
    }
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++)
            dst[y * stride + x] = (uint8_t)h264_clip_u8((a + b * (x - half + 1) + c * (y - half + 1) + 16) >> 5);
}

/* 8.3.3: Intra16x16PredMode 0 vertical, 1 horizontal, 2 DC, 3 plane */
void h264_intra16x16_pred(uint8_t *dst, int stride, int mode, int avail) {
    int x, y;
    switch (mode) {
    case 0:
        for (y = 0; y < 16; y++) memcpy(dst + y * stride, dst - stride, 16);
        break;
    case 1:
        for (y = 0; y < 16; y++) memset(dst + y * stride, dst[y * stride - 1], 16);
        break;
    case 2: {
        int sum = 0, dc;
        if (avail & AV_TOP) for (x = 0; x < 16; x++) sum += dst[x - stride];
        if (avail & AV_LEFT) for (y = 0; y < 16; y++) sum += dst[y * stride - 1];
        if ((avail & (AV_TOP | AV_LEFT)) == (AV_TOP | AV_LEFT)) dc = (sum + 16) >> 5;
        else if (avail & (AV_TOP | AV_LEFT)) dc = (sum + 8) >> 4;
        else dc = 128;
        for (y = 0; y < 16; y++) memset(dst + y * stride, dc, 16);
        break;
    }
    default:
        pred_plane(dst, stride, 16);
        break;
    }
}

/* 8.3.4: intra_chroma_pred_mode 0 DC, 1 horizontal, 2 vertical, 3 plane
 * on one 8x8 chroma block (4:2:0). */
void h264_intra_chroma_pred(uint8_t *dst, int stride, int mode, int avail) {
    int x, y;
    switch (mode) {
    case 0:
        /* 8.3.4.1 to 8.3.4.3: each 4x4 block has its own DC; the blocks at
         * the top-right and bottom-left prefer one edge. */
        for (int b = 0; b < 4; b++) {
            int xo = (b & 1) * 4, yo = (b >> 1) * 4, st = 0, sl = 0, dc;
            int top = (avail & AV_TOP) != 0, left = (avail & AV_LEFT) != 0;
            if (top) for (x = 0; x < 4; x++) st += dst[xo + x - stride];
            if (left) for (y = 0; y < 4; y++) sl += dst[(yo + y) * stride - 1];
            if (b == 1) {
                if (top) left = 0;
            } else if (b == 2) {
                if (left) top = 0;
            }
            if (top && left) dc = (st + sl + 4) >> 3;
            else if (top) dc = (st + 2) >> 2;
            else if (left) dc = (sl + 2) >> 2;
            else dc = 128;
            for (y = 0; y < 4; y++) memset(dst + (yo + y) * stride + xo, dc, 4);
        }
        break;
    case 1:
        for (y = 0; y < 8; y++) memset(dst + y * stride, dst[y * stride - 1], 8);
        break;
    case 2:
        for (y = 0; y < 8; y++) memcpy(dst + y * stride, dst - stride, 8);
        break;
    default:
        pred_plane(dst, stride, 8);
        break;
    }
}
