/*
 * NXH264 - CABAC parsing (9.3)
 *
 * The arithmetic decoding engine follows 9.3.3.2 with the 9-bit offset
 * register of the specification; renormalisation reads all its bits at
 * once. The second half of the file binarises the macroblock layer
 * syntax elements and derives their context indices (9.3.2, 9.3.3.1).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "h264_internal.h"

/* 9.3.1.2: initialisation of the decoding engine at the start of slice
 * data (after cabac_alignment_one_bit) and after I_PCM samples. */
int h264_cabac_start(nxh264_t *d, h264_br_t *br) {
    h264_cabac_t *c = &d->cabac;
    c->br = *br;
    c->br.pos = (c->br.pos + 7) & ~(size_t)7;
    /* The engine may read the stop bit and a few padding bits after the
     * slice data; the RBSP buffer has zero bytes there. */
    c->br.end = br->end + 24;
    if (c->br.pos > br->end) return NXH264_ERR_DATA;
    c->range = 510;
    c->offset = h264_br_read(&c->br, 9);
    if (c->offset >= 510) return NXH264_ERR_DATA;
    return NXH264_OK;
}

/* 9.3.1.1: preCtxState = Clip3(1, 126, ((m * Clip3(0, 51, SliceQPY)) >> 4) + n) */
void h264_cabac_init_contexts(nxh264_t *d, int table, int qp) {
    h264_cabac_t *c = &d->cabac;
    qp = h264_clip3(0, 51, qp);
    for (int i = 0; i < H264_CABAC_CTX; i++) {
        int m = h264_cabac_init[table][i][0], n = h264_cabac_init[table][i][1];
        int pre = h264_clip3(1, 126, ((m * qp) >> 4) + n);
        c->st[i] = (uint8_t)(pre <= 63 ? ((63 - pre) << 1) : (((pre - 64) << 1) | 1));
    }
}

static inline void renorm(h264_cabac_t *c) {
    if (c->range < 256) {
        unsigned shift = (unsigned)h264_clz32(c->range) - 23;
        c->range <<= shift;
        c->offset = (c->offset << shift) | h264_br_read(&c->br, shift);
    }
}

/* 9.3.3.2.1 DecodeDecision */
int h264_cabac_decision(h264_cabac_t *c, int ctx) {
    unsigned s = c->st[ctx], state = s >> 1, mps = s & 1;
    uint32_t lps = h264_cabac_range_lps[state][(c->range >> 6) & 3];
    int bin;
    c->range -= lps;
    if (c->offset >= c->range) {
        bin = (int)(mps ^ 1);
        c->offset -= c->range;
        c->range = lps;
        if (state == 0) mps ^= 1;
        state = h264_cabac_trans_lps[state];
    } else {
        bin = (int)mps;
        if (state < 62) state++;
    }
    c->st[ctx] = (uint8_t)((state << 1) | mps);
    renorm(c);
    return bin;
}

/* 9.3.3.2.3 DecodeBypass */
int h264_cabac_bypass(h264_cabac_t *c) {
    c->offset = (c->offset << 1) | h264_br_bit(&c->br);
    if (c->offset >= c->range) {
        c->offset -= c->range;
        return 1;
    }
    return 0;
}

/* 9.3.3.2.2.3 DecodeTerminate. When the bin is 1 the last bit read into
 * the offset register was the rbsp_stop_one_bit (or the bit before the
 * PCM alignment), so the bit reader stands right behind it. */
int h264_cabac_terminate(h264_cabac_t *c) {
    c->range -= 2;
    if (c->offset >= c->range) return 1;
    renorm(c);
    return 0;
}

/* 7.3.5.3.3 residual_block_cabac. ctxBlockCat: 0 Intra16x16 DC, 1 Intra16x16
 * AC, 2 luma 4x4, 3 chroma DC, 4 chroma AC, 5 luma 8x8. */
