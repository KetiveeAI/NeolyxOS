/*
 * NXH264 - internal declarations shared by the decoder's source files
 *
 * Clause numbers in comments refer to ITU-T Rec. H.264 (ISO/IEC 14496-10).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXH264_INTERNAL_H
#define NXH264_INTERNAL_H

#include "nxh264.h"
#include <string.h>
#include <stdlib.h>

#define H264_MAX_SPS        32
#define H264_MAX_PPS        256
#define H264_MAX_REFS       16      /* frames in one reference list */
#define H264_MAX_DPB        16
#define H264_MAX_SLOTS      (H264_MAX_DPB + 4)  /* picture buffers: DPB + current + output slack */
#define H264_MAX_MMCO       66
#define H264_RBSP_PAD       16      /* zero bytes after every RBSP buffer */

enum { H264_SLICE_P = 0, H264_SLICE_B = 1, H264_SLICE_I = 2 };

static inline int h264_clip3(int lo, int hi, int v) { return v < lo ? lo : (v > hi ? hi : v); }
static inline int h264_clip_u8(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }
static inline int h264_abs(int v) { return v < 0 ? -v : v; }
static inline int h264_min(int a, int b) { return a < b ? a : b; }
static inline int h264_max(int a, int b) { return a > b ? a : b; }
static inline int h264_median(int a, int b, int c) {
    int mn = h264_min(a, b), mx = h264_max(a, b);
    return h264_max(mn, h264_min(mx, c));
}

/* ---------------------------------------------------------------- bit reader
 * Reads an RBSP (emulation prevention bytes already removed) MSB first.
 * The buffer has H264_RBSP_PAD zero bytes after the data, so a 5-byte load
 * at any position up to `end` stays inside it. Reading past `end` returns
 * zero-padded bits and sets `err`; the position never passes `end`. */
typedef struct {
    const uint8_t *buf;
    size_t pos;         /* in bits */
    size_t end;         /* in bits */
    int    err;
} h264_br_t;

static inline uint32_t h264_br_peek32(const h264_br_t *b) {
    const uint8_t *p = b->buf + (b->pos >> 3);
    uint64_t v = ((uint64_t)p[0] << 32) | ((uint64_t)p[1] << 24) | ((uint64_t)p[2] << 16) |
                 ((uint64_t)p[3] << 8) | p[4];
    return (uint32_t)(v >> (8 - (b->pos & 7)));
}
static inline void h264_br_skip(h264_br_t *b, unsigned n) {
    if (n > b->end - b->pos) { b->pos = b->end; b->err = 1; }
    else b->pos += n;
}
/* n in 1..32 */
static inline uint32_t h264_br_read(h264_br_t *b, unsigned n) {
    uint32_t v = h264_br_peek32(b) >> (32 - n);
    h264_br_skip(b, n);
    return v;
}
static inline uint32_t h264_br_bit(h264_br_t *b) { return h264_br_read(b, 1); }
static inline size_t h264_br_left(const h264_br_t *b) { return b->end - b->pos; }

uint32_t h264_ue(h264_br_t *b);     /* ue(v), 9.1 */
int32_t  h264_se(h264_br_t *b);     /* se(v), 9.1.1 */
/* Count of leading zero bits of a non-zero 32-bit value. */
int h264_clz32(uint32_t v);

/* Copy a NAL unit payload without its emulation prevention bytes (7.4.1).
 * dst needs size + H264_RBSP_PAD bytes. Returns the RBSP length in bytes. */
size_t h264_unescape(uint8_t *dst, const uint8_t *src, size_t size);
/* Position (in bits) of the rbsp_stop_one_bit, i.e. the number of data
 * bits before the trailing bits (7.3.2.11); 0 when there is none. */
size_t h264_rbsp_data_bits(const uint8_t *rbsp, size_t size);

