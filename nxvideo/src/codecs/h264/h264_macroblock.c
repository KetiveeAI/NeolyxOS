/*
 * NXH264 - macroblock layer: syntax (7.3.5) and reconstruction
 *
 * One macroblock is parsed with CAVLC or CABAC, its residual is scaled
 * while it is read, and the macroblock is reconstructed straight into the
 * current picture (intra prediction or motion compensation plus the
 * inverse transforms). Deblocking runs later on the whole picture.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "h264_internal.h"

static inline int16_t clamp16(int64_t v) {
    return (int16_t)(v < -32768 ? -32768 : (v > 32767 ? 32767 : v));
}

/* 8.5.12.1: scaling of a 4x4 block coefficient. A conforming stream never
 * leaves the 16-bit range; the clamp only keeps damaged data harmless. */
static inline int16_t dq4(int32_t level, int ls, int qp) {
    int64_t v = (int64_t)level * ls;
    if (qp >= 24) v *= (int64_t)1 << (qp / 6 - 4);
    else v = (v + ((int64_t)1 << (3 - qp / 6))) >> (4 - qp / 6);
    return clamp16(v);
}

/* 8.5.13.1: scaling of an 8x8 block coefficient */
static inline int16_t dq8(int32_t level, int ls, int qp) {
    int64_t v = (int64_t)level * ls;
    if (qp >= 36) v *= (int64_t)1 << (qp / 6 - 6);
    else v = (v + ((int64_t)1 << (5 - qp / 6))) >> (6 - qp / 6);
    return clamp16(v);
}

void h264_mb_begin(nxh264_t *d, int addr) {
    h264_mb_t *m = &d->mbs[addr];
    h264_pic_t *p = d->cur;
    uint32_t sn = d->slice_num;
    int x = addr % d->mb_w, y = addr / d->mb_w;

    d->mb_addr = addr;
    d->mb_x = x;
    d->mb_y = y;
    d->mb = m;
    /* 6.4.9: a neighbour is available when it belongs to the same slice
     * (it then precedes this macroblock in decoding order) */
    d->mbA = (x > 0 && m[-1].slice_num == sn) ? m - 1 : NULL;
    d->mbB = (y > 0 && m[-d->mb_w].slice_num == sn) ? m - d->mb_w : NULL;
    d->mbC = (y > 0 && x + 1 < d->mb_w && m[1 - d->mb_w].slice_num == sn) ? m + 1 - d->mb_w : NULL;
    d->mbD = (y > 0 && x > 0 && m[-1 - d->mb_w].slice_num == sn) ? m - 1 - d->mb_w : NULL;

    memset(m, 0, sizeof *m);
    m->slice_num = sn;
    m->dbk_idc = (int8_t)d->sh.dbk_idc;
    m->dbk_a = (int8_t)d->sh.dbk_a;
    m->dbk_b = (int8_t)d->sh.dbk_b;
    memset(m->imode, 2, sizeof m->imode);
    for (int l = 0; l < 2; l++)
        for (int j = 0; j < 2; j++) {
            int i = (y * 2 + j) * p->mb_w * 2 + x * 2;
            p->ref_idx[l][i] = p->ref_idx[l][i + 1] = -1;
            p->ref_slot[l][i] = p->ref_slot[l][i + 1] = -1;
        }
    d->mbs_decoded++;
}

static inline void set_qp(nxh264_t *d, h264_mb_t *m, int qp) {
    m->qp = (int8_t)qp;
    m->qpc[0] = d->qpc_tab[0][qp];
    m->qpc[1] = d->qpc_tab[1][qp];
}

/* Neighbours usable for intra prediction: with constrained_intra_pred_flag
 * inter coded neighbours do not count (8.3.1.2, 8.3.2.2, 8.3.3, 8.3.4). */
static int intra_avail(const nxh264_t *d) {
    int cip = d->apps.constrained_intra_pred, a = 0;
    if (d->mbA && (!cip || (d->mbA->flags & H264_MBF_INTRA))) a |= 1;
    if (d->mbB && (!cip || (d->mbB->flags & H264_MBF_INTRA))) a |= 2;
    if (d->mbC && (!cip || (d->mbC->flags & H264_MBF_INTRA))) a |= 4;
    if (d->mbD && (!cip || (d->mbD->flags & H264_MBF_INTRA))) a |= 8;
    return a;
}

/* ------------------------------------------------------------------ residual */

/* 9.2.1: nC from the coefficient counts of the blocks to the left and above */
static int nc_from(int na, int nb) {
    if (na >= 0 && nb >= 0) return (na + nb + 1) >> 1;
    return na >= 0 ? na : (nb >= 0 ? nb : 0);
}