int h264_cabac_residual(nxh264_t *d, int cat, int cbf_inc, int max_coef) {
    /* Table 9-34 ctxIdxOffset plus Table 9-40 ctxBlockCatOffset */
    static const uint16_t sig_base[6]  = { 105, 120, 134, 149, 152, 402 };
    static const uint16_t last_base[6] = { 166, 181, 195, 210, 213, 417 };
    static const uint16_t abs_base[6]  = { 227, 237, 247, 257, 266, 426 };
    h264_cabac_t *c = &d->cabac;
    h264_coefs_t *o = &d->coefs;
    int n = 0, i, eq1 = 0, gt1 = 0, last = 0;

    o->n = 0;
    if (cat != 5 && !h264_cabac_decision(c, 85 + cat * 4 + cbf_inc)) return 0;

    /* Significance map: the last coefficient of the block needs no flag. */
    for (i = 0; i < max_coef - 1; i++) {
        int inc = cat == 5 ? h264_sig8_ctx[i] : (cat == 3 ? h264_min(i, 2) : i);
        if (h264_cabac_decision(c, sig_base[cat] + inc)) {
            o->idx[n++] = (uint8_t)i;
            inc = cat == 5 ? h264_last8_ctx[i] : (cat == 3 ? h264_min(i, 2) : i);
            if (h264_cabac_decision(c, last_base[cat] + inc)) {
                last = 1;
                break;
            }
        }
    }
    if (!last) o->idx[n++] = (uint8_t)(max_coef - 1);

    /* Levels, highest scan position first (9.3.2.3: prefix TU with
     * cMax 14, suffix Exp-Golomb order 0, then the sign). */
    for (i = n - 1; i >= 0; i--) {
        int32_t v;
        int inc = gt1 ? 0 : h264_min(4, 1 + eq1);
        if (!h264_cabac_decision(c, abs_base[cat] + inc)) {
            v = 1;
            eq1++;
        } else {
            inc = 5 + h264_min(4 - (cat == 3), gt1);
            v = 2;
            while (v < 15 && h264_cabac_decision(c, abs_base[cat] + inc)) v++;
            if (v == 15) {
                int k = 0;
                while (h264_cabac_bypass(c)) {
                    v += 1 << k;
                    if (++k > 20) return NXH264_ERR_DATA;
                }
                while (k--) v += h264_cabac_bypass(c) << k;
            }
            gt1++;
        }
        o->level[i] = h264_cabac_bypass(c) ? -v : v;
    }
    o->n = n;
    return n;
}

/* ------------------------------------------------- macroblock layer elements */

/* mb_skip_flag: ctxIdxInc counts the neighbours that are not skipped. */
int h264_cabac_mb_skip(nxh264_t *d) {
    int base = d->sh.type == H264_SLICE_B ? 24 : 11;
    int inc = (d->mbA && !(d->mbA->flags & H264_MBF_SKIP)) + (d->mbB && !(d->mbB->flags & H264_MBF_SKIP));
    return h264_cabac_decision(&d->cabac, base + inc);
}

/* mb_type of an intra macroblock (Table 9-36, I slice column). In I slices
 * bin 0 has three contexts starting at 3; as the suffix of a P or B
 * mb_type the contexts start at `base` (17 for P, 32 for B, Table 9-34). */
static int cabac_mb_type_intra(nxh264_t *d, int in_i_slice, int base) {
    h264_cabac_t *c = &d->cabac;
    int t, b3;
    if (in_i_slice) {
        int inc = (d->mbA && !(d->mbA->flags & H264_MBF_INXN)) + (d->mbB && !(d->mbB->flags & H264_MBF_INXN));
        if (!h264_cabac_decision(c, 3 + inc)) return 0;         /* I_NxN */
        if (h264_cabac_terminate(c)) return 25;                 /* I_PCM */
        t = 1 + 12 * h264_cabac_decision(c, 3 + 3);             /* luma coded block pattern 15 */
        b3 = h264_cabac_decision(c, 3 + 4);                     /* chroma pattern != 0 */
        if (b3) t += 4 + 4 * h264_cabac_decision(c, 3 + 5);
        t += 2 * h264_cabac_decision(c, 3 + 6);
        t += h264_cabac_decision(c, 3 + 7);
        return t;
    }
    if (!h264_cabac_decision(c, base)) return 0;
    if (h264_cabac_terminate(c)) return 25;
    t = 1 + 12 * h264_cabac_decision(c, base + 1);
    b3 = h264_cabac_decision(c, base + 2);
    if (b3) t += 4 + 4 * h264_cabac_decision(c, base + 2);
    t += 2 * h264_cabac_decision(c, base + 3);
    t += h264_cabac_decision(c, base + 3);
    return t;
}