/* ------------------------------------------------------------ parameter sets */
typedef struct {
    uint8_t  valid;
    uint8_t  over_limit;            /* picture size above the configured limits */
    const char *unsupported;        /* reason, or NULL when decodable */
    uint8_t  profile_idc, constraint_flags, level_idc, id;
    uint8_t  chroma_format_idc;
    uint8_t  scaling_present;       /* seq_scaling_matrix_present_flag */
    uint8_t  sl_present;            /* bit i: list i was coded */
    uint8_t  sl_default;            /* bit i: list i says "use the default" */
    uint8_t  sl4[6][16];            /* coded order (zig-zag) */
    uint8_t  sl8[2][64];
    uint8_t  log2_max_frame_num;
    uint8_t  poc_type;
    uint8_t  log2_max_poc_lsb;
    uint8_t  delta_pic_order_always_zero;
    int32_t  offset_for_non_ref_pic;
    int32_t  offset_for_top_to_bottom;
    uint16_t num_ref_frames_in_poc_cycle;
    int32_t  offset_for_ref_frame[255];
    uint8_t  max_num_ref_frames;
    uint8_t  gaps_allowed;
    uint8_t  direct_8x8_inference;
    uint16_t mb_width, mb_height;
    uint32_t crop_left, crop_right, crop_top, crop_bottom;  /* luma samples */
    uint8_t  full_range, matrix;
    uint32_t sar_num, sar_den;
    uint8_t  bitstream_restriction;
    uint8_t  num_reorder_frames, max_dec_frame_buffering;
} h264_sps_t;

typedef struct {
    uint8_t  valid;
    const char *unsupported;
    uint8_t  id, sps_id;
    uint8_t  cabac;                 /* entropy_coding_mode_flag */
    uint8_t  bottom_field_pic_order_present;
    uint8_t  num_ref_default[2];    /* 1..32 */
    uint8_t  weighted_pred;
    uint8_t  weighted_bipred_idc;
    int8_t   init_qp;               /* 26 + pic_init_qp_minus26 */
    int8_t   chroma_qp_offset[2];
    uint8_t  deblocking_control_present;
    uint8_t  constrained_intra_pred;
    uint8_t  redundant_pic_cnt_present;
    uint8_t  transform_8x8_mode;
    uint8_t  scaling_present;
    uint8_t  sl_present, sl_default;
    uint8_t  sl4[6][16];
    uint8_t  sl8[2][64];
} h264_pps_t;

/* ------------------------------------------------------------------ pictures */
typedef struct h264_pic {
    uint8_t  *mem;
    uint8_t  *plane[3];
    int       stride[3];
    int16_t (*mv[2])[2];            /* per 4x4 block, frame raster */
    int8_t   *ref_idx[2];           /* per 8x8 block; -1: list not used / intra */
    int8_t   *ref_slot[2];          /* per 8x8 block: slot of the referenced picture */
    int       mb_w, mb_h;
    int       slot;
    int32_t   poc;
    int32_t   frame_num, frame_num_wrap;
    int32_t   long_term_idx;
    uint8_t   ref;                  /* 0: not a reference, 1: short-term, 2: long-term */
    uint8_t   needed_for_output;
    uint8_t   queued;               /* waits in the output queue */
    uint8_t   busy;                 /* the picture being decoded */
    uint8_t   non_existing;         /* inserted for a frame_num gap (8.2.5.2) */
    uint8_t   corrupt, keyframe, slice_type;
    int64_t   pts;
    /* what the frame looks like to the caller */
    int32_t   crop_x, crop_y, vis_w, vis_h;
    uint8_t   full_range, matrix;
    uint32_t  sar_num, sar_den;
} h264_pic_t;

/* ------------------------------------------------------ per-macroblock state */
#define H264_MBF_INTRA   0x01
#define H264_MBF_INXN    0x02       /* Intra 4x4 or 8x8 */
#define H264_MBF_I16     0x04
#define H264_MBF_PCM     0x08
#define H264_MBF_SKIP    0x10
#define H264_MBF_DIRECT  0x20       /* B_Skip or B_Direct_16x16 */
#define H264_MBF_T8      0x40       /* transform_size_8x8_flag */

/* Bits of h264_mb_t.cbf (coded_block_flag of each transform block) */
#define H264_CBF_LUMA_DC    24
#define H264_CBF_CHROMA_DC  25      /* + component */
#define H264_CBF_CHROMA_AC  16      /* + component * 4 + block */

