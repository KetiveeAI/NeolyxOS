/*
 * mkpcm - writes a small H.264 stream made of I_PCM macroblocks only
 *
 * libx264 practically never emits I_PCM, so the streams that test this
 * macroblock type are built here, bit by bit, from the syntax of ITU-T
 * H.264 clause 7.3: one SPS, one PPS and two IDR pictures of 48x32 with
 * pseudo-random samples. With "cabac" the macroblock types and the end of
 * slice flags go through a small CABAC encoder (9.3.4), which exercises
 * the decoder's restart of the arithmetic decoder after the PCM samples.
 * Host only (stdio). The output is decoded by ffmpeg for the reference
 * checksums, like every other fixture.
 *
 * Build (from the repository root):
 *   gcc -std=c11 -O2 -Wall -Wextra -o mkpcm nxvideo/src/codecs/h264/tests/mkpcm.c \
 *       nxvideo/src/codecs/h264/h264_tables.c
 * Use: mkpcm cavlc|cabac out.h264
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "../h264_internal.h"
#include <stdio.h>

#define MB_W 3
#define MB_H 2

typedef struct {
    uint8_t buf[8192];
    size_t  bits;
} bw_t;

static void put_bit(bw_t *w, int b) {
    if (w->bits / 8 >= sizeof w->buf) return;
    if (b) w->buf[w->bits / 8] |= (uint8_t)(0x80 >> (w->bits & 7));
    w->bits++;
}
static void put_bits(bw_t *w, uint32_t v, int n) {
    for (int i = n - 1; i >= 0; i--) put_bit(w, (int)(v >> i & 1));
}
static void put_ue(bw_t *w, uint32_t v) {
    int len = 0;
    for (uint32_t t = v + 1; t > 1; t >>= 1) len++;
    put_bits(w, 0, len);
    put_bits(w, v + 1, len + 1);
}
static void put_se(bw_t *w, int v) { put_ue(w, v > 0 ? (uint32_t)(2 * v - 1) : (uint32_t)(-2 * v)); }
static void align(bw_t *w, int bit) { while (w->bits & 7) put_bit(w, bit); }
static void trailing(bw_t *w) { put_bit(w, 1); align(w, 0); }

/* NAL unit with start code and emulation prevention (7.4.1) */
static void write_nal(FILE *f, int header, const bw_t *w) {
    static const uint8_t sc[4] = { 0, 0, 0, 1 };
    size_t n = w->bits / 8;
    int zeros = 0;
    fwrite(sc, 1, 4, f);
    fputc(header, f);
    for (size_t i = 0; i < n; i++) {
        if (zeros >= 2 && w->buf[i] <= 3) {
            fputc(3, f);
            zeros = 0;
        }
        fputc(w->buf[i], f);
        zeros = w->buf[i] == 0 ? zeros + 1 : 0;
    }
}

/* CABAC encoder, 9.3.4.2 to 9.3.4.5 */
typedef struct {
    bw_t    *w;
    uint32_t low, range;
    int      outstanding, first;
    uint8_t  st[3];             /* contexts 3..5: pStateIdx << 1 | valMPS */
} enc_t;

static void enc_start(enc_t *e) {
    e->low = 0;
    e->range = 510;
    e->outstanding = 0;
    e->first = 1;
}
static void enc_put(enc_t *e, int b) {
    if (e->first) e->first = 0;
    else put_bit(e->w, b);
    while (e->outstanding > 0) {
        put_bit(e->w, !b);
        e->outstanding--;
    }
}
static void enc_renorm(enc_t *e) {
    while (e->range < 256) {
        if (e->low < 256) enc_put(e, 0);
        else if (e->low >= 512) { e->low -= 512; enc_put(e, 1); }
        else { e->low -= 256; e->outstanding++; }
        e->range <<= 1;
        e->low <<= 1;
    }
}
static void enc_decision(enc_t *e, int ctx, int bin) {
    int p = e->st[ctx] >> 1, mps = e->st[ctx] & 1;
    uint32_t lps = h264_cabac_range_lps[p][(e->range >> 6) & 3];
    e->range -= lps;
    if (bin != mps) {
        e->low += e->range;
        e->range = lps;
        if (p == 0) mps = !mps;
        p = h264_cabac_trans_lps[p];
    } else if (p < 62) {
        p++;
    }
    e->st[ctx] = (uint8_t)(p << 1 | mps);
    enc_renorm(e);
}
static void enc_terminate(enc_t *e, int bin) {
    e->range -= 2;
    if (bin) {
        e->low += e->range;
        e->range = 2;
        enc_renorm(e);
        enc_put(e, (int)(e->low >> 9 & 1));
        put_bits(e->w, ((e->low >> 7) & 3) | 1, 2);     /* ends with the stop bit */
    } else {
        enc_renorm(e);
    }
}