static int luma_nc(const nxh264_t *d, int x, int y) {
    const h264_mb_t *m = d->mb;
    int na = x > 0 ? m->nnz[y * 4 + x - 1] : (d->mbA ? d->mbA->nnz[y * 4 + 3] : -1);
    int nb = y > 0 ? m->nnz[(y - 1) * 4 + x] : (d->mbB ? d->mbB->nnz[12 + x] : -1);
    return nc_from(na, nb);
}

static int chroma_nc(const nxh264_t *d, int c, int x, int y) {
    const h264_mb_t *m = d->mb;
    int base = 16 + c * 4;
    int na = x > 0 ? m->nnz[base + y * 2] : (d->mbA ? d->mbA->nnz[base + y * 2 + 1] : -1);
    int nb = y > 0 ? m->nnz[base + x] : (d->mbB ? d->mbB->nnz[base + 2 + x] : -1);
    return nc_from(na, nb);
}

/* 9.3.3.1.1.9: coded_block_flag of a neighbouring block; a missing
 * neighbour counts as coded for intra macroblocks and as not coded
 * otherwise. */
static inline int nb_cbf(const h264_mb_t *n, int bit, int intra) {
    return n ? (int)(n->cbf >> bit & 1) : intra;
}

static int luma_cbf_inc(const nxh264_t *d, int x, int y) {
    const h264_mb_t *m = d->mb;
    int intra = m->flags & H264_MBF_INTRA;
    int a = x > 0 ? (int)(m->cbf >> (y * 4 + x - 1) & 1) : nb_cbf(d->mbA, y * 4 + 3, intra);
    int b = y > 0 ? (int)(m->cbf >> ((y - 1) * 4 + x) & 1) : nb_cbf(d->mbB, 12 + x, intra);
    return a + 2 * b;
}

static int chroma_ac_cbf_inc(const nxh264_t *d, int c, int x, int y) {
    const h264_mb_t *m = d->mb;
    int intra = m->flags & H264_MBF_INTRA, base = H264_CBF_CHROMA_AC + c * 4;
    int a = x > 0 ? (int)(m->cbf >> (base + y * 2) & 1) : nb_cbf(d->mbA, base + y * 2 + 1, intra);
    int b = y > 0 ? (int)(m->cbf >> (base + x) & 1) : nb_cbf(d->mbB, base + 2 + x, intra);
    return a + 2 * b;
}

static int dc_cbf_inc(const nxh264_t *d, int bit) {
    int intra = d->mb->flags & H264_MBF_INTRA;
    return nb_cbf(d->mbA, bit, intra) + 2 * nb_cbf(d->mbB, bit, intra);
}

/* residual() of 7.3.5.3: parse every coded block, scale it (8.5.9 and
 * following) and leave it in d->luma / d->chroma. d->luma_nz and
 * d->chroma_nz say which blocks need an inverse transform. */