typedef struct {
    uint32_t slice_num;             /* 0: not decoded in this picture */
    uint8_t  flags;
    uint8_t  cbp;                   /* luma bits 0..3, chroma << 4 */
    int8_t   qp, qpc[2];
    uint8_t  chroma_mode;
    uint8_t  direct8;               /* bit per 8x8 block predicted in direct mode */
    int8_t   dbk_idc, dbk_a, dbk_b; /* deblocking: disable idc, FilterOffsetA / B */
    uint8_t  nnz[24];               /* coefficient counts: luma 4x4 raster, then Cb 2x2, Cr 2x2 */
    uint32_t cbf;                   /* CABAC coded_block_flag bits; luma 4x4 in raster order */
    uint16_t coded;                 /* luma 4x4 blocks (raster) with coefficients, for deblocking */
    int8_t   imode[16];             /* Intra4x4/8x8PredMode per 4x4 block (raster), 2 otherwise */
    uint8_t  mvd[2][16][2];         /* |mvd| capped at 255 per 4x4 block (raster), CABAC */
} h264_mb_t;

/* Transform coefficient levels of one block as parsed (index = position
 * in the scan, level != 0). */
typedef struct {
    int     n;
    int32_t level[64];
    uint8_t idx[64];
} h264_coefs_t;

/* -------------------------------------------------------------------- CABAC */
#define H264_CABAC_CTX 436
typedef struct {
    uint32_t  range, offset;
    h264_br_t br;
    uint8_t   st[H264_CABAC_CTX];   /* (pStateIdx << 1) | valMPS */
} h264_cabac_t;

/* -------------------------------------------------------------------- CAVLC */
/* A prefix code as a table indexed by (leading zeros, next 3 bits). */
typedef struct { uint8_t len, val; } h264_vlc_ent_t;
typedef struct { h264_vlc_ent_t e[17 * 8]; } h264_vlc_t;

/* -------------------------------------------------------------------- slice */
typedef struct {
    uint8_t op;
    uint32_t a, b;
} h264_mmco_t;

typedef struct {
    int      type;                  /* H264_SLICE_* */
    int      first_mb;
    int      nal_ref_idc, idr;
    int      pps_id;
    int      frame_num;
    int      idr_pic_id;
    int      redundant_pic_cnt;
    int      poc_lsb;
    int32_t  delta_poc_bottom, delta_poc[2];
    int      direct_spatial;
    int      num_ref[2];
    int      cabac_init_idc;
    int      qp;                    /* SliceQPY */
    int      dbk_idc, dbk_a, dbk_b;
    /* reference list modification commands, kept until the lists exist */
    int      nmod[2];
    uint8_t  mod_op[2][H264_MAX_REFS * 2 + 2];
    uint32_t mod_val[2][H264_MAX_REFS * 2 + 2];
    /* prediction weights (7.4.3.2) */
    int      wp_mode;               /* 0: default, 1: explicit, 2: implicit */
    int      luma_log2_denom, chroma_log2_denom;
    int16_t  lw[2][H264_MAX_REFS], lo[2][H264_MAX_REFS];
    int16_t  cw[2][H264_MAX_REFS][2], co[2][H264_MAX_REFS][2];
    /* reference picture marking */
    int      no_output_of_prior_pics, long_term_reference;
    int      adaptive_marking;
    int      nmmco;
    h264_mmco_t mmco[H264_MAX_MMCO];
} h264_slice_hdr_t;

/* -------------------------------------------------------------------- decoder */
struct nxh264 {
    /* limits */
    int32_t max_width, max_height;
    int64_t max_pixels, max_dpb_bytes;

    int     nal_length_size;        /* 0: Annex B */
    const char *unsupported;        /* reason of the last UNSUPPORTED result */

    h264_sps_t sps[H264_MAX_SPS];
    h264_pps_t pps[H264_MAX_PPS];
    h264_sps_t asps;                /* copies in use by the current picture / slice */
    h264_pps_t apps;
    int        have_asps;

