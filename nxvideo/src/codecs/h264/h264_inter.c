/*
 * NXH264 - inter prediction (8.4)
 *
 * Motion vector prediction, direct prediction for B slices, fractional
 * sample interpolation and weighted sample prediction.
 *
 * Motion data of the current picture lives in frame-wide arrays (one
 * vector per 4x4 block, one reference index per 8x8 block), so the
 * neighbours of a partition are found by position.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "h264_internal.h"

typedef struct { int avail, ref, mx, my; } nb_t;

/* Motion data of the 4x4 block at (x4, y4) relative to the current
 * macroblock (6.4.11.7 / 6.4.12). Positions to the right of the macroblock
 * at or below its top row are never available. A neighbour that is intra
 * coded or does not use this list has ref -1 and a zero vector. */
static void nb_get(const nxh264_t *d, int list, int x4, int y4, nb_t *o) {
    const h264_pic_t *p = d->cur;
    const h264_mb_t *m;
    int fx, fy;
    o->avail = 0;
    o->ref = -1;
    o->mx = o->my = 0;
    if (y4 < 0) m = x4 < 0 ? d->mbD : (x4 > 3 ? d->mbC : d->mbB);
    else if (x4 < 0) m = d->mbA;
    else m = x4 > 3 ? NULL : d->mb;
    if (!m) return;
    fx = d->mb_x * 4 + x4;
    fy = d->mb_y * 4 + y4;
    o->avail = 1;
    o->ref = p->ref_idx[list][(fy >> 1) * p->mb_w * 2 + (fx >> 1)];
    if (o->ref >= 0) {
        const int16_t *mv = p->mv[list][fy * p->mb_w * 4 + fx];
        o->mx = mv[0];
        o->my = mv[1];
    }
}

/* 8.4.1.3 with the neighbours of 6.4.11.7. A block to the upper right
 * inside the macroblock is only usable when it precedes the partition in
 * decoding order; otherwise the upper-left neighbour takes its place. */
void h264_mv_pred(nxh264_t *d, int list, int x4, int y4, int w4, int ref, int shape, int mvp[2]) {
    nb_t A, B, C;
    int cx = x4 + w4, cy = y4 - 1, n;
    nb_get(d, list, x4 - 1, y4, &A);
    nb_get(d, list, x4, y4 - 1, &B);
    if (cy >= 0 && (cx > 3 || h264_blk_idx[cy][cx] > h264_blk_idx[y4][x4])) C.avail = 0;
    else nb_get(d, list, cx, cy, &C);
    if (!C.avail) nb_get(d, list, x4 - 1, y4 - 1, &C);
    if (!B.avail && !C.avail && A.avail) {
        B = A;
        C = A;
    }
    /* 8.4.1.3: directional prediction for 16x8 and 8x16 partitions */
    if (shape == 1) {
        if (y4 == 0) { if (B.ref == ref) { mvp[0] = B.mx; mvp[1] = B.my; return; } }
        else if (A.ref == ref) { mvp[0] = A.mx; mvp[1] = A.my; return; }
    } else if (shape == 2) {
        if (x4 == 0) { if (A.ref == ref) { mvp[0] = A.mx; mvp[1] = A.my; return; } }
        else if (C.ref == ref) { mvp[0] = C.mx; mvp[1] = C.my; return; }
    }
    /* 8.4.1.3.1: median, unless exactly one neighbour uses the same reference */
    n = (A.ref == ref) + (B.ref == ref) + (C.ref == ref);
    if (n == 1) {
        const nb_t *s = A.ref == ref ? &A : (B.ref == ref ? &B : &C);
        mvp[0] = s->mx;
        mvp[1] = s->my;
    } else {
        mvp[0] = h264_median(A.mx, B.mx, C.mx);
        mvp[1] = h264_median(A.my, B.my, C.my);
    }
}

/* 8.4.1.1: P_Skip uses a zero vector when a neighbour is missing or does
 * not move relative to reference 0. */
void h264_pskip_mv(nxh264_t *d, int mv[2]) {
    nb_t A, B;
    nb_get(d, 0, -1, 0, &A);
    nb_get(d, 0, 0, -1, &B);
    if (!A.avail || !B.avail || (A.ref == 0 && A.mx == 0 && A.my == 0) ||
        (B.ref == 0 && B.mx == 0 && B.my == 0)) {
        mv[0] = mv[1] = 0;
        return;
    }
    h264_mv_pred(d, 0, 0, 0, 4, 0, 0, mv);
}