static int parse_residual(nxh264_t *d, int i16, int t8, int cbp) {
    h264_mb_t *m = d->mb;
    const h264_coefs_t *co = &d->coefs;
    int cabac = d->apps.cabac, intra = (m->flags & H264_MBF_INTRA) != 0;
    int qp = m->qp, n;

    memset(d->luma, 0, sizeof d->luma);
    memset(d->chroma, 0, sizeof d->chroma);
    d->luma_nz = 0;
    d->chroma_nz[0] = d->chroma_nz[1] = 0;

    if (i16) {
        n = cabac ? h264_cabac_residual(d, 0, dc_cbf_inc(d, H264_CBF_LUMA_DC), 16)
                  : h264_cavlc_residual(d, luma_nc(d, 0, 0), 16);
        if (n < 0) return n;
        if (n) {
            int32_t dc[16];
            memset(dc, 0, sizeof dc);
            m->cbf |= 1u << H264_CBF_LUMA_DC;
            for (int k = 0; k < n; k++) dc[h264_zigzag4[co->idx[k]]] = co->level[k];
            h264_luma_dc_dequant(d->luma, dc, qp, d->ls4[0][qp % 6][0]);
            for (int b = 0; b < 16; b++)
                if (d->luma[b * 16]) d->luma_nz |= 1u << b;
        }
    }

    for (int b8 = 0; b8 < 4; b8++) {
        int any = 0;
        if (!(cbp >> b8 & 1)) continue;
        if (t8 && cabac) {
            const uint16_t *ls = d->ls8[intra ? 0 : 1][qp % 6];
            int16_t *blk = d->luma + b8 * 64;
            n = h264_cabac_residual(d, 5, 0, 64);
            if (n < 0) return n;
            for (int k = 0; k < n; k++) {
                int pos = h264_zigzag8[co->idx[k]];
                blk[pos] = dq8(co->level[k], ls[pos], qp);
            }
            for (int i4 = 0; i4 < 4; i4++) {
                int b = b8 * 4 + i4, r = h264_blk_y[b] * 4 + h264_blk_x[b];
                m->nnz[r] = (uint8_t)n;
                /* 7.4.5.3.3: with CABAC the coded_block_flag of an 8x8 luma
                 * block is not sent and is inferred to be 1 */
                m->cbf |= 1u << r;
            }
            any = n;
        } else {
            for (int i4 = 0; i4 < 4; i4++) {
                int b = b8 * 4 + i4, x = h264_blk_x[b], y = h264_blk_y[b], r = y * 4 + x;
                n = cabac ? h264_cabac_residual(d, i16 ? 1 : 2, luma_cbf_inc(d, x, y), i16 ? 15 : 16)
                          : h264_cavlc_residual(d, luma_nc(d, x, y), i16 ? 15 : 16);
                if (n < 0) return n;
                m->nnz[r] = (uint8_t)n;
                if (!n) continue;
                m->cbf |= 1u << r;
                any = 1;
                if (t8) {
                    /* CAVLC: the 8x8 block is sent as four interleaved 4x4
                     * blocks; block i4 holds scan positions 4 * k + i4 */
                    const uint16_t *ls = d->ls8[intra ? 0 : 1][qp % 6];
                    int16_t *blk = d->luma + b8 * 64;
                    for (int k = 0; k < n; k++) {
                        int pos = h264_zigzag8[4 * co->idx[k] + i4];
                        blk[pos] = dq8(co->level[k], ls[pos], qp);
                    }
                } else {
                    const uint16_t *ls = d->ls4[intra ? 0 : 3][qp % 6];
                    int16_t *blk = d->luma + b * 16;
                    int off = i16 ? 1 : 0;
                    for (int k = 0; k < n; k++) {
                        int pos = h264_zigzag4[co->idx[k] + off];
                        blk[pos] = dq4(co->level[k], ls[pos], qp);
                    }
                    d->luma_nz |= 1u << b;
                }
            }
        }
        if (t8 && any) d->luma_nz |= 0xFu << (b8 * 4);
        if (any) {
            /* for the deblocking filter: the transform block has coefficients */
            for (int i4 = 0; i4 < 4; i4++) {
                int b = b8 * 4 + i4, r = h264_blk_y[b] * 4 + h264_blk_x[b];
                if (t8 || m->nnz[r]) m->coded |= (uint16_t)(1u << r);
            }
        }
    }

    if (cbp & 0x30) {
        for (int c = 0; c < 2; c++) {
            int qpc = m->qpc[c];
            n = cabac ? h264_cabac_residual(d, 3, dc_cbf_inc(d, H264_CBF_CHROMA_DC + c), 4)
                      : h264_cavlc_residual(d, -1, 4);
            if (n < 0) return n;
            if (n) {
                int32_t dc[4] = { 0, 0, 0, 0 };
                m->cbf |= 1u << (H264_CBF_CHROMA_DC + c);
                for (int k = 0; k < n; k++) dc[co->idx[k]] = co->level[k];
                h264_chroma_dc_dequant(d->chroma[c], dc, qpc, d->ls4[(intra ? 1 : 4) + c][qpc % 6][0]);
                for (int b = 0; b < 4; b++)
                    if (d->chroma[c][b * 16]) d->chroma_nz[c] |= (uint8_t)(1u << b);
            }
        }
    }
    if (cbp & 0x20) {
        for (int c = 0; c < 2; c++) {
            int qpc = m->qpc[c];
            const uint16_t *ls = d->ls4[(intra ? 1 : 4) + c][qpc % 6];
            for (int b = 0; b < 4; b++) {
                int x = b & 1, y = b >> 1;
                int16_t *blk = d->chroma[c] + b * 16;
                n = cabac ? h264_cabac_residual(d, 4, chroma_ac_cbf_inc(d, c, x, y), 15)
                          : h264_cavlc_residual(d, chroma_nc(d, c, x, y), 15);
                if (n < 0) return n;
                m->nnz[16 + c * 4 + b] = (uint8_t)n;
                if (!n) continue;
                m->cbf |= 1u << (H264_CBF_CHROMA_AC + c * 4 + b);
                for (int k = 0; k < n; k++) {
                    int pos = h264_zigzag4[co->idx[k] + 1];
                    blk[pos] = dq4(co->level[k], ls[pos], qpc);
                }
                d->chroma_nz[c] |= (uint8_t)(1u << b);
            }
        }
    }
    return NXH264_OK;
}