    uint8_t *rbsp;                  /* current NAL unit without emulation prevention */
    size_t   rbsp_cap;

    /* CAVLC tables, built once in nxh264_create and read-only afterwards */
    h264_vlc_t vlc_coeff_token[3];
    h264_vlc_t vlc_coeff_token_cdc;
    h264_vlc_t vlc_total_zeros[15];
    h264_vlc_t vlc_total_zeros_cdc[3];
    h264_vlc_t vlc_run_before[7];

    /* picture buffers */
    h264_pic_t pics[H264_MAX_SLOTS];
    int        dpb_size;            /* frames the DPB may hold */
    int        num_reorder;         /* pictures that may precede any picture in decoding order
                                       and follow it in output order */
    h264_pic_t *outq[H264_MAX_SLOTS + 1];
    int        outq_len;
    int        outq_rd;             /* entries already handed to the caller */
    h264_pic_t *last_out;           /* picture handed out by the last get_frame */
    int        max_long_term_idx;   /* MaxLongTermFrameIdx, -1: none */

    /* picture in progress */
    h264_pic_t *cur;
    h264_mb_t  *mbs;
    int        mb_w, mb_h, mb_count;
    uint32_t   slice_num;
    int        mbs_decoded;
    int        pic_error;
    h264_slice_hdr_t first;         /* header of the picture's first slice */
    int        last_first_mb;
    int        wait_intra;          /* after reset: skip pictures until an intra picture */
    int        skipping;            /* slices of the picture described by `first` are dropped */
    int64_t    cur_pts;
    int32_t    cur_poc_top, cur_poc_bottom, cur_poc_msb;
    int        cur_had_mmco5;
    h264_pic_t *last_decoded;       /* source for concealment */
    int64_t    pic_bytes;           /* size of one picture buffer */

    /* picture order count state (8.2.1) */
    int32_t prev_poc_msb, prev_poc_lsb;
    int32_t prev_frame_num, prev_frame_num_offset;
    int32_t prev_ref_frame_num;
    int     prev_had_mmco5;
    int32_t frame_num_offset;

    /* slice in progress */
    h264_slice_hdr_t sh;
    h264_pic_t *ref[2][H264_MAX_REFS + 1];
    int8_t     col_to_l0[H264_MAX_SLOTS];       /* temporal direct: slot -> refIdxL0 */
    int16_t    dist_scale[H264_MAX_REFS];       /* DistScaleFactor per refIdxL0 (8.4.1.2.3) */
    uint8_t    td_plain[H264_MAX_REFS];         /* temporal direct: use mvCol unscaled */
    int16_t    impl_w1[H264_MAX_REFS][H264_MAX_REFS];  /* implicit bi-prediction weight w1 */
    uint16_t   ls4[6][6][16];       /* LevelScale4x4 [list][qp % 6][raster] (8.5.9) */
    uint16_t   ls8[2][6][64];       /* LevelScale8x8 */
    int8_t     qpc_tab[2][52];      /* QPc per QPy for Cb, Cr */

    /* macroblock in progress */
    int        mb_x, mb_y, mb_addr;
    h264_mb_t *mb, *mbA, *mbB, *mbC, *mbD;      /* neighbours; NULL when not available */
    int        qp;                  /* QPY of the previous macroblock */
    int        last_dqp;            /* mb_qp_delta of the previous macroblock (CABAC context) */
    int        intra_avail;         /* bit 0 left, 1 top, 2 top-right, 3 top-left (for intra prediction) */
    int16_t    luma[256];           /* residual: luma 4x4 block b at b*16, 8x8 block k at k*64 */
    int16_t    chroma[2][64];       /* chroma 4x4 block b at b*16 */
    uint32_t   luma_nz;             /* bit per luma4x4BlkIdx: the block has residual */
    uint8_t    chroma_nz[2];        /* bit per chroma 4x4 block */
    h264_coefs_t coefs;

    h264_br_t    br;
    h264_cabac_t cabac;
};