int h264_cabac_mb_type(nxh264_t *d) {
    h264_cabac_t *c = &d->cabac;
    if (d->sh.type == H264_SLICE_I) return cabac_mb_type_intra(d, 1, 3);

    if (d->sh.type == H264_SLICE_P) {
        /* Table 9-36 P column: 0 0 0 16x16, 0 1 1 16x8, 0 1 0 8x16, 0 0 1 8x8, 1 prefix */
        if (h264_cabac_decision(c, 14)) return 5 + cabac_mb_type_intra(d, 0, 17);
        if (!h264_cabac_decision(c, 15)) return h264_cabac_decision(c, 16) ? 3 : 0;
        return h264_cabac_decision(c, 17) ? 1 : 2;
    }

    /* B slices (Table 9-37) */
    {
        int inc = (d->mbA && !(d->mbA->flags & H264_MBF_DIRECT)) + (d->mbB && !(d->mbB->flags & H264_MBF_DIRECT));
        int v;
        if (!h264_cabac_decision(c, 27 + inc)) return 0;        /* B_Direct_16x16 */
        if (!h264_cabac_decision(c, 27 + 3)) return 1 + h264_cabac_decision(c, 27 + 5);
        v = h264_cabac_decision(c, 27 + 4) << 3;
        v |= h264_cabac_decision(c, 27 + 5) << 2;
        v |= h264_cabac_decision(c, 27 + 5) << 1;
        v |= h264_cabac_decision(c, 27 + 5);
        if (v < 8) return 3 + v;
        if (v == 13) return 23 + cabac_mb_type_intra(d, 0, 32);
        if (v == 14) return 11;
        if (v == 15) return 22;                                 /* B_8x8 */
        return 12 + ((v & 7) << 1) + h264_cabac_decision(c, 27 + 5);
    }
}

int h264_cabac_sub_mb_type(nxh264_t *d) {
    h264_cabac_t *c = &d->cabac;
    if (d->sh.type == H264_SLICE_P) {
        /* "1" 8x8, "00" 8x4, "011" 4x8, "010" 4x4 */
        if (h264_cabac_decision(c, 21)) return 0;
        if (!h264_cabac_decision(c, 22)) return 1;
        return h264_cabac_decision(c, 23) ? 2 : 3;
    }
    if (!h264_cabac_decision(c, 36)) return 0;                  /* B_Direct_8x8 */
    if (!h264_cabac_decision(c, 37)) return 1 + h264_cabac_decision(c, 39);
    if (!h264_cabac_decision(c, 38)) {
        int v = h264_cabac_decision(c, 39) << 1;
        return 3 + (v | h264_cabac_decision(c, 39));
    }
    if (h264_cabac_decision(c, 39)) return 11 + h264_cabac_decision(c, 39);
    {
        int v = h264_cabac_decision(c, 39) << 1;
        return 7 + (v | h264_cabac_decision(c, 39));
    }
}

/* 9.3.3.1.1.6: a neighbouring 8x8 block counts when it is predicted from
 * this list with a reference index above 0 and not in direct mode. */
static int ref_idx_gt0(nxh264_t *d, int list, int x8, int y8) {
    const h264_mb_t *m = d->mb;
    const h264_pic_t *p = d->cur;
    int fx = d->mb_x * 2 + x8, fy = d->mb_y * 2 + y8;
    if (x8 < 0) { m = d->mbA; x8 = 1; }
    else if (y8 < 0) { m = d->mbB; y8 = 1; }
    if (!m || (m->direct8 >> (y8 * 2 + x8) & 1)) return 0;
    return p->ref_idx[list][fy * p->mb_w * 2 + fx] > 0;
}

int h264_cabac_ref_idx(nxh264_t *d, int list, int x8, int y8) {
    h264_cabac_t *c = &d->cabac;
    int inc = ref_idx_gt0(d, list, x8 - 1, y8) + 2 * ref_idx_gt0(d, list, x8, y8 - 1);
    int v;
    if (!h264_cabac_decision(c, 54 + inc)) return 0;
    if (!h264_cabac_decision(c, 54 + 4)) return 1;
    v = 2;
    while (h264_cabac_decision(c, 54 + 5)) {
        if (++v > 32) return NXH264_ERR_DATA;
    }
    return v;
}

/* mvd_lX[][][comp]: prefix TU with cMax 9, suffix Exp-Golomb order 3
 * (UEG3, 9.3.2.3). ctxIdxInc of bin 0 from the sum of the neighbours'
 * absolute differences (9.3.3.1.1.7). */