/* ------------------------------------------------------------ reconstruction */

static inline uint8_t *luma_ptr(const nxh264_t *d, int x, int y) {
    const h264_pic_t *p = d->cur;
    return p->plane[0] + (size_t)(d->mb_y * 16 + y) * (size_t)p->stride[0] + (size_t)(d->mb_x * 16 + x);
}

static void add_luma_residual(nxh264_t *d, int t8) {
    int stride = d->cur->stride[0];
    if (t8) {
        for (int b8 = 0; b8 < 4; b8++)
            if (d->luma_nz >> (b8 * 4) & 0xF)
                h264_idct8_add(luma_ptr(d, (b8 & 1) * 8, (b8 >> 1) * 8), stride, d->luma + b8 * 64);
    } else {
        for (int b = 0; b < 16; b++)
            if (d->luma_nz >> b & 1)
                h264_idct4_add(luma_ptr(d, h264_blk_x[b] * 4, h264_blk_y[b] * 4), stride, d->luma + b * 16);
    }
}

/* Chroma of one macroblock: intra prediction when `mode` >= 0, then the residual. */
static int recon_chroma(nxh264_t *d, int mode) {
    const h264_pic_t *p = d->cur;
    int ia = d->intra_avail & 3;
    if (mode >= 0) {
        /* horizontal needs the left column, vertical the top row, plane both and the corner */
        if ((mode == 1 && !(ia & 1)) || (mode == 2 && !(ia & 2)) || (mode == 3 && (d->intra_avail & 11) != 11))
            return NXH264_ERR_DATA;
    }
    for (int c = 0; c < 2; c++) {
        int stride = p->stride[c + 1];
        uint8_t *dst = p->plane[c + 1] + (size_t)(d->mb_y * 8) * (size_t)stride + (size_t)(d->mb_x * 8);
        if (mode >= 0) h264_intra_chroma_pred(dst, stride, mode, d->intra_avail);
        for (int b = 0; b < 4; b++)
            if (d->chroma_nz[c] >> b & 1)
                h264_idct4_add(dst + (b >> 1) * 4 * stride + (b & 1) * 4, stride, d->chroma[c] + b * 16);
    }
    return NXH264_OK;
}

/* Intra4x4 / Intra8x8: predict and reconstruct block by block, because
 * each block predicts from the reconstructed samples of the previous ones. */
static int recon_intra_nxn(nxh264_t *d, int t8) {
    const h264_mb_t *m = d->mb;
    int stride = d->cur->stride[0], ia = d->intra_avail;
    int nblk = t8 ? 4 : 16, last = t8 ? 1 : 3;

    for (int b = 0; b < nblk; b++) {
        /* position in units of the block size */
        int x = t8 ? (b & 1) : h264_blk_x[b], y = t8 ? (b >> 1) : h264_blk_y[b];
        int mode = m->imode[t8 ? y * 8 + x * 2 : y * 4 + x];
        int av = 0, need;
        uint8_t *dst = luma_ptr(d, x * (t8 ? 8 : 4), y * (t8 ? 8 : 4));
        if (x > 0 || (ia & 1)) av |= 1;
        if (y > 0 || (ia & 2)) av |= 2;
        if ((x > 0 && y > 0) || (x > 0 && y == 0 && (ia & 2)) || (x == 0 && y > 0 && (ia & 1)) ||
            (x == 0 && y == 0 && (ia & 8)))
            av |= 8;
        /* top-right samples: from the macroblock above (or above-right for
         * the last column); inside the macroblock only from blocks decoded
         * earlier (6.4.11.4) */
        if (y == 0) {
            if (x < last ? (ia & 2) : (ia & 4)) av |= 4;
        } else if (x < last) {
            if (t8 || h264_blk_idx[y - 1][x + 1] < b) av |= 4;
        }
        /* samples each mode reads: bit 0 left, bit 1 top, bit 3 top-left */
        need = (mode == 0 || mode == 3 || mode == 7) ? 2 : (mode == 1 || mode == 8) ? 1 : (mode == 2 ? 0 : 11);
        if ((av & need) != need) return NXH264_ERR_DATA;
        if (t8) {
            h264_intra8x8_pred(dst, stride, mode, av);
            if (d->luma_nz >> (b * 4) & 0xF) h264_idct8_add(dst, stride, d->luma + b * 64);
        } else {
            h264_intra4x4_pred(dst, stride, mode, av);
            if (d->luma_nz >> b & 1) h264_idct4_add(dst, stride, d->luma + b * 16);
        }
    }
    return NXH264_OK;
}

/* --------------------------------------------------------------- inter syntax */