/* ------------------------------------------------------------------- tables */
extern const uint8_t h264_zigzag4[16];          /* scan index -> raster position */
extern const uint8_t h264_zigzag8[64];
extern const uint8_t h264_blk_x[16], h264_blk_y[16];    /* luma4x4BlkIdx -> position in 4-sample units */
extern const uint8_t h264_blk_idx[4][4];        /* [y][x] -> luma4x4BlkIdx */
extern const uint8_t h264_norm4[6][3];
extern const uint8_t h264_norm8[6][6];
extern const uint8_t h264_default4_intra[16], h264_default4_inter[16];
extern const uint8_t h264_default8_intra[64], h264_default8_inter[64];
extern const uint8_t h264_qpc[52];
extern const int8_t  h264_cabac_init[4][H264_CABAC_CTX][2];  /* [0] I slices, [1 + cabac_init_idc] P / B */
extern const uint8_t h264_cabac_range_lps[64][4];
extern const uint8_t h264_cabac_trans_lps[64];
extern const uint8_t h264_sig8_ctx[63], h264_last8_ctx[63];
extern const uint8_t h264_alpha[52], h264_beta[52], h264_tc0[52][3];
extern const uint8_t h264_cbp_intra[48], h264_cbp_inter[48];
extern const uint8_t h264_ct_len[3][4][17], h264_ct_bits[3][4][17];
extern const uint8_t h264_ctc_len[4][5], h264_ctc_bits[4][5];
extern const uint8_t h264_tz_len[15][16], h264_tz_bits[15][16];
extern const uint8_t h264_tzc_len[3][4], h264_tzc_bits[3][4];
extern const uint8_t h264_rb_len[7][15], h264_rb_bits[7][15];

/* ------------------------------------------------------------ parameter sets */
int h264_parse_sps(nxh264_t *d, h264_br_t *br);
int h264_parse_pps(nxh264_t *d, h264_br_t *br);
/* LevelScale tables and chroma QP tables for d->asps / d->apps. */
void h264_build_dequant(nxh264_t *d);

/* -------------------------------------------------------------------- slice */
int h264_parse_slice_header(nxh264_t *d, h264_br_t *br, int nal_ref_idc, int nal_type,
                            h264_slice_hdr_t *sh);
/* Decode the macroblocks of the slice whose header is d->sh; d->br is
 * positioned at slice_data(). */
int h264_decode_slice_data(nxh264_t *d);

/* --------------------------------------------------------------- macroblock */
/* Set d->mb and the neighbour pointers for macroblock `addr`. */
void h264_mb_begin(nxh264_t *d, int addr);
int  h264_decode_mb(nxh264_t *d);           /* macroblock_layer(), 7.3.5 */
int  h264_decode_skip_mb(nxh264_t *d);      /* P_Skip / B_Skip */

/* -------------------------------------------------------------------- CAVLC */
int h264_cavlc_init_tables(nxh264_t *d);
/* residual_block_cavlc (7.3.5.3.2): max_coef coefficients, nC as derived
 * in 9.2.1. Fills d->coefs and returns TotalCoeff, or a negative error. */
int h264_cavlc_residual(nxh264_t *d, int nC, int max_coef);

/* -------------------------------------------------------------------- CABAC */
int  h264_cabac_start(nxh264_t *d, h264_br_t *br);      /* 9.3.1.2 */
void h264_cabac_init_contexts(nxh264_t *d, int table, int qp);  /* 9.3.1.1 */
int  h264_cabac_decision(h264_cabac_t *c, int ctx);
int  h264_cabac_bypass(h264_cabac_t *c);
int  h264_cabac_terminate(h264_cabac_t *c);
/* residual_block_cabac (7.3.5.3.3) for ctxBlockCat `cat`; `cbf_inc` is the
 * ctxIdxInc of coded_block_flag (ignored for cat 5). Returns the number of
 * non-zero coefficients (0 when coded_block_flag is 0). */