void h264_fill_mv(nxh264_t *d, int list, int x4, int y4, int w4, int h4, int mvx, int mvy) {
    h264_pic_t *p = d->cur;
    int16_t (*mv)[2] = p->mv[list] + (d->mb_y * 4 + y4) * p->mb_w * 4 + d->mb_x * 4 + x4;
    for (int y = 0; y < h4; y++, mv += p->mb_w * 4)
        for (int x = 0; x < w4; x++) {
            mv[x][0] = (int16_t)mvx;
            mv[x][1] = (int16_t)mvy;
        }
}

void h264_fill_ref(nxh264_t *d, int list, int x8, int y8, int w8, int h8, int ref) {
    h264_pic_t *p = d->cur;
    int8_t slot = (int8_t)(ref >= 0 ? d->ref[list][ref]->slot : -1);
    for (int y = 0; y < h8; y++)
        for (int x = 0; x < w8; x++) {
            int i = (d->mb_y * 2 + y8 + y) * p->mb_w * 2 + d->mb_x * 2 + x8 + x;
            p->ref_idx[list][i] = (int8_t)ref;
            p->ref_slot[list][i] = slot;
        }
}

/* DistScaleFactor of 8.4.1.2.3 for the current picture between p0 and p1
 * (their picture order counts differ). */
static int dist_scale_factor(const h264_pic_t *cur, const h264_pic_t *p0, const h264_pic_t *p1) {
    int tb = h264_clip3(-128, 127, cur->poc - p0->poc);
    int td = h264_clip3(-128, 127, p1->poc - p0->poc);
    int tx = (16384 + h264_abs(td / 2)) / td;
    return h264_clip3(-1024, 1023, (tb * tx + 32) >> 6);
}

/* Tables that depend on the final reference lists of the slice. */
void h264_inter_slice_setup(nxh264_t *d) {
    const h264_pic_t *cur = d->cur;
    memset(d->col_to_l0, 0, sizeof d->col_to_l0);
    memset(d->td_plain, 1, sizeof d->td_plain);
    memset(d->dist_scale, 0, sizeof d->dist_scale);
    if (d->sh.type != H264_SLICE_B) return;
    /* temporal direct: the lowest refIdxL0 that refers to a given picture */
    for (int i = d->sh.num_ref[0] - 1; i >= 0; i--) d->col_to_l0[d->ref[0][i]->slot] = (int8_t)i;
    for (int i = 0; i < d->sh.num_ref[0]; i++) {
        const h264_pic_t *p0 = d->ref[0][i], *p1 = d->ref[1][0];
        /* 8.4.1.2.3: a long-term picture 0 or a zero distance means the
         * co-located vector is used unscaled */
        if (p0->ref != 2 && p1->poc != p0->poc) {
            d->td_plain[i] = 0;
            d->dist_scale[i] = (int16_t)dist_scale_factor(cur, p0, p1);
        }
        /* 8.4.2.3.1 implicit weights: w1 = DistScaleFactor >> 2, w0 = 64 - w1 */
        for (int j = 0; j < d->sh.num_ref[1]; j++) {
            int w1 = 32;
            p1 = d->ref[1][j];
            if (p0->ref != 2 && p1->ref != 2 && p1->poc != p0->poc) {
                int dsf = dist_scale_factor(cur, p0, p1) >> 2;
                if (dsf >= -64 && dsf <= 128) w1 = dsf;
            }
            d->impl_w1[i][j] = (int16_t)w1;
        }
    }
}

static inline int min_positive(int a, int b) {
    return (a >= 0 && b >= 0) ? h264_min(a, b) : h264_max(a, b);
}

/* 8.4.1.2: derive reference indices and vectors of the 8x8 blocks in
 * `mask` in direct mode and store them. */