/* te(v) for ref_idx (9.1): one inverted bit when only two values exist */
static int read_ref_idx_cavlc(h264_br_t *br, int num_ref) {
    uint32_t v;
    if (num_ref == 2) return h264_br_bit(br) ? 0 : 1;
    v = h264_ue(br);
    return v > 31 ? 32 : (int)v;
}

/* Read one motion vector difference pair, add the prediction, and store
 * the vector for the w4 x h4 partition at (x4, y4). */
static void read_mv(nxh264_t *d, int list, int x4, int y4, int w4, int h4, int ref, int shape) {
    h264_mb_t *m = d->mb;
    int mvp[2], mvd[2];
    h264_mv_pred(d, list, x4, y4, w4, ref, shape, mvp);
    if (d->apps.cabac) {
        mvd[0] = h264_cabac_mvd(d, list, x4, y4, 0);
        mvd[1] = h264_cabac_mvd(d, list, x4, y4, 1);
    } else {
        mvd[0] = h264_se(&d->br);
        mvd[1] = h264_se(&d->br);
    }
    /* vectors are kept in 16 bits; a conforming stream stays far inside */
    h264_fill_mv(d, list, x4, y4, w4, h4, (int16_t)(uint16_t)((uint32_t)mvp[0] + (uint32_t)mvd[0]),
                 (int16_t)(uint16_t)((uint32_t)mvp[1] + (uint32_t)mvd[1]));
    for (int c = 0; c < 2; c++) {
        int a = mvd[c] == INT32_MIN ? 255 : h264_min(255, h264_abs(mvd[c]));
        for (int y = 0; y < h4; y++)
            for (int x = 0; x < w4; x++) m->mvd[list][(y4 + y) * 4 + x4 + x][c] = (uint8_t)a;
    }
}

static void mc_direct(nxh264_t *d, int mask) {
    int inf = d->asps.direct_8x8_inference;
    for (int b8 = 0; b8 < 4; b8++) {
        int x = (b8 & 1) * 8, y = (b8 >> 1) * 8;
        if (!(mask >> b8 & 1)) continue;
        if (inf) {
            h264_mc_block(d, x, y, 8, 8);
        } else {
            for (int k = 0; k < 4; k++) h264_mc_block(d, x + (k & 1) * 4, y + (k >> 1) * 4, 4, 4);
        }
    }
}

/* mb_pred() / sub_mb_pred() for inter macroblocks (7.3.5.1, 7.3.5.2) and
 * their motion-compensated prediction. mbt is the mb_type of Table 7-13
 * (P) or 7-14 (B). *no_sub8 receives noSubMbPartSizeLessThan8x8Flag. */