int  h264_cabac_residual(nxh264_t *d, int cat, int cbf_inc, int max_coef);
/* Syntax elements of the macroblock layer (9.3.2, 9.3.3.1). */
int  h264_cabac_mb_skip(nxh264_t *d);
int  h264_cabac_mb_type(nxh264_t *d);       /* same numbering as the ue(v) mb_type of the slice type */
int  h264_cabac_sub_mb_type(nxh264_t *d);
int  h264_cabac_ref_idx(nxh264_t *d, int list, int x8, int y8);
int  h264_cabac_mvd(nxh264_t *d, int list, int x4, int y4, int comp);
int  h264_cabac_qp_delta(nxh264_t *d);
int  h264_cabac_chroma_mode(nxh264_t *d);
int  h264_cabac_intra_mode(nxh264_t *d);    /* -1: use the predicted mode, else rem_intra_pred_mode */
int  h264_cabac_cbp(nxh264_t *d);
int  h264_cabac_t8_flag(nxh264_t *d);

/* -------------------------------------------------------------------- intra */
void h264_intra4x4_pred(uint8_t *dst, int stride, int mode, int avail);
void h264_intra8x8_pred(uint8_t *dst, int stride, int mode, int avail);
void h264_intra16x16_pred(uint8_t *dst, int stride, int mode, int avail);
void h264_intra_chroma_pred(uint8_t *dst, int stride, int mode, int avail);

/* -------------------------------------------------------------------- inter */
/* Motion vector prediction (8.4.1.3) for the partition whose top-left 4x4
 * block is (x4, y4) inside the macroblock; shape 0: none, 1: 16x8, 2: 8x16. */
void h264_mv_pred(nxh264_t *d, int list, int x4, int y4, int w4, int ref, int shape, int mvp[2]);
void h264_pskip_mv(nxh264_t *d, int mv[2]);             /* 8.4.1.1 */
/* Direct prediction of the 8x8 blocks in `mask` (8.4.1.2). */
void h264_direct_pred(nxh264_t *d, int mask);
void h264_fill_mv(nxh264_t *d, int list, int x4, int y4, int w4, int h4, int mvx, int mvy);
void h264_fill_ref(nxh264_t *d, int list, int x8, int y8, int w8, int h8, int ref);
/* Motion-compensated prediction of a w x h luma block at (x, y) inside
 * the macroblock, using the vectors stored for its top-left 4x4 block. */
void h264_mc_block(nxh264_t *d, int x, int y, int w, int h);
/* Tables for temporal direct and implicit weights; call after the lists are final. */
void h264_inter_slice_setup(nxh264_t *d);

/* ---------------------------------------------------------------- transform */
void h264_idct4_add(uint8_t *dst, int stride, const int16_t *c);
void h264_idct8_add(uint8_t *dst, int stride, const int16_t *c);
void h264_luma_dc_dequant(int16_t *luma, const int32_t *dc, int qp, int ls00);   /* 8.5.10 */
void h264_chroma_dc_dequant(int16_t *chroma, const int32_t *dc, int qp, int ls00);  /* 8.5.11 */

/* ------------------------------------------------------------------ deblock */
void h264_deblock_picture(nxh264_t *d);

/* ---------------------------------------------------------------------- DPB */
void h264_dpb_free_all(nxh264_t *d);
void h264_dpb_output(nxh264_t *d, h264_pic_t *p);      /* move a picture to the output queue */
void h264_sliding_window(nxh264_t *d);       /* 8.2.5.3 */
/* Drop every picture (references and waiting output); keeps buffers. */
void h264_dpb_clear(nxh264_t *d);
int  h264_dpb_configure(nxh264_t *d);        /* sizes from d->asps */
int  h264_dpb_get_free(nxh264_t *d, h264_pic_t **out);
void h264_dpb_output_all(nxh264_t *d);
int  h264_ref_list_build(nxh264_t *d);       /* 8.2.4: initialisation + modification */
int  h264_ref_marking(nxh264_t *d);          /* 8.2.5, for the current picture */
void h264_dpb_store_current(nxh264_t *d);    /* C.4.5: store / bump */
void h264_frame_num_gap(nxh264_t *d, int frame_num);    /* 8.2.5.2 */

#endif /* NXH264_INTERNAL_H */
