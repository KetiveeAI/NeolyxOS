/*
 * NXH264 - in-loop deblocking filter (8.7)
 *
 * Runs over the whole picture after all its slices are decoded, one
 * macroblock at a time in raster order: vertical edges left to right,
 * then horizontal edges top to bottom. Each macroblock carries the
 * filter parameters of its slice.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "h264_internal.h"

static inline int mv_far(const int16_t *a, const int16_t *b) {
    return h264_abs(a[0] - b[0]) >= 4 || h264_abs(a[1] - b[1]) >= 4;
}

/* bS between two inter coded 4x4 blocks without coefficients (8.7.2.1):
 * 1 when they use different reference pictures, a different number of
 * vectors, or vectors that differ by a full sample or more; else 0.
 * (xq, yq) and (xp, yp) are block positions in the picture. */
static int bs_motion(const h264_pic_t *p, int xq, int yq, int xp, int yp) {
    int w4 = p->mb_w * 4, w8 = p->mb_w * 2;
    int iq = yq * w4 + xq, ip = yp * w4 + xp;
    int bq = (yq >> 1) * w8 + (xq >> 1), bp = (yp >> 1) * w8 + (xp >> 1);
    int q0 = p->ref_slot[0][bq], q1 = p->ref_slot[1][bq];
    int p0 = p->ref_slot[0][bp], p1 = p->ref_slot[1][bp];

    if (!((q0 == p0 && q1 == p1) || (q0 == p1 && q1 == p0))) return 1;
    if (q0 != q1) {
        if (q0 == p0)
            return (q0 >= 0 && mv_far(p->mv[0][iq], p->mv[0][ip])) || (q1 >= 0 && mv_far(p->mv[1][iq], p->mv[1][ip]));
        return (q0 >= 0 && mv_far(p->mv[0][iq], p->mv[1][ip])) || (q1 >= 0 && mv_far(p->mv[1][iq], p->mv[0][ip]));
    }
    if (q0 < 0) return 0;
    /* both vectors of both blocks point into the same picture */
    return (mv_far(p->mv[0][iq], p->mv[0][ip]) || mv_far(p->mv[1][iq], p->mv[1][ip])) &&
           (mv_far(p->mv[0][iq], p->mv[1][ip]) || mv_far(p->mv[1][iq], p->mv[0][ip]));
}

/* Filter one line of samples across an edge; pix points at q0 and `step`
 * is the distance between samples across the edge (8.7.2.3, 8.7.2.4). */
static inline void filter_luma(uint8_t *pix, int step, int bs, int alpha, int beta, int tc0) {
    int p0 = pix[-step], p1 = pix[-2 * step], p2 = pix[-3 * step];
    int q0 = pix[0], q1 = pix[step], q2 = pix[2 * step];
    int ap, aq;
    if (h264_abs(p0 - q0) >= alpha || h264_abs(p1 - p0) >= beta || h264_abs(q1 - q0) >= beta) return;
    ap = h264_abs(p2 - p0);
    aq = h264_abs(q2 - q0);
    if (bs < 4) {
        int tc = tc0 + (ap < beta) + (aq < beta);
        int delta = h264_clip3(-tc, tc, (((q0 - p0) * 4) + (p1 - q1) + 4) >> 3);
        pix[-step] = (uint8_t)h264_clip_u8(p0 + delta);
        pix[0] = (uint8_t)h264_clip_u8(q0 - delta);
        if (ap < beta) pix[-2 * step] = (uint8_t)(p1 + h264_clip3(-tc0, tc0, (p2 + ((p0 + q0 + 1) >> 1) - 2 * p1) >> 1));
        if (aq < beta) pix[step] = (uint8_t)(q1 + h264_clip3(-tc0, tc0, (q2 + ((p0 + q0 + 1) >> 1) - 2 * q1) >> 1));
    } else {
        int strong = h264_abs(p0 - q0) < ((alpha >> 2) + 2);
        if (strong && ap < beta) {
            int p3 = pix[-4 * step];
            pix[-step] = (uint8_t)((p2 + 2 * p1 + 2 * p0 + 2 * q0 + q1 + 4) >> 3);
            pix[-2 * step] = (uint8_t)((p2 + p1 + p0 + q0 + 2) >> 2);
            pix[-3 * step] = (uint8_t)((2 * p3 + 3 * p2 + p1 + p0 + q0 + 4) >> 3);
        } else {
            pix[-step] = (uint8_t)((2 * p1 + p0 + q1 + 2) >> 2);
        }
        if (strong && aq < beta) {
            int q3 = pix[3 * step];
            pix[0] = (uint8_t)((p1 + 2 * p0 + 2 * q0 + 2 * q1 + q2 + 4) >> 3);
            pix[step] = (uint8_t)((p0 + q0 + q1 + q2 + 2) >> 2);
            pix[2 * step] = (uint8_t)((2 * q3 + 3 * q2 + q1 + q0 + p0 + 4) >> 3);
        } else {
            pix[0] = (uint8_t)((2 * q1 + q0 + p1 + 2) >> 2);
        }
    }
}

static inline void filter_chroma(uint8_t *pix, int step, int bs, int alpha, int beta, int tc0) {
    int p0 = pix[-step], p1 = pix[-2 * step], q0 = pix[0], q1 = pix[step];
    if (h264_abs(p0 - q0) >= alpha || h264_abs(p1 - p0) >= beta || h264_abs(q1 - q0) >= beta) return;
    if (bs < 4) {
        int tc = tc0 + 1;
        int delta = h264_clip3(-tc, tc, (((q0 - p0) * 4) + (p1 - q1) + 4) >> 3);
        pix[-step] = (uint8_t)h264_clip_u8(p0 + delta);
        pix[0] = (uint8_t)h264_clip_u8(q0 - delta);
    } else {
        pix[-step] = (uint8_t)((2 * p1 + p0 + q1 + 2) >> 2);
        pix[0] = (uint8_t)((2 * q1 + q0 + p1 + 2) >> 2);
    }
}