static int decode_inter_pred(nxh264_t *d, int mbt, int *no_sub8) {
    /* Table 7-14, mb_type 4..21: prediction of the two partitions (1 L0, 2 L1, 3 Bi) */
    static const uint8_t b_pair[9][2] = { { 1, 1 }, { 2, 2 }, { 1, 2 }, { 2, 1 }, { 1, 3 }, { 2, 3 }, { 3, 1 }, { 3, 2 }, { 3, 3 } };
    /* Table 7-18, sub_mb_type 1..12: partition shape (0 8x8, 1 8x4, 2 4x8, 3 4x4) and prediction */
    static const uint8_t b_sub[13][2] = { { 0, 0 }, { 0, 1 }, { 0, 2 }, { 0, 3 }, { 1, 1 }, { 2, 1 }, { 1, 2 }, { 2, 2 },
                                          { 1, 3 }, { 2, 3 }, { 3, 1 }, { 3, 2 }, { 3, 3 } };
    h264_mb_t *m = d->mb;
    int isb = d->sh.type == H264_SLICE_B, cabac = d->apps.cabac;
    int nlists = isb ? 2 : 1;
    int shape, pred[2] = { 1, 1 };

    if (!isb) {
        shape = mbt < 3 ? mbt : 3;
    } else if (mbt <= 3) {
        shape = 0;
        pred[0] = mbt;
    } else if (mbt < 22) {
        shape = (mbt & 1) ? 2 : 1;
        pred[0] = b_pair[(mbt - 4) >> 1][0];
        pred[1] = b_pair[(mbt - 4) >> 1][1];
    } else {
        shape = 3;
    }

    if (shape < 3) {
        /* one 16x16, two 16x8 or two 8x16 partitions; all reference
         * indices come before all vector differences */
        int nparts = shape ? 2 : 1, refs[2][2] = { { 0, 0 }, { 0, 0 } };
        int pw = shape == 2 ? 2 : 4, ph = shape == 1 ? 2 : 4;
        for (int l = 0; l < nlists; l++)
            for (int p = 0; p < nparts; p++) {
                int px = shape == 2 ? p * 2 : 0, py = shape == 1 ? p * 2 : 0, ref = 0;
                if (!(pred[p] & (1 << l))) continue;
                if (d->sh.num_ref[l] > 1) {
                    ref = cabac ? h264_cabac_ref_idx(d, l, px / 2, py / 2) : read_ref_idx_cavlc(&d->br, d->sh.num_ref[l]);
                    if (ref < 0 || ref >= d->sh.num_ref[l]) return NXH264_ERR_DATA;
                }
                refs[l][p] = ref;
                h264_fill_ref(d, l, px / 2, py / 2, pw / 2, ph / 2, ref);
            }
        for (int l = 0; l < nlists; l++)
            for (int p = 0; p < nparts; p++) {
                int px = shape == 2 ? p * 2 : 0, py = shape == 1 ? p * 2 : 0;
                if (pred[p] & (1 << l)) read_mv(d, l, px, py, pw, ph, refs[l][p], shape);
            }
        for (int p = 0; p < nparts; p++)
            h264_mc_block(d, shape == 2 ? p * 8 : 0, shape == 1 ? p * 8 : 0, pw * 4, ph * 4);
        *no_sub8 = 1;
        return NXH264_OK;
    }

    {
        int sshape[4], spred[4], refs[2][4], direct = 0, ok8 = 1;
        memset(refs, 0, sizeof refs);
        for (int i = 0; i < 4; i++) {
            int t = cabac ? h264_cabac_sub_mb_type(d) : (int)h264_ue(&d->br);
            if (!isb) {
                if (t < 0 || t > 3) return NXH264_ERR_DATA;
                sshape[i] = t;
                spred[i] = 1;
            } else {
                if (t < 0 || t > 12) return NXH264_ERR_DATA;
                sshape[i] = b_sub[t][0];
                spred[i] = b_sub[t][1];
                if (t == 0) direct |= 1 << i;
            }
            if (direct >> i & 1) ok8 &= d->asps.direct_8x8_inference;
            else if (sshape[i] != 0) ok8 = 0;
        }
        if (direct) {
            m->direct8 = (uint8_t)direct;
            h264_direct_pred(d, direct);
        }
        for (int l = 0; l < nlists; l++)
            for (int i = 0; i < 4; i++) {
                int ref = 0;
                if ((direct >> i & 1) || !(spred[i] & (1 << l))) continue;
                if (d->sh.num_ref[l] > 1 && !(!isb && mbt == 4)) {      /* P_8x8ref0: always index 0 */
                    ref = cabac ? h264_cabac_ref_idx(d, l, i & 1, i >> 1) : read_ref_idx_cavlc(&d->br, d->sh.num_ref[l]);
                    if (ref < 0 || ref >= d->sh.num_ref[l]) return NXH264_ERR_DATA;
                }
                refs[l][i] = ref;
                h264_fill_ref(d, l, i & 1, i >> 1, 1, 1, ref);
            }
        for (int l = 0; l < nlists; l++)
            for (int i = 0; i < 4; i++) {
                int x4 = (i & 1) * 2, y4 = (i >> 1) * 2;
                if ((direct >> i & 1) || !(spred[i] & (1 << l))) continue;
                switch (sshape[i]) {
                case 0:
                    read_mv(d, l, x4, y4, 2, 2, refs[l][i], 0);
                    break;
                case 1:
                    read_mv(d, l, x4, y4, 2, 1, refs[l][i], 0);
                    read_mv(d, l, x4, y4 + 1, 2, 1, refs[l][i], 0);
                    break;
                case 2:
                    read_mv(d, l, x4, y4, 1, 2, refs[l][i], 0);
                    read_mv(d, l, x4 + 1, y4, 1, 2, refs[l][i], 0);
                    break;
                default:
                    for (int k = 0; k < 4; k++) read_mv(d, l, x4 + (k & 1), y4 + (k >> 1), 1, 1, refs[l][i], 0);
                    break;
                }
            }
        for (int i = 0; i < 4; i++) {
            int x = (i & 1) * 8, y = (i >> 1) * 8;
            if (direct >> i & 1) {
                mc_direct(d, 1 << i);
                continue;
            }
            switch (sshape[i]) {
            case 0:
                h264_mc_block(d, x, y, 8, 8);
                break;
            case 1:
                h264_mc_block(d, x, y, 8, 4);
                h264_mc_block(d, x, y + 4, 8, 4);
                break;
            case 2:
                h264_mc_block(d, x, y, 4, 8);
                h264_mc_block(d, x + 4, y, 4, 8);
                break;
            default:
                for (int k = 0; k < 4; k++) h264_mc_block(d, x + (k & 1) * 4, y + (k >> 1) * 4, 4, 4);
                break;
            }
        }
        *no_sub8 = ok8;
    }
    return NXH264_OK;
}