void h264_direct_pred(nxh264_t *d, int mask) {
    h264_pic_t *cur = d->cur;
    const h264_pic_t *col = d->ref[1][0];
    int s4 = cur->mb_w * 4, s8 = cur->mb_w * 2;
    int inf = d->asps.direct_8x8_inference;
    int ref[2] = { -1, -1 }, mvp[2][2] = { { 0, 0 }, { 0, 0 } };

    if (d->sh.direct_spatial) {
        /* 8.4.1.2.2: reference indices from the neighbours of the whole
         * macroblock, vectors by the median prediction for a 16x16 block */
        for (int l = 0; l < 2; l++) {
            nb_t A, B, C;
            nb_get(d, l, -1, 0, &A);
            nb_get(d, l, 0, -1, &B);
            nb_get(d, l, 4, -1, &C);
            if (!C.avail) nb_get(d, l, -1, -1, &C);
            ref[l] = min_positive(A.ref, min_positive(B.ref, C.ref));
        }
        if (ref[0] < 0 && ref[1] < 0) {
            ref[0] = ref[1] = 0;
        } else {
            for (int l = 0; l < 2; l++)
                if (ref[l] >= 0) h264_mv_pred(d, l, 0, 0, 4, ref[l], 0, mvp[l]);
        }
    }

    for (int b8 = 0; b8 < 4; b8++) {
        int x8 = b8 & 1, y8 = b8 >> 1;
        if (!(mask >> b8 & 1)) continue;
        for (int k = 0; k < 4; k++) {
            int x4 = x8 * 2 + (k & 1), y4 = y8 * 2 + (k >> 1);
            /* co-located block: the same 4x4 block, or with
             * direct_8x8_inference_flag the corner block of the 8x8 block */
            int cx4 = d->mb_x * 4 + (inf ? x8 * 3 : x4), cy4 = d->mb_y * 4 + (inf ? y8 * 3 : y4);
            int ci4 = cy4 * s4 + cx4, ci8 = (cy4 >> 1) * s8 + (cx4 >> 1);
            int lc = col->ref_idx[0][ci8] >= 0 ? 0 : 1;
            int ref_col = col->ref_idx[lc][ci8];
            int mcx = 0, mcy = 0, mv[2][2];
            if (ref_col >= 0) {
                mcx = col->mv[lc][ci4][0];
                mcy = col->mv[lc][ci4][1];
            }
            if (d->sh.direct_spatial) {
                int col_zero = col->ref == 1 && ref_col == 0 && mcx >= -1 && mcx <= 1 && mcy >= -1 && mcy <= 1;
                for (int l = 0; l < 2; l++) {
                    int zero = ref[l] < 0 || (ref[l] == 0 && col_zero);
                    mv[l][0] = zero ? 0 : mvp[l][0];
                    mv[l][1] = zero ? 0 : mvp[l][1];
                }
                if (k == 0) {
                    h264_fill_ref(d, 0, x8, y8, 1, 1, ref[0]);
                    h264_fill_ref(d, 1, x8, y8, 1, 1, ref[1]);
                }
            } else {
                /* 8.4.1.2.3 temporal direct */
                int r0 = 0;
                if (ref_col >= 0) {
                    int slot = col->ref_slot[lc][ci8];
                    r0 = slot >= 0 && slot < H264_MAX_SLOTS ? d->col_to_l0[slot] : 0;
                }
                if (d->td_plain[r0]) {
                    mv[0][0] = mcx;
                    mv[0][1] = mcy;
                    mv[1][0] = mv[1][1] = 0;
                } else {
                    int dsf = d->dist_scale[r0];
                    mv[0][0] = (dsf * mcx + 128) >> 8;
                    mv[0][1] = (dsf * mcy + 128) >> 8;
                    mv[1][0] = mv[0][0] - mcx;
                    mv[1][1] = mv[0][1] - mcy;
                }
                if (k == 0) {
                    h264_fill_ref(d, 0, x8, y8, 1, 1, r0);
                    h264_fill_ref(d, 1, x8, y8, 1, 1, 0);
                }
            }
            h264_fill_mv(d, 0, x4, y4, 1, 1, mv[0][0], mv[0][1]);
            h264_fill_mv(d, 1, x4, y4, 1, 1, mv[1][0], mv[1][1]);
        }
    }
}

/* ------------------------------------------------- fractional interpolation */

#define TAP6(a, b, c, e, f, g) ((a) - 5 * (b) + 20 * (c) + 20 * (e) - 5 * (f) + (g))

/* 8.4.2.2.1: half-sample positions b (horizontal), h (vertical) and j
 * (both), each into a w x h block with stride 16. */