/* One 16-sample luma edge. `along` steps along the edge, `across` over
 * it; bs[i] applies to samples 4 * i .. 4 * i + 3. */
static void edge_luma(uint8_t *pix, int along, int across, const uint8_t bs[4], int qp, int oa, int ob) {
    int ia = h264_clip3(0, 51, qp + oa), ib = h264_clip3(0, 51, qp + ob);
    int alpha = h264_alpha[ia], beta = h264_beta[ib];
    if (alpha == 0 || beta == 0) return;
    for (int i = 0; i < 4; i++, pix += 4 * along) {
        int tc0;
        if (!bs[i]) continue;
        tc0 = bs[i] < 4 ? h264_tc0[ia][bs[i] - 1] : 0;
        for (int k = 0; k < 4; k++) filter_luma(pix + k * along, across, bs[i], alpha, beta, tc0);
    }
}

/* One 8-sample chroma edge; bs[i] applies to samples 2 * i and 2 * i + 1. */
static void edge_chroma(uint8_t *pix, int along, int across, const uint8_t bs[4], int qp, int oa, int ob) {
    int ia = h264_clip3(0, 51, qp + oa), ib = h264_clip3(0, 51, qp + ob);
    int alpha = h264_alpha[ia], beta = h264_beta[ib];
    if (alpha == 0 || beta == 0) return;
    for (int i = 0; i < 4; i++, pix += 2 * along) {
        int tc0;
        if (!bs[i]) continue;
        tc0 = bs[i] < 4 ? h264_tc0[ia][bs[i] - 1] : 0;
        filter_chroma(pix, across, bs[i], alpha, beta, tc0);
        filter_chroma(pix + along, across, bs[i], alpha, beta, tc0);
    }
}

void h264_deblock_picture(nxh264_t *d) {
    h264_pic_t *p = d->cur;
    int mb_w = d->mb_w, mb_h = d->mb_h;

    for (int my = 0; my < mb_h; my++)
        for (int mx = 0; mx < mb_w; mx++) {
            const h264_mb_t *m = &d->mbs[my * mb_w + mx];
            int intra = m->flags & H264_MBF_INTRA, t8 = m->flags & H264_MBF_T8;
            uint8_t *y = p->plane[0] + (size_t)(my * 16) * (size_t)p->stride[0] + (size_t)(mx * 16);
            uint8_t *c[2];
            if (m->dbk_idc == 1) continue;
            c[0] = p->plane[1] + (size_t)(my * 8) * (size_t)p->stride[1] + (size_t)(mx * 8);
            c[1] = p->plane[2] + (size_t)(my * 8) * (size_t)p->stride[2] + (size_t)(mx * 8);

            for (int dir = 0; dir < 2; dir++) {         /* 0: vertical edges, 1: horizontal edges */
                int along = dir ? 1 : p->stride[0], across = dir ? p->stride[0] : 1;
                for (int e = 0; e < 4; e++) {
                    const h264_mb_t *n = m;             /* macroblock of the p samples */
                    uint8_t bs[4];
                    int any = 0, qp;
                    if (e == 0) {
                        /* filterLeftMbEdgeFlag / filterTopMbEdgeFlag (8.7) */
                        if ((dir ? my : mx) == 0) continue;
                        n = dir ? m - mb_w : m - 1;
                        if (m->dbk_idc == 2 && n->slice_num != m->slice_num) continue;
                    } else if (t8 && (e & 1)) {
                        continue;                       /* no transform edge inside an 8x8 block */
                    }
                    for (int i = 0; i < 4; i++) {
                        /* 4x4 blocks on the q and p side of this part of the edge */
                        int xq = dir ? i : e, yq = dir ? e : i;
                        int xp = dir ? i : (e ? e - 1 : 3), yp = dir ? (e ? e - 1 : 3) : i;
                        int b;
                        if (intra || (n->flags & H264_MBF_INTRA)) b = e == 0 ? 4 : 3;
                        else if ((m->coded >> (yq * 4 + xq) & 1) || (n->coded >> (yp * 4 + xp) & 1)) b = 2;
                        else
                            b = bs_motion(p, mx * 4 + xq, my * 4 + yq, (dir || e ? mx : mx - 1) * 4 + xp,
                                          (!dir || e ? my : my - 1) * 4 + yp);
                        bs[i] = (uint8_t)b;
                        any |= b;
                    }
                    if (!any) continue;
                    qp = (m->qp + n->qp + 1) >> 1;
                    edge_luma(y + e * 4 * across, along, across, bs, qp, m->dbk_a, m->dbk_b);
                    if (!(e & 1)) {
                        /* chroma edges lie on luma edges 0 and 2 (8 luma samples apart) */
                        for (int k = 0; k < 2; k++) {
                            int ca = dir ? 1 : p->stride[k + 1], cx = dir ? p->stride[k + 1] : 1;
                            qp = (m->qpc[k] + n->qpc[k] + 1) >> 1;
                            edge_chroma(c[k] + e * 2 * cx, ca, cx, bs, qp, m->dbk_a, m->dbk_b);
                        }
                    }
                }
            }
        }
}