int main(int argc, char **argv) {
    int cabac;
    FILE *f;
    bw_t w;
    uint32_t rng = 0x1234abcdu;

    if (argc != 3 || (strcmp(argv[1], "cavlc") != 0 && strcmp(argv[1], "cabac") != 0)) {
        fprintf(stderr, "usage: mkpcm cavlc|cabac out.h264\n");
        return 1;
    }
    cabac = strcmp(argv[1], "cabac") == 0;
    f = fopen(argv[2], "wb");
    if (!f) return 1;

    /* sequence parameter set (7.3.2.1.1) */
    memset(&w, 0, sizeof w);
    put_bits(&w, cabac ? 77 : 66, 8);       /* profile_idc: Main / Baseline */
    put_bits(&w, cabac ? 0x40 : 0xC0, 8);   /* constraint_set flags */
    put_bits(&w, 30, 8);                    /* level_idc */
    put_ue(&w, 0);                          /* seq_parameter_set_id */
    put_ue(&w, 0);                          /* log2_max_frame_num_minus4 */
    put_ue(&w, 2);                          /* pic_order_cnt_type */
    put_ue(&w, 1);                          /* max_num_ref_frames */
    put_bit(&w, 0);                         /* gaps_in_frame_num_value_allowed_flag */
    put_ue(&w, MB_W - 1);
    put_ue(&w, MB_H - 1);
    put_bit(&w, 1);                         /* frame_mbs_only_flag */
    put_bit(&w, 1);                         /* direct_8x8_inference_flag */
    put_bit(&w, 0);                         /* frame_cropping_flag */
    put_bit(&w, 0);                         /* vui_parameters_present_flag */
    trailing(&w);
    write_nal(f, 0x67, &w);

    /* picture parameter set (7.3.2.2) */
    memset(&w, 0, sizeof w);
    put_ue(&w, 0);                          /* pic_parameter_set_id */
    put_ue(&w, 0);                          /* seq_parameter_set_id */
    put_bit(&w, cabac);                     /* entropy_coding_mode_flag */
    put_bit(&w, 0);                         /* bottom_field_pic_order_in_frame_present_flag */
    put_ue(&w, 0);                          /* num_slice_groups_minus1 */
    put_ue(&w, 0);
    put_ue(&w, 0);                          /* num_ref_idx_l0 / l1_default_active_minus1 */
    put_bit(&w, 0);                         /* weighted_pred_flag */
    put_bits(&w, 0, 2);                     /* weighted_bipred_idc */
    put_se(&w, 0);                          /* pic_init_qp_minus26 */
    put_se(&w, 0);                          /* pic_init_qs_minus26 */
    put_se(&w, 0);                          /* chroma_qp_index_offset */
    put_bit(&w, 1);                         /* deblocking_filter_control_present_flag */
    put_bit(&w, 0);                         /* constrained_intra_pred_flag */
    put_bit(&w, 0);                         /* redundant_pic_cnt_present_flag */
    trailing(&w);
    write_nal(f, 0x68, &w);

    for (int pic = 0; pic < 2; pic++) {
        enc_t e;
        memset(&w, 0, sizeof w);
        put_ue(&w, 0);                      /* first_mb_in_slice */
        put_ue(&w, 7);                      /* slice_type: I, all slices */
        put_ue(&w, 0);                      /* pic_parameter_set_id */
        put_bits(&w, 0, 4);                 /* frame_num */
        put_ue(&w, (uint32_t)pic);          /* idr_pic_id */
        put_bit(&w, 0);                     /* no_output_of_prior_pics_flag */
        put_bit(&w, 0);                     /* long_term_reference_flag */
        put_se(&w, 0);                      /* slice_qp_delta: SliceQPY 26 */
        put_ue(&w, pic);                    /* disable_deblocking_filter_idc: 0, then 1 */
        if (pic == 0) {
            put_se(&w, 0);
            put_se(&w, 0);                  /* slice_alpha_c0_offset_div2, slice_beta_offset_div2 */
        }
        if (cabac) {
            align(&w, 1);                   /* cabac_alignment_one_bit */
            e.w = &w;
            for (int i = 0; i < 3; i++) {
                /* 9.3.1.1 for contexts 3..5 (mb_type of I slices), SliceQPY 26 */
                int m = h264_cabac_init[0][3 + i][0], n = h264_cabac_init[0][3 + i][1];
                int pre = h264_clip3(1, 126, ((m * 26) >> 4) + n);
                e.st[i] = (uint8_t)(pre <= 63 ? ((63 - pre) << 1) : (((pre - 64) << 1) | 1));
            }
            enc_start(&e);
        }
        for (int mb = 0; mb < MB_W * MB_H; mb++) {
            if (cabac) {
                /* mb_type I_PCM: bin 0 = 1 with ctxIdxInc = neighbours that are
                 * not I_NxN (9.3.3.1.1.3), then the terminating bin */
                int inc = (mb % MB_W > 0) + (mb >= MB_W);
                enc_decision(&e, inc, 1);
                enc_terminate(&e, 1);
            } else {
                put_ue(&w, 25);             /* mb_type I_PCM */
            }
            align(&w, 0);                   /* pcm_alignment_zero_bit */
            for (int i = 0; i < 384; i++) {
                rng = rng * 1664525u + 1013904223u;
                /* luma: any value; a smooth ramp in the second picture */
                put_bits(&w, pic ? (uint32_t)((mb * 37 + i) & 255) : rng >> 24, 8);
            }
            if (cabac) {
                enc_start(&e);              /* 9.3.1.2: the engine starts again */
                enc_terminate(&e, mb == MB_W * MB_H - 1);   /* end_of_slice_flag */
            }
        }
        if (cabac) align(&w, 0);            /* the encoder flush wrote the stop bit */
        else trailing(&w);
        write_nal(f, 0x65, &w);
    }
    return fclose(f) == 0 ? 0 : 1;
}