static void hpel_h(uint8_t *dst, const uint8_t *src, int ss, int w, int h) {
    for (int y = 0; y < h; y++, src += ss, dst += 16)
        for (int x = 0; x < w; x++)
            dst[x] = (uint8_t)h264_clip_u8((TAP6(src[x - 2], src[x - 1], src[x], src[x + 1], src[x + 2], src[x + 3]) + 16) >> 5);
}

static void hpel_v(uint8_t *dst, const uint8_t *src, int ss, int w, int h) {
    for (int y = 0; y < h; y++, src += ss, dst += 16)
        for (int x = 0; x < w; x++)
            dst[x] = (uint8_t)h264_clip_u8((TAP6(src[x - 2 * ss], src[x - ss], src[x], src[x + ss], src[x + 2 * ss],
                                                 src[x + 3 * ss]) + 16) >> 5);
}

static void hpel_hv(uint8_t *dst, const uint8_t *src, int ss, int w, int h) {
    int16_t tmp[21 * 16];
    const uint8_t *s = src - 2 * ss;
    for (int y = 0; y < h + 5; y++, s += ss)
        for (int x = 0; x < w; x++)
            tmp[y * 16 + x] = (int16_t)TAP6(s[x - 2], s[x - 1], s[x], s[x + 1], s[x + 2], s[x + 3]);
    for (int y = 0; y < h; y++, dst += 16)
        for (int x = 0; x < w; x++) {
            const int16_t *t = tmp + y * 16 + x;
            dst[x] = (uint8_t)h264_clip_u8((TAP6(t[0], t[16], t[32], t[48], t[64], t[80]) + 512) >> 10);
        }
}

static void avg_into(uint8_t *dst, int ds, const uint8_t *a, int as, const uint8_t *b, int bs, int w, int h) {
    for (int y = 0; y < h; y++, dst += ds, a += as, b += bs)
        for (int x = 0; x < w; x++) dst[x] = (uint8_t)((a[x] + b[x] + 1) >> 1);
}

static void copy_block(uint8_t *dst, int ds, const uint8_t *src, int ss, int w, int h) {
    for (int y = 0; y < h; y++, dst += ds, src += ss) memcpy(dst, src, (size_t)w);
}

/* Luma prediction of a w x h block whose top-left sample is (x, y) in the
 * current picture, from `ref` displaced by a quarter-sample vector.
 * Samples outside the reference picture repeat its border (8.4.2.2.1). */
static void mc_luma(const h264_pic_t *ref, int x, int y, int w, int h, int mvx, int mvy, uint8_t *dst, int ds) {
    int dx = mvx & 3, dy = mvy & 3;
    int ix = x + (mvx >> 2), iy = y + (mvy >> 2);
    int pw = ref->mb_w * 16, ph = ref->mb_h * 16, ss = ref->stride[0];
    const uint8_t *src;
    uint8_t ebuf[21 * 21], t0[16 * 16], t1[16 * 16];

    if (ix >= 2 && iy >= 2 && ix + w + 3 <= pw && iy + h + 3 <= ph) {
        src = ref->plane[0] + (size_t)iy * (size_t)ss + (size_t)ix;
    } else {
        for (int j = 0; j < h + 5; j++) {
            const uint8_t *row = ref->plane[0] + (size_t)h264_clip3(0, ph - 1, iy - 2 + j) * (size_t)ss;
            for (int i = 0; i < w + 5; i++) ebuf[j * 21 + i] = row[h264_clip3(0, pw - 1, ix - 2 + i)];
        }
        src = ebuf + 2 * 21 + 2;
        ss = 21;
    }

    /* Figure 8-4: G is the integer sample; a..s are the fractional positions */
    if (!dx && !dy) {
        copy_block(dst, ds, src, ss, w, h);
    } else if (!dy) {
        hpel_h(t0, src, ss, w, h);                                      /* b */
        if (dx == 2) copy_block(dst, ds, t0, 16, w, h);
        else avg_into(dst, ds, t0, 16, src + (dx == 3), ss, w, h);      /* a, c */
    } else if (!dx) {
        hpel_v(t0, src, ss, w, h);                                      /* h */
        if (dy == 2) copy_block(dst, ds, t0, 16, w, h);
        else avg_into(dst, ds, t0, 16, src + (dy == 3 ? ss : 0), ss, w, h);    /* d, n */
    } else if (dx == 2 && dy == 2) {
        hpel_hv(t0, src, ss, w, h);                                     /* j */
        copy_block(dst, ds, t0, 16, w, h);
    } else if (dx == 2) {
        hpel_hv(t0, src, ss, w, h);
        hpel_h(t1, src + (dy == 3 ? ss : 0), ss, w, h);                 /* b or s */
        avg_into(dst, ds, t0, 16, t1, 16, w, h);                        /* f, q */
    } else if (dy == 2) {
        hpel_hv(t0, src, ss, w, h);
        hpel_v(t1, src + (dx == 3), ss, w, h);                          /* h or m */
        avg_into(dst, ds, t0, 16, t1, 16, w, h);                        /* i, k */
    } else {
        hpel_h(t0, src + (dy == 3 ? ss : 0), ss, w, h);
        hpel_v(t1, src + (dx == 3), ss, w, h);
        avg_into(dst, ds, t0, 16, t1, 16, w, h);                        /* e, g, p, r */
    }
}

