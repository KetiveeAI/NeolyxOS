/*
 * NXH264 - CAVLC residual parsing (9.2)
 *
 * The code tables of the standard (h264_tables.c) are turned into lookup
 * tables once per decoder. Every code word of these tables consists of
 * leading zeros, a one and at most three more bits, so a table is indexed
 * by (number of leading zeros, the three bits after the first one).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "h264_internal.h"

/* Add one code word. Fails when it does not have the expected shape or
 * collides with a code word already in the table (the code would not be
 * prefix-free), which would mean a damaged table in the source. */
static int vlc_add(h264_vlc_t *t, int len, unsigned bits, int val) {
    if (len <= 0 || len > 16) return -1;
    if (bits == 0) {
        /* all zeros: matches every input with at least `len` leading zeros */
        for (int lz = len; lz <= 16; lz++)
            for (int k = 0; k < 8; k++) {
                h264_vlc_ent_t *e = &t->e[lz * 8 + k];
                if (e->len) return -1;
                e->len = (uint8_t)len;
                e->val = (uint8_t)val;
            }
        return 0;
    }
    {
        int nb = 32 - h264_clz32(bits), lz = len - nb, suf = nb - 1;
        unsigned base;
        if (lz < 0 || suf > 3) return -1;
        base = (bits & ((1u << suf) - 1)) << (3 - suf);
        for (unsigned k = 0; k < (1u << (3 - suf)); k++) {
            h264_vlc_ent_t *e = &t->e[lz * 8 + (int)(base + k)];
            if (e->len) return -1;
            e->len = (uint8_t)len;
            e->val = (uint8_t)val;
        }
    }
    return 0;
}

int h264_cavlc_init_tables(nxh264_t *d) {
    for (int t = 0; t < 3; t++)
        for (int t1 = 0; t1 < 4; t1++)
            for (int tc = t1; tc <= 16; tc++)
                if (vlc_add(&d->vlc_coeff_token[t], h264_ct_len[t][t1][tc], h264_ct_bits[t][t1][tc],
                            (tc << 2) | t1) != 0)
                    return NXH264_ERR_INVALID;
    for (int t1 = 0; t1 < 4; t1++)
        for (int tc = t1; tc <= 4; tc++)
            if (vlc_add(&d->vlc_coeff_token_cdc, h264_ctc_len[t1][tc], h264_ctc_bits[t1][tc], (tc << 2) | t1) != 0)
                return NXH264_ERR_INVALID;
    for (int i = 0; i < 15; i++)
        for (int z = 0; z <= 15 - i; z++)
            if (vlc_add(&d->vlc_total_zeros[i], h264_tz_len[i][z], h264_tz_bits[i][z], z) != 0)
                return NXH264_ERR_INVALID;
    for (int i = 0; i < 3; i++)
        for (int z = 0; z <= 3 - i; z++)
            if (vlc_add(&d->vlc_total_zeros_cdc[i], h264_tzc_len[i][z], h264_tzc_bits[i][z], z) != 0)
                return NXH264_ERR_INVALID;
    for (int i = 0; i < 7; i++) {
        int n = i < 6 ? i + 2 : 15;
        for (int r = 0; r < n; r++)
            if (vlc_add(&d->vlc_run_before[i], h264_rb_len[i][r], h264_rb_bits[i][r], r) != 0)
                return NXH264_ERR_INVALID;
    }
    return NXH264_OK;
}

/* Returns the decoded value, or -1 when the bits match no code word. */
static inline int vlc_get(h264_br_t *br, const h264_vlc_t *t) {
    uint32_t v = h264_br_peek32(br) >> 16;
    int lz = v ? h264_clz32(v) - 16 : 16;
    unsigned idx = ((v << (lz + 1)) & 0xFFFFu) >> 13;
    h264_vlc_ent_t e = t->e[lz * 8 + (int)idx];
    if (!e.len) return -1;
    h264_br_skip(br, e.len);
    return e.val;
}

/* 7.3.5.3.2 residual_block_cavlc with the parsing processes of 9.2.1
 * (coeff_token), 9.2.2 (levels) and 9.2.3 (runs). nC < 0 selects the
 * chroma DC tables. */
int h264_cavlc_residual(nxh264_t *d, int nC, int max_coef) {
    h264_br_t *br = &d->br;
    h264_coefs_t *o = &d->coefs;
    int tc, t1, suffix_len, zeros = 0, pos;

    o->n = 0;
    if (nC >= 8) {
        /* 6-bit fixed length: xxxxyy = TotalCoeff - 1, TrailingOnes; 000011 = no coefficients */
        unsigned v = h264_br_read(br, 6);
        if (v == 3) return br->err ? NXH264_ERR_DATA : 0;
        tc = (int)(v >> 2) + 1;
        t1 = (int)(v & 3);
        if (t1 > tc) return NXH264_ERR_DATA;
    } else {
        const h264_vlc_t *t = nC < 0 ? &d->vlc_coeff_token_cdc : &d->vlc_coeff_token[nC < 2 ? 0 : (nC < 4 ? 1 : 2)];
        int v = vlc_get(br, t);
        if (v < 0) return NXH264_ERR_DATA;
        tc = v >> 2;
        t1 = v & 3;
    }
    if (tc == 0) return br->err ? NXH264_ERR_DATA : 0;
    if (tc > max_coef) return NXH264_ERR_DATA;

    suffix_len = (tc > 10 && t1 < 3) ? 1 : 0;
    for (int i = 0; i < tc; i++) {
        if (i < t1) {
            o->level[i] = h264_br_bit(br) ? -1 : 1;         /* trailing_ones_sign_flag */
        } else {
            uint32_t pk = h264_br_peek32(br);
            int prefix, size, code;
            int32_t level;
            if (!pk) return NXH264_ERR_DATA;
            prefix = h264_clz32(pk);
            if (prefix > 25) return NXH264_ERR_DATA;
            h264_br_skip(br, (unsigned)prefix + 1);
            code = h264_min(15, prefix) << suffix_len;
            size = (prefix == 14 && suffix_len == 0) ? 4 : (prefix >= 15 ? prefix - 3 : suffix_len);
            if (size > 0) code += (int)h264_br_read(br, (unsigned)size);
            if (prefix >= 15 && suffix_len == 0) code += 15;
            if (prefix >= 16) code += (1 << (prefix - 3)) - 4096;
            if (i == t1 && t1 < 3) code += 2;
            level = (code & 1) ? (-code - 1) >> 1 : (code + 2) >> 1;
            o->level[i] = level;
            if (suffix_len == 0) suffix_len = 1;
            if (h264_abs(level) > (3 << (suffix_len - 1)) && suffix_len < 6) suffix_len++;
        }
    }

    if (tc < max_coef) {
        zeros = vlc_get(br, max_coef == 4 ? &d->vlc_total_zeros_cdc[tc - 1] : &d->vlc_total_zeros[tc - 1]);
        if (zeros < 0 || zeros + tc > max_coef) return NXH264_ERR_DATA;
    }
    /* level[0] is the coefficient with the highest scan position */
    pos = zeros + tc - 1;
    for (int i = 0; i < tc; i++) {
        o->idx[i] = (uint8_t)pos;
        if (i < tc - 1 && zeros > 0) {
            int run = vlc_get(br, &d->vlc_run_before[h264_min(zeros, 7) - 1]);
            if (run < 0 || run > zeros) return NXH264_ERR_DATA;
            zeros -= run;
            pos -= run;
        }
        pos--;
    }
    if (br->err) return NXH264_ERR_DATA;
    o->n = tc;
    return tc;
}