int h264_cabac_mvd(nxh264_t *d, int list, int x4, int y4, int comp) {
    h264_cabac_t *c = &d->cabac;
    const h264_mb_t *m = d->mb;
    int base = comp ? 47 : 40;
    int a = x4 > 0 ? m->mvd[list][y4 * 4 + x4 - 1][comp] : (d->mbA ? d->mbA->mvd[list][y4 * 4 + 3][comp] : 0);
    int b = y4 > 0 ? m->mvd[list][(y4 - 1) * 4 + x4][comp] : (d->mbB ? d->mbB->mvd[list][12 + x4][comp] : 0);
    int sum = a + b, v;
    if (!h264_cabac_decision(c, base + (sum < 3 ? 0 : (sum > 32 ? 2 : 1)))) return 0;
    v = 1;
    while (v < 9 && h264_cabac_decision(c, base + (v < 4 ? v + 2 : 6))) v++;
    if (v == 9) {
        int k = 3;
        while (h264_cabac_bypass(c)) {
            v += 1 << k;
            if (++k > 20) { c->br.err = 1; return 0; }
        }
        while (k--) v += h264_cabac_bypass(c) << k;
    }
    return h264_cabac_bypass(c) ? -v : v;
}

/* mb_qp_delta: unary code of the mapped value (Table 9-3). */
int h264_cabac_qp_delta(nxh264_t *d) {
    h264_cabac_t *c = &d->cabac;
    int k = 0;
    if (!h264_cabac_decision(c, 60 + (d->last_dqp != 0))) return 0;
    k = 1;
    if (h264_cabac_decision(c, 62)) {
        k = 2;
        while (h264_cabac_decision(c, 63)) {
            if (++k > 104) { c->br.err = 1; return 0; }
        }
    }
    return (k & 1) ? (k + 1) / 2 : -(k / 2);
}

int h264_cabac_chroma_mode(nxh264_t *d) {
    h264_cabac_t *c = &d->cabac;
    int inc = (d->mbA && d->mbA->chroma_mode != 0) + (d->mbB && d->mbB->chroma_mode != 0);
    if (!h264_cabac_decision(c, 64 + inc)) return 0;
    if (!h264_cabac_decision(c, 67)) return 1;
    return h264_cabac_decision(c, 67) ? 3 : 2;
}

int h264_cabac_intra_mode(nxh264_t *d) {
    h264_cabac_t *c = &d->cabac;
    int v;
    if (h264_cabac_decision(c, 68)) return -1;
    v = h264_cabac_decision(c, 69);
    v |= h264_cabac_decision(c, 69) << 1;
    v |= h264_cabac_decision(c, 69) << 2;
    return v;
}

/* coded_block_pattern (9.3.2.6, 9.3.3.1.1.4): four luma bins, then up to
 * two chroma bins. */
int h264_cabac_cbp(nxh264_t *d) {
    h264_cabac_t *c = &d->cabac;
    const h264_mb_t *A = d->mbA, *B = d->mbB;
    int cbp = 0, a, b;
    for (int b8 = 0; b8 < 4; b8++) {
        int x = b8 & 1, y = b8 >> 1;
        a = x ? !(cbp >> (b8 - 1) & 1) : (A && !(A->cbp >> (y * 2 + 1) & 1));
        b = y ? !(cbp >> (b8 - 2) & 1) : (B && !(B->cbp >> (2 + x) & 1));
        cbp |= h264_cabac_decision(c, 73 + a + 2 * b) << b8;
    }
    a = A && (A->cbp >> 4) != 0;
    b = B && (B->cbp >> 4) != 0;
    if (h264_cabac_decision(c, 77 + a + 2 * b)) {
        a = A && (A->cbp >> 4) == 2;
        b = B && (B->cbp >> 4) == 2;
        cbp |= (1 + h264_cabac_decision(c, 77 + 4 + a + 2 * b)) << 4;
    }
    return cbp;
}

int h264_cabac_t8_flag(nxh264_t *d) {
    int inc = (d->mbA && (d->mbA->flags & H264_MBF_T8)) + (d->mbB && (d->mbB->flags & H264_MBF_T8));
    return h264_cabac_decision(&d->cabac, 399 + inc);
}