/* --------------------------------------------------------------- macroblocks */

/* P_Skip (8.4.1.1) and B_Skip (direct prediction, no residual) */
int h264_decode_skip_mb(nxh264_t *d) {
    h264_mb_t *m = d->mb;
    m->flags = H264_MBF_SKIP;
    set_qp(d, m, d->qp);
    d->last_dqp = 0;
    if (d->sh.type == H264_SLICE_B) {
        m->flags |= H264_MBF_DIRECT;
        m->direct8 = 0xF;
        h264_direct_pred(d, 0xF);
        mc_direct(d, 0xF);
    } else {
        int mv[2];
        h264_pskip_mv(d, mv);
        h264_fill_ref(d, 0, 0, 0, 2, 2, 0);
        h264_fill_mv(d, 0, 0, 0, 4, 4, mv[0], mv[1]);
        h264_mc_block(d, 0, 0, 16, 16);
    }
    return NXH264_OK;
}

/* I_PCM (7.3.5): 384 raw sample bytes after byte alignment */
static int decode_pcm(nxh264_t *d) {
    h264_mb_t *m = d->mb;
    const h264_pic_t *p = d->cur;
    h264_br_t *br = d->apps.cabac ? &d->cabac.br : &d->br;
    size_t pos = (br->pos + 7) & ~(size_t)7;
    const uint8_t *src;

    if (pos > d->br.end || d->br.end - pos < 384 * 8) return NXH264_ERR_DATA;
    src = br->buf + pos / 8;
    for (int y = 0; y < 16; y++) memcpy(luma_ptr(d, 0, y), src + y * 16, 16);
    src += 256;
    for (int c = 0; c < 2; c++) {
        uint8_t *dst = p->plane[c + 1] + (size_t)(d->mb_y * 8) * (size_t)p->stride[c + 1] + (size_t)(d->mb_x * 8);
        for (int y = 0; y < 8; y++) memcpy(dst + (size_t)y * (size_t)p->stride[c + 1], src + y * 8, 8);
        src += 64;
    }
    br->pos = pos + 384 * 8;
    if (d->apps.cabac) {
        /* 9.3.1.2: the arithmetic decoder starts again after the samples */
        d->cabac.range = 510;
        d->cabac.offset = h264_br_read(br, 9);
    }
    m->flags = H264_MBF_INTRA | H264_MBF_PCM;
    m->cbp = 0x2F;
    m->cbf = 0x07FFFFFFu;
    m->coded = 0xFFFF;
    memset(m->nnz, 16, sizeof m->nnz);
    /* 7.4.5: QPY of an I_PCM macroblock is 0 */
    d->qp = 0;
    set_qp(d, m, 0);
    d->last_dqp = 0;
    return NXH264_OK;
}

/* Intra4x4PredMode / Intra8x8PredMode of the block at (x, y) in 4x4 units
 * (8.3.1.1, 8.3.2.1): the smaller of the modes to the left and above;
 * DC when one of them is missing or cannot be used. */
static int pred_intra_mode(const nxh264_t *d, int x, int y) {
    const h264_mb_t *m = d->mb;
    int cip = d->apps.constrained_intra_pred, a, b;
    if (x > 0) {
        a = m->imode[y * 4 + x - 1];
    } else {
        if (!d->mbA || (cip && !(d->mbA->flags & H264_MBF_INTRA))) return 2;
        a = d->mbA->imode[y * 4 + 3];
    }
    if (y > 0) {
        b = m->imode[(y - 1) * 4 + x];
    } else {
        if (!d->mbB || (cip && !(d->mbB->flags & H264_MBF_INTRA))) return 2;
        b = d->mbB->imode[12 + x];
    }
    return h264_min(a, b);
}