/* 8.4.2.2.2: chroma prediction, bilinear with eighth-sample weights
 * (4:2:0: the chroma vector is the luma vector). (x, y), w and h are in
 * chroma samples. */
static void mc_chroma(const h264_pic_t *ref, int c, int x, int y, int w, int h, int mvx, int mvy, uint8_t *dst, int ds) {
    int xf = mvx & 7, yf = mvy & 7;
    int ix = x + (mvx >> 3), iy = y + (mvy >> 3);
    int pw = ref->mb_w * 8, ph = ref->mb_h * 8, ss = ref->stride[c];
    const uint8_t *src;
    uint8_t ebuf[9 * 9];

    if (ix >= 0 && iy >= 0 && ix + w + 1 <= pw && iy + h + 1 <= ph) {
        src = ref->plane[c] + (size_t)iy * (size_t)ss + (size_t)ix;
    } else {
        for (int j = 0; j < h + 1; j++) {
            const uint8_t *row = ref->plane[c] + (size_t)h264_clip3(0, ph - 1, iy + j) * (size_t)ss;
            for (int i = 0; i < w + 1; i++) ebuf[j * 9 + i] = row[h264_clip3(0, pw - 1, ix + i)];
        }
        src = ebuf;
        ss = 9;
    }
    {
        int wa = (8 - xf) * (8 - yf), wb = xf * (8 - yf), wc = (8 - xf) * yf, wd = xf * yf;
        for (int j = 0; j < h; j++, src += ss, dst += ds)
            for (int i = 0; i < w; i++)
                dst[i] = (uint8_t)((wa * src[i] + wb * src[i + 1] + wc * src[i + ss] + wd * src[i + ss + 1] + 32) >> 6);
    }
}

/* 8.4.2.3: combine the predictions of the two lists into dst.
 * p0 / p1 have stride 16; either may be NULL (list not used). */
static void weight_store(const nxh264_t *d, uint8_t *dst, int ds, const uint8_t *p0, const uint8_t *p1,
                         int w, int h, int comp, int r0, int r1) {
    const h264_slice_hdr_t *sh = &d->sh;
    if (p0 && p1) {
        int w0, w1, o, logwd;
        if (sh->wp_mode == 1) {
            logwd = comp ? sh->chroma_log2_denom : sh->luma_log2_denom;
            w0 = comp ? sh->cw[0][r0][comp - 1] : sh->lw[0][r0];
            w1 = comp ? sh->cw[1][r1][comp - 1] : sh->lw[1][r1];
            o = ((comp ? sh->co[0][r0][comp - 1] : sh->lo[0][r0]) + (comp ? sh->co[1][r1][comp - 1] : sh->lo[1][r1]) + 1) >> 1;
        } else if (sh->wp_mode == 2) {
            logwd = 5;
            w1 = d->impl_w1[r0][r1];
            w0 = 64 - w1;
            o = 0;
        } else {
            avg_into(dst, ds, p0, 16, p1, 16, w, h);
            return;
        }
        for (int y = 0; y < h; y++, dst += ds, p0 += 16, p1 += 16)
            for (int x = 0; x < w; x++)
                dst[x] = (uint8_t)h264_clip_u8(((p0[x] * w0 + p1[x] * w1 + (1 << logwd)) >> (logwd + 1)) + o);
    } else {
        const uint8_t *p = p0 ? p0 : p1;
        int l = p0 ? 0 : 1, r = p0 ? r0 : r1;
        int wt, o, logwd;
        if (sh->wp_mode != 1) {
            copy_block(dst, ds, p, 16, w, h);
            return;
        }
        logwd = comp ? sh->chroma_log2_denom : sh->luma_log2_denom;
        wt = comp ? sh->cw[l][r][comp - 1] : sh->lw[l][r];
        o = comp ? sh->co[l][r][comp - 1] : sh->lo[l][r];
        for (int y = 0; y < h; y++, dst += ds, p += 16)
            for (int x = 0; x < w; x++) {
                int v = logwd >= 1 ? ((p[x] * wt + (1 << (logwd - 1))) >> logwd) + o : p[x] * wt + o;
                dst[x] = (uint8_t)h264_clip_u8(v);
            }
    }
}