/* macroblock_layer() */
int h264_decode_mb(nxh264_t *d) {
    h264_mb_t *m = d->mb;
    h264_br_t *br = &d->br;
    int cabac = d->apps.cabac, st = d->sh.type;
    int mbt, it = -1;           /* it: intra mb_type of Table 7-11, -1 for inter */
    int cbp = 0, t8 = 0, i16 = 0, no_sub8 = 0, rc;

    mbt = cabac ? h264_cabac_mb_type(d) : (int)h264_ue(br);
    if (mbt < 0 || br->err) return NXH264_ERR_DATA;
    if (st == H264_SLICE_I) it = mbt;
    else if (st == H264_SLICE_P) { if (mbt >= 5) it = mbt - 5; }
    else if (mbt >= 23) it = mbt - 23;
    if (it > 25) return NXH264_ERR_DATA;
    if (it == 25) return decode_pcm(d);

    if (it >= 0) {
        m->flags = H264_MBF_INTRA;
        d->intra_avail = intra_avail(d);
        if (it == 0) {
            /* I_NxN: transform size, then the prediction mode of each block */
            m->flags |= H264_MBF_INXN;
            if (d->apps.transform_8x8_mode) t8 = cabac ? h264_cabac_t8_flag(d) : (int)h264_br_bit(br);
            for (int b = 0; b < (t8 ? 4 : 16); b++) {
                int x = t8 ? (b & 1) * 2 : h264_blk_x[b], y = t8 ? (b >> 1) * 2 : h264_blk_y[b];
                int pm = pred_intra_mode(d, x, y), mode;
                if (cabac) {
                    int rem = h264_cabac_intra_mode(d);
                    mode = rem < 0 ? pm : (rem < pm ? rem : rem + 1);
                } else if (h264_br_bit(br)) {
                    mode = pm;
                } else {
                    int rem = (int)h264_br_read(br, 3);
                    mode = rem < pm ? rem : rem + 1;
                }
                m->imode[y * 4 + x] = (int8_t)mode;
                if (t8) m->imode[y * 4 + x + 1] = m->imode[y * 4 + x + 4] = m->imode[y * 4 + x + 5] = (int8_t)mode;
            }
        } else {
            /* Table 7-11: mb_type 1..24 encodes prediction mode and coded block pattern */
            i16 = 1;
            m->flags |= H264_MBF_I16;
            cbp = (((it - 1) / 4) % 3) << 4 | (it >= 13 ? 15 : 0);
        }
        {
            int cm = cabac ? h264_cabac_chroma_mode(d) : (int)h264_ue(br);
            if (cm < 0 || cm > 3) return NXH264_ERR_DATA;
            m->chroma_mode = (uint8_t)cm;
        }
    } else {
        if (st == H264_SLICE_B && mbt == 0) {
            /* B_Direct_16x16 */
            m->flags = H264_MBF_DIRECT;
            m->direct8 = 0xF;
            h264_direct_pred(d, 0xF);
            mc_direct(d, 0xF);
            no_sub8 = d->asps.direct_8x8_inference;
        } else {
            rc = decode_inter_pred(d, mbt, &no_sub8);
            if (rc != NXH264_OK) return rc;
        }
    }

    if (!i16) {
        if (cabac) {
            cbp = h264_cabac_cbp(d);
        } else {
            uint32_t code = h264_ue(br);        /* me(v), Table 9-4 */
            if (br->err || code > 47) return NXH264_ERR_DATA;
            cbp = it == 0 ? h264_cbp_intra[code] : h264_cbp_inter[code];
        }
        if (it < 0 && (cbp & 15) && d->apps.transform_8x8_mode && no_sub8)
            t8 = cabac ? h264_cabac_t8_flag(d) : (int)h264_br_bit(br);
    }
    m->cbp = (uint8_t)cbp;
    if (t8) m->flags |= H264_MBF_T8;

    if (cbp || i16) {
        int dqp = cabac ? h264_cabac_qp_delta(d) : h264_se(br);
        if (dqp < -26 || dqp > 25) return NXH264_ERR_DATA;
        /* 7.4.5: QPY = (QPY,PRED + mb_qp_delta + 52) % 52 */
        d->qp = (d->qp + dqp + 52) % 52;
        d->last_dqp = dqp;
        set_qp(d, m, d->qp);
        rc = parse_residual(d, i16, t8, cbp);
        if (rc != NXH264_OK) return rc;
    } else {
        d->last_dqp = 0;
        set_qp(d, m, d->qp);
        d->luma_nz = 0;
        d->chroma_nz[0] = d->chroma_nz[1] = 0;
    }
    if (br->err || (cabac && d->cabac.br.err)) return NXH264_ERR_DATA;

    if (it == 0) {
        rc = recon_intra_nxn(d, t8);
        if (rc != NXH264_OK) return rc;
        return recon_chroma(d, m->chroma_mode);
    }
    if (i16) {
        int mode = (it - 1) & 3, ia = d->intra_avail;
        if ((mode == 0 && !(ia & 2)) || (mode == 1 && !(ia & 1)) || (mode == 3 && (ia & 11) != 11))
            return NXH264_ERR_DATA;
        h264_intra16x16_pred(luma_ptr(d, 0, 0), d->cur->stride[0], mode, ia);
        add_luma_residual(d, 0);
        return recon_chroma(d, m->chroma_mode);
    }
    add_luma_residual(d, t8);
    return recon_chroma(d, -1);
}