void h264_mc_block(nxh264_t *d, int x, int y, int w, int h) {
    h264_pic_t *cur = d->cur;
    int fx4 = d->mb_x * 4 + (x >> 2), fy4 = d->mb_y * 4 + (y >> 2);
    int i4 = fy4 * cur->mb_w * 4 + fx4, i8 = (fy4 >> 1) * cur->mb_w * 2 + (fx4 >> 1);
    int px = d->mb_x * 16 + x, py = d->mb_y * 16 + y;
    int r[2];
    uint8_t *dy = cur->plane[0] + (size_t)py * (size_t)cur->stride[0] + (size_t)px;
    uint8_t *dc[2];
    uint8_t ty[2][16 * 16], tc[2][2][16 * 8];
    int n = 0;

    dc[0] = cur->plane[1] + (size_t)(py >> 1) * (size_t)cur->stride[1] + (size_t)(px >> 1);
    dc[1] = cur->plane[2] + (size_t)(py >> 1) * (size_t)cur->stride[2] + (size_t)(px >> 1);
    for (int l = 0; l < 2; l++) {
        r[l] = cur->ref_idx[l][i8];
        if (r[l] >= d->sh.num_ref[l]) r[l] = 0;     /* cannot happen: indices are checked when parsed */
        if (r[l] >= 0) n++;
    }
    if (n == 0) {
        /* no prediction at all (cannot happen in a valid macroblock): mid grey */
        for (int j = 0; j < h; j++) memset(dy + (size_t)j * (size_t)cur->stride[0], 128, (size_t)w);
        for (int c = 0; c < 2; c++)
            for (int j = 0; j < h / 2; j++) memset(dc[c] + (size_t)j * (size_t)cur->stride[c + 1], 128, (size_t)(w / 2));
        return;
    }
    if (n == 1 && d->sh.wp_mode != 1) {
        /* one list, default weights: predict straight into the picture */
        int l = r[0] >= 0 ? 0 : 1;
        const h264_pic_t *ref = d->ref[l][r[l]];
        const int16_t *mv = cur->mv[l][i4];
        mc_luma(ref, px, py, w, h, mv[0], mv[1], dy, cur->stride[0]);
        mc_chroma(ref, 1, px >> 1, py >> 1, w >> 1, h >> 1, mv[0], mv[1], dc[0], cur->stride[1]);
        mc_chroma(ref, 2, px >> 1, py >> 1, w >> 1, h >> 1, mv[0], mv[1], dc[1], cur->stride[2]);
        return;
    }
    for (int l = 0; l < 2; l++) {
        const h264_pic_t *ref;
        const int16_t *mv;
        if (r[l] < 0) continue;
        ref = d->ref[l][r[l]];
        mv = cur->mv[l][i4];
        mc_luma(ref, px, py, w, h, mv[0], mv[1], ty[l], 16);
        mc_chroma(ref, 1, px >> 1, py >> 1, w >> 1, h >> 1, mv[0], mv[1], tc[l][0], 16);
        mc_chroma(ref, 2, px >> 1, py >> 1, w >> 1, h >> 1, mv[0], mv[1], tc[l][1], 16);
    }
    weight_store(d, dy, cur->stride[0], r[0] >= 0 ? ty[0] : NULL, r[1] >= 0 ? ty[1] : NULL, w, h, 0, r[0], r[1]);
    for (int c = 0; c < 2; c++)
        weight_store(d, dc[c], cur->stride[c + 1], r[0] >= 0 ? tc[0][c] : NULL, r[1] >= 0 ? tc[1][c] : NULL,
                     w >> 1, h >> 1, c + 1, r[0], r[1]);
}
