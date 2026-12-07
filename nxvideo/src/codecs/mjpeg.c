/*
 * NXVideo - Motion JPEG / JPEG decoder (baseline and extended sequential
 * Huffman, 8-bit samples)
 *
 * Each packet is one complete JPEG picture. Supported:
 *   - markers SOI, SOF0, SOF1, DHT, DQT (8- and 16-bit tables), DRI,
 *     SOS, RST0..7, EOI; APPn and COM are skipped
 *   - interleaved and non-interleaved scans (every component decoded once)
 *   - 1 component -> GRAY8; 3 components (Y'CbCr), Cb and Cr sampled
 *     alike, Y sampled 1x1 / 2x1 / 2x2 times that -> YUV444P / YUV422P /
 *     YUV420P (so Y 2x2 + C 1x2, as ffmpeg writes 4:2:2, is accepted)
 *   - packets without DHT (common in Motion JPEG): the Huffman tables of
 *     ITU-T T.81 Annex K are used until a DHT replaces them
 *   - AVI1 interlaced Motion JPEG (two fields, two JPEG images in one
 *     packet): only the first field is decoded and returned, at the
 *     field's own size (half the stream's height)
 * Refused with NXVIDEO_ERROR_UNSUPPORTED: progressive (SOF2), lossless,
 * hierarchical and arithmetic coding, 12-bit samples, 4-component (CMYK)
 * pictures, RGB-coded pictures (Adobe transform 0 or component ids
 * 'R','G','B'), other sampling layouts (4:4:0, 4:1:1, ...), and the DNL
 * marker (height 0 in SOF).
 *
 * Output: frames from a pool, full_range = 1, matrix = BT.601, keyframe =
 * 1, pts / duration copied from the packet.
 *
 * Packets are hostile input: every segment length is checked against the
 * packet, the bit reader never reads past the packet (bits needed beyond
 * the entropy-coded data are an error), Huffman tables are checked for
 * over-subscription, and every block is checked to lie inside its plane.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "../nxv_internal.h"

#define MJPEG_POOL_FRAMES 8     /* frames the caller may hold at once */

/* ---------------------------------------------------------------------------
 * Huffman tables
 * -------------------------------------------------------------------------*/

typedef struct {
    uint8_t  vals[256];
    uint16_t fast[256];         /* codes up to 8 bits: (length << 8) | value; 0 = longer */
    int32_t  maxcode[17];       /* largest code of each length, -1 when none */
    int32_t  valoff[17];        /* vals index of a code of length l = valoff[l] + code */
    int32_t  count;
    int      valid;
} huff_t;

/* Build a canonical Huffman table (T.81 Annex C). counts[i] is the number
 * of codes of length i + 1. Fails on more than 256 codes or when the
 * lengths ask for more codes than exist (over-subscribed). */
static nxvideo_error_t huff_build(huff_t *h, const uint8_t counts[16], const uint8_t *vals) {
    int32_t code = 0, k = 0, total = 0;
    for (int i = 0; i < 16; i++) total += counts[i];
    if (total > 256) return NXVIDEO_ERROR_DECODE;
    memset(h, 0, sizeof *h);
    memcpy(h->vals, vals, (size_t)total);
    for (int l = 1; l <= 16; l++) {
        int n = counts[l - 1];
        h->valoff[l] = k - code;
        for (int i = 0; i < n; i++) {
            if (code >= (1 << l)) return NXVIDEO_ERROR_DECODE;
            if (l <= 8) {
                int shift = 8 - l;
                for (int j = 0; j < (1 << shift); j++)
                    h->fast[(code << shift) | j] = (uint16_t)((l << 8) | vals[k]);
            }
            code++;
            k++;
        }
        h->maxcode[l] = n ? code - 1 : -1;
        code <<= 1;
    }
    h->count = total;
    h->valid = 1;
    return NXVIDEO_SUCCESS;
}

/* ITU-T T.81 Annex K.3 typical tables */
static const uint8_t k_dc_lum_bits[16] = { 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0 };
static const uint8_t k_dc_chr_bits[16] = { 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0 };
static const uint8_t k_dc_vals[12] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
static const uint8_t k_ac_lum_bits[16] = { 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d };
static const uint8_t k_ac_lum_vals[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
    0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
    0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
    0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
    0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
    0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
    0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa,
};
static const uint8_t k_ac_chr_bits[16] = { 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77 };
static const uint8_t k_ac_chr_vals[162] = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71,
    0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0,
    0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
    0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
    0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
    0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
    0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5,
    0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
    0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
    0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa,
};

/* zig-zag index -> natural (row-major) index */
static const uint8_t k_natural[64] = {
     0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

/* ---------------------------------------------------------------------------
 * Entropy-coded data bit reader
 *
 * Reads bytes from p[pos..end), undoing 0xFF 0x00 stuffing. At a marker
 * (0xFF followed by anything else) or at the end of the packet it stops
 * and appends zero bits instead; consuming one of those zero bits sets err.
 * -------------------------------------------------------------------------*/

typedef struct {
    const uint8_t *p;
    size_t   pos, end;
    uint64_t acc;           /* the low nbits bits are unread */
    int      nbits;
    int      fill;          /* how many of the low bits are made-up zeros */
    int      stopped;       /* at a marker or the end of the packet */
    int      err;
} bitrd_t;

static void br_init(bitrd_t *b, const uint8_t *p, size_t pos, size_t end) {
    memset(b, 0, sizeof *b);
    b->p = p;
    b->pos = pos;
    b->end = end;
}

static void br_refill(bitrd_t *b) {
    while (b->nbits <= 56) {
        uint32_t byte = 0;
        if (!b->stopped) {
            if (b->pos >= b->end) {
                b->stopped = 1;
            } else if (b->p[b->pos] != 0xFF) {
                byte = b->p[b->pos++];
            } else if (b->pos + 1 < b->end && b->p[b->pos + 1] == 0x00) {
                byte = 0xFF;
                b->pos += 2;
            } else {
                b->stopped = 1;     /* a marker: leave pos on its 0xFF */
            }
        }
        if (b->stopped) b->fill += 8;
        b->acc = (b->acc << 8) | byte;
        b->nbits += 8;
    }
}

/* Next n bits (1..16) without consuming them. */
static uint32_t br_peek(bitrd_t *b, int n) {
    if (b->nbits < n) br_refill(b);
    return (uint32_t)(b->acc >> (b->nbits - n)) & ((1u << n) - 1u);
}

static void br_skip(bitrd_t *b, int n) {
    b->nbits -= n;
    if (b->nbits < b->fill) {       /* used a bit that is not in the data */
        b->err = 1;
        b->fill = b->nbits;
    }
}

static uint32_t br_get(bitrd_t *b, int n) {
    uint32_t v;
    if (n == 0) return 0;
    v = br_peek(b, n);
    br_skip(b, n);
    return v;
}

/* One Huffman symbol, or -1 (no such code, or out of data). */
static int huff_decode(bitrd_t *b, const huff_t *h) {
    uint32_t look;
    if (b->nbits < 16) br_refill(b);
    look = br_peek(b, 8);
    if (h->fast[look]) {
        br_skip(b, h->fast[look] >> 8);
        return b->err ? -1 : (h->fast[look] & 0xFF);
    }
    for (int l = 9; l <= 16; l++) {
        int32_t code = (int32_t)br_peek(b, l);
        if (code <= h->maxcode[l]) {
            int32_t idx = h->valoff[l] + code;
            if (idx < 0 || idx >= h->count) { b->err = 1; return -1; }
            br_skip(b, l);
            return b->err ? -1 : h->vals[idx];
        }
    }
    b->err = 1;
    return -1;
}

/* T.81 F.12: the s-bit magnitude v as a signed value */
static int32_t extend(uint32_t v, int s) {
    if (s == 0) return 0;
    return v < (1u << (s - 1)) ? (int32_t)v - (int32_t)(1u << s) + 1 : (int32_t)v;
}

/* ---------------------------------------------------------------------------
 * Inverse DCT
 *
 * Separable 8-point IDCT in the Loeffler / Ligtenberg / Moschytz
 * factorisation with 12-bit fixed-point constants. 64-bit intermediates:
 * coefficients are clamped to 16 bits before this, so nothing overflows
 * whatever the input. Output is clamped to 0..255.
 * -------------------------------------------------------------------------*/

#define FIX(x) ((int64_t)((x) * 4096.0 + 0.5))

/* Floor division by 2^s without relying on the implementation-defined
 * right shift of negative numbers. */
static int64_t sar(int64_t v, int s) {
    return v >= 0 ? (v >> s) : -(((-v) - 1) >> s) - 1;
}

static void idct_1d(const int64_t s[8], int64_t out[8], int64_t bias, int shift) {
    int64_t t0, t1, t2, t3, p1, p2, p3, p4, p5, x0, x1, x2, x3;
    /* even part */
    p2 = s[2];
    p3 = s[6];
    p1 = (p2 + p3) * FIX(0.5411961);
    t2 = p1 + p3 * -FIX(1.847759065);
    t3 = p1 + p2 * FIX(0.765366865);
    t0 = (s[0] + s[4]) * 4096;
    t1 = (s[0] - s[4]) * 4096;
    x0 = t0 + t3 + bias;
    x3 = t0 - t3 + bias;
    x1 = t1 + t2 + bias;
    x2 = t1 - t2 + bias;
    /* odd part */
    t0 = s[7];
    t1 = s[5];
    t2 = s[3];
    t3 = s[1];
    p3 = t0 + t2;
    p4 = t1 + t3;
    p1 = t0 + t3;
    p2 = t1 + t2;
    p5 = (p3 + p4) * FIX(1.175875602);
    t0 = t0 * FIX(0.298631336);
    t1 = t1 * FIX(2.053119869);
    t2 = t2 * FIX(3.072711026);
    t3 = t3 * FIX(1.501321110);
    p1 = p5 + p1 * -FIX(0.899976223);
    p2 = p5 + p2 * -FIX(2.562915447);
    p3 = p3 * -FIX(1.961570560);
    p4 = p4 * -FIX(0.390180644);
    t3 += p1 + p4;
    t2 += p2 + p3;
    t1 += p2 + p4;
    t0 += p1 + p3;
    out[0] = sar(x0 + t3, shift);
    out[7] = sar(x0 - t3, shift);
    out[1] = sar(x1 + t2, shift);
    out[6] = sar(x1 - t2, shift);
    out[2] = sar(x2 + t1, shift);
    out[5] = sar(x2 - t1, shift);
    out[3] = sar(x3 + t0, shift);
    out[4] = sar(x3 - t0, shift);
}

static void idct_block(const int32_t in[64], uint8_t *dst, size_t stride) {
    int64_t tmp[64], s[8], o[8];
    for (int c = 0; c < 8; c++) {
        for (int r = 0; r < 8; r++) s[r] = in[r * 8 + c];
        idct_1d(s, o, 512, 10);
        for (int r = 0; r < 8; r++) tmp[r * 8 + c] = o[r];
    }
    for (int r = 0; r < 8; r++) {
        uint8_t *d = dst + (size_t)r * stride;
        /* + 128 level shift, folded into the rounding bias */
        idct_1d(&tmp[r * 8], o, ((int64_t)1 << 16) + ((int64_t)128 << 17), 17);
        for (int c = 0; c < 8; c++) d[c] = (uint8_t)(o[c] < 0 ? 0 : o[c] > 255 ? 255 : o[c]);
    }
}

/* ---------------------------------------------------------------------------
 * Decoder state
 * -------------------------------------------------------------------------*/

typedef struct {
    int      id;
    int      h, v;          /* sampling factors */
    int      tq;            /* quantisation table */
    int      td, ta;        /* Huffman tables of the current scan */
    int      plane;         /* output plane */
    int      done;          /* decoded by an earlier scan */
    int32_t  pred;          /* DC predictor */
} jcomp_t;

typedef struct {
    /* per picture */
    uint16_t qt[4][64];     /* natural order */
    int      qt_valid[4];
    huff_t   dc[4], ac[4];
    jcomp_t  comp[3];
    int      ncomp;
    int      width, height;
    int      hmax, vmax;
    int      have_sof;
    int      adobe_rgb;
    uint32_t restart_interval;
    nxvideo_frame_info_t frame;     /* being decoded */
    int32_t  plane_w[3], plane_h[3];/* allocated size of each plane */

    /* Annex K tables, built once */
    huff_t   def_dc[2], def_ac[2];

    nxvideo_frame_pool_t pool;
    nxvideo_frame_info_t out;       /* waiting for receive */
    int      pending, draining;
} mjpeg_ctx_t;

static void reset_picture(mjpeg_ctx_t *c) {
    nxvideo_frame_free(&c->frame);
    memset(c->qt_valid, 0, sizeof c->qt_valid);
    c->dc[0] = c->def_dc[0];
    c->dc[1] = c->def_dc[1];
    c->ac[0] = c->def_ac[0];
    c->ac[1] = c->def_ac[1];
    c->dc[2].valid = c->dc[3].valid = 0;
    c->ac[2].valid = c->ac[3].valid = 0;
    memset(c->comp, 0, sizeof c->comp);
    c->ncomp = 0;
    c->have_sof = 0;
    c->adobe_rgb = 0;
    c->restart_interval = 0;
}

/* ---- marker segments ---- */

static nxvideo_error_t parse_dqt(mjpeg_ctx_t *c, const uint8_t *p, size_t len) {
    size_t i = 0;
    while (i < len) {
        int pq = p[i] >> 4, tq = p[i] & 15;
        i++;
        if (pq > 1 || tq > 3) return NXVIDEO_ERROR_DECODE;
        if (len - i < (size_t)(pq ? 128 : 64)) return NXVIDEO_ERROR_DECODE;
        for (int k = 0; k < 64; k++) {
            uint16_t q = pq ? (uint16_t)nxv_rb16(p + i + 2 * (size_t)k) : p[i + (size_t)k];
            c->qt[tq][k_natural[k]] = q;
        }
        i += pq ? 128 : 64;
        c->qt_valid[tq] = 1;
    }
    return NXVIDEO_SUCCESS;
}

static nxvideo_error_t parse_dht(mjpeg_ctx_t *c, const uint8_t *p, size_t len) {
    size_t i = 0;
    while (i < len) {
        int tc, th, total = 0;
        huff_t *h;
        if (len - i < 17) return NXVIDEO_ERROR_DECODE;
        tc = p[i] >> 4;
        th = p[i] & 15;
        if (tc > 1 || th > 3) return NXVIDEO_ERROR_DECODE;
        for (int k = 0; k < 16; k++) total += p[i + 1 + (size_t)k];
        if (total > 256 || len - i - 17 < (size_t)total) return NXVIDEO_ERROR_DECODE;
        h = tc ? &c->ac[th] : &c->dc[th];
        if (huff_build(h, p + i + 1, p + i + 17) != NXVIDEO_SUCCESS) {
            h->valid = 0;
            return NXVIDEO_ERROR_DECODE;
        }
        i += 17 + (size_t)total;
    }
    return NXVIDEO_SUCCESS;
}

static nxvideo_error_t parse_sof(mjpeg_ctx_t *c, const uint8_t *p, size_t len) {
    int nf, w, h;
    nxvideo_pixel_format_t fmt;
    nxvideo_error_t rc;
    if (c->have_sof) return NXVIDEO_ERROR_DECODE;
    if (len < 6) return NXVIDEO_ERROR_DECODE;
    if (p[0] != 8) return NXVIDEO_ERROR_UNSUPPORTED;            /* 12-bit */
    h = (int)nxv_rb16(p + 1);
    w = (int)nxv_rb16(p + 3);
    nf = p[5];
    if (h == 0) return NXVIDEO_ERROR_UNSUPPORTED;              /* height from DNL */
    if (w == 0) return NXVIDEO_ERROR_DECODE;
    if (nf == 4) return NXVIDEO_ERROR_UNSUPPORTED;
    if (nf != 1 && nf != 3) return NXVIDEO_ERROR_DECODE;
    if (len != 6 + 3 * (size_t)nf) return NXVIDEO_ERROR_DECODE;
    rc = nxv_check_dimensions(w, h);
    if (rc != NXVIDEO_SUCCESS) return rc == NXVIDEO_ERROR_INVALID ? NXVIDEO_ERROR_DECODE : rc;

    c->hmax = c->vmax = 1;
    for (int i = 0; i < nf; i++) {
        jcomp_t *k = &c->comp[i];
        k->id = p[6 + 3 * i];
        k->h = p[7 + 3 * i] >> 4;
        k->v = p[7 + 3 * i] & 15;
        k->tq = p[8 + 3 * i];
        k->plane = i;
        if (k->h < 1 || k->h > 4 || k->v < 1 || k->v > 4 || k->tq > 3) return NXVIDEO_ERROR_DECODE;
        for (int j = 0; j < i; j++)
            if (c->comp[j].id == k->id) return NXVIDEO_ERROR_DECODE;
        if (k->h > c->hmax) c->hmax = k->h;
        if (k->v > c->vmax) c->vmax = k->v;
    }
    if (nf == 1) {
        /* A lone component is always coded non-interleaved, one block per
         * MCU, whatever its sampling factors say. */
        c->comp[0].h = c->comp[0].v = 1;
        c->hmax = c->vmax = 1;
        fmt = NXVIDEO_PIXEL_GRAY8;
    } else {
        const jcomp_t *y = &c->comp[0], *cb = &c->comp[1], *cr = &c->comp[2];
        if (y->id == 'R' && cb->id == 'G' && cr->id == 'B') return NXVIDEO_ERROR_UNSUPPORTED;
        int rh, rv;
        /* Only the ratio of luma to chroma sampling matters: ffmpeg, for
         * one, writes 4:2:2 as Y 2x2 / C 1x2 and 4:4:4 as Y 1x2 / C 1x2. */
        if (cb->h != cr->h || cb->v != cr->v) return NXVIDEO_ERROR_UNSUPPORTED;
        if (y->h % cb->h || y->v % cb->v) return NXVIDEO_ERROR_UNSUPPORTED;
        rh = y->h / cb->h;
        rv = y->v / cb->v;
        if (rh == 1 && rv == 1) fmt = NXVIDEO_PIXEL_YUV444P;
        else if (rh == 2 && rv == 1) fmt = NXVIDEO_PIXEL_YUV422P;
        else if (rh == 2 && rv == 2) fmt = NXVIDEO_PIXEL_YUV420P;
        else return NXVIDEO_ERROR_UNSUPPORTED;
    }
    c->ncomp = nf;
    c->width = w;
    c->height = h;
    rc = nxvideo_frame_pool_get(c->pool, fmt, w, h, &c->frame);
    if (rc != NXVIDEO_SUCCESS) return rc;
    {
        int32_t pw = (w + 15) & ~15, ph = (h + 15) & ~15;
        for (int i = 0; i < 3; i++) { c->plane_w[i] = pw; c->plane_h[i] = ph; }
        if (fmt == NXVIDEO_PIXEL_YUV420P || fmt == NXVIDEO_PIXEL_YUV422P) {
            c->plane_w[1] = c->plane_w[2] = pw / 2;
            if (fmt == NXVIDEO_PIXEL_YUV420P) c->plane_h[1] = c->plane_h[2] = ph / 2;
        }
    }
    c->have_sof = 1;
    return NXVIDEO_SUCCESS;
}

/* ---- entropy-coded data ---- */

/* Decode one 8x8 block of component k and write its pixels at (x, y) of
 * the component's plane. With large sampling factors the last MCU column /
 * row can reach past the plane's 16-padded size; such blocks lie wholly
 * outside the picture (plane sizes and block positions are multiples of 8),
 * so they are decoded to keep the bitstream in step and then dropped. */
static nxvideo_error_t decode_block(mjpeg_ctx_t *c, bitrd_t *br, jcomp_t *k, int64_t x, int64_t y) {
    int32_t coef[64];
    const uint16_t *q = c->qt[k->tq];
    const huff_t *dc = &c->dc[k->td], *ac = &c->ac[k->ta];
    int s, diff;
    const int inside = x + 8 <= c->plane_w[k->plane] && y + 8 <= c->plane_h[k->plane];

    memset(coef, 0, sizeof coef);

    s = huff_decode(br, dc);
    if (s < 0 || s > 11) return NXVIDEO_ERROR_DECODE;
    diff = extend(br_get(br, s), s);
    /* Real DC values stay within +-2047; clamping keeps hostile streams
     * from overflowing the predictor. */
    k->pred += diff;
    if (k->pred > 4095) k->pred = 4095;
    if (k->pred < -4096) k->pred = -4096;
    {
        int32_t v = k->pred * (int32_t)q[0];
        coef[0] = v > 32767 ? 32767 : v < -32768 ? -32768 : v;
    }
    for (int i = 1; i < 64; ) {
        int rs = huff_decode(br, ac), r, sz;
        int32_t v;
        if (rs < 0) return NXVIDEO_ERROR_DECODE;
        r = rs >> 4;
        sz = rs & 15;
        if (sz == 0) {
            if (r != 15) break;     /* end of block */
            i += 16;                /* ZRL */
            continue;
        }
        if (sz > 10) return NXVIDEO_ERROR_DECODE;
        i += r;
        if (i > 63) return NXVIDEO_ERROR_DECODE;
        v = extend(br_get(br, sz), sz) * (int32_t)q[k_natural[i]];
        coef[k_natural[i]] = v > 32767 ? 32767 : v < -32768 ? -32768 : v;
        i++;
    }
    if (br->err) return NXVIDEO_ERROR_DECODE;
    if (!inside) return NXVIDEO_SUCCESS;
    idct_block(coef, c->frame.data[k->plane] + (size_t)y * (size_t)c->frame.linesize[k->plane] + (size_t)x,
               (size_t)c->frame.linesize[k->plane]);
    return NXVIDEO_SUCCESS;
}

/* Find the next marker at or after *pos; returns its code (and leaves
 * *pos just past it) or -1 at the end of the data. 0xFF fill bytes and
 * stray bytes between segments are skipped. */
static int next_marker(const uint8_t *p, size_t end, size_t *pos) {
    size_t i = *pos;
    while (i + 1 < end) {
        if (p[i] == 0xFF && p[i + 1] != 0x00 && p[i + 1] != 0xFF) {
            *pos = i + 2;
            return p[i + 1];
        }
        i++;
    }
    *pos = end;
    return -1;
}

/* The restart marker that must follow an interval: skip what is left of
 * the byte-aligned data and expect RST0..RST7. */
static nxvideo_error_t do_restart(bitrd_t *br, jcomp_t **sc, int ns) {
    size_t pos = br->pos;
    int m = next_marker(br->p, br->end, &pos);
    if (m < 0xD0 || m > 0xD7) return NXVIDEO_ERROR_DECODE;
    br_init(br, br->p, pos, br->end);
    for (int i = 0; i < ns; i++) sc[i]->pred = 0;
    return NXVIDEO_SUCCESS;
}

/* SOS header in p[0..len), then the entropy-coded data from *pos. On
 * return *pos is where marker parsing continues. */
static nxvideo_error_t decode_scan(mjpeg_ctx_t *c, const uint8_t *p, size_t len,
                                   const uint8_t *data, size_t end, size_t *pos) {
    jcomp_t *sc[3];
    int ns;
    bitrd_t br;
    uint64_t mcus_x, mcus_y, total, left;
    nxvideo_error_t rc;

    if (!c->have_sof) return NXVIDEO_ERROR_DECODE;
    if (c->adobe_rgb && c->ncomp == 3) return NXVIDEO_ERROR_UNSUPPORTED;
    if (len < 1) return NXVIDEO_ERROR_DECODE;
    ns = p[0];
    if (ns < 1 || ns > c->ncomp || len != 4 + 2 * (size_t)ns) return NXVIDEO_ERROR_DECODE;
    for (int i = 0; i < ns; i++) {
        int id = p[1 + 2 * i], td = p[2 + 2 * i] >> 4, ta = p[2 + 2 * i] & 15;
        jcomp_t *k = NULL;
        for (int j = 0; j < c->ncomp; j++) if (c->comp[j].id == id) k = &c->comp[j];
        if (!k || k->done) return NXVIDEO_ERROR_DECODE;
        for (int j = 0; j < i; j++) if (sc[j] == k) return NXVIDEO_ERROR_DECODE;
        if (td > 3 || ta > 3 || !c->dc[td].valid || !c->ac[ta].valid || !c->qt_valid[k->tq])
            return NXVIDEO_ERROR_DECODE;
        k->td = td;
        k->ta = ta;
        k->pred = 0;
        sc[i] = k;
    }
    /* Ss, Se, Ah/Al of a sequential scan */
    if (p[1 + 2 * ns] != 0 || p[2 + 2 * ns] != 63 || p[3 + 2 * ns] != 0) return NXVIDEO_ERROR_DECODE;

    if (ns > 1) {
        int blocks = 0;
        for (int i = 0; i < ns; i++) blocks += sc[i]->h * sc[i]->v;
        if (blocks > 10) return NXVIDEO_ERROR_DECODE;
        mcus_x = ((uint64_t)c->width + 8u * (uint64_t)c->hmax - 1) / (8u * (uint64_t)c->hmax);
        mcus_y = ((uint64_t)c->height + 8u * (uint64_t)c->vmax - 1) / (8u * (uint64_t)c->vmax);
    } else {
        /* non-interleaved: one block per MCU over the component's own size */
        uint64_t cw = ((uint64_t)c->width * (uint64_t)sc[0]->h + (uint64_t)c->hmax - 1) / (uint64_t)c->hmax;
        uint64_t ch = ((uint64_t)c->height * (uint64_t)sc[0]->v + (uint64_t)c->vmax - 1) / (uint64_t)c->vmax;
        mcus_x = (cw + 7) / 8;
        mcus_y = (ch + 7) / 8;
    }
    total = mcus_x * mcus_y;        /* at most (8192 / 8)^2 */
    left = c->restart_interval;

    br_init(&br, data, *pos, end);
    for (uint64_t m = 0; m < total; m++) {
        uint64_t mx = m % mcus_x, my = m / mcus_x;
        if (c->restart_interval && left == 0) {
            rc = do_restart(&br, sc, ns);
            if (rc != NXVIDEO_SUCCESS) return rc;
            left = c->restart_interval;
        }
        if (ns == 1) {
            rc = decode_block(c, &br, sc[0], (int64_t)mx * 8, (int64_t)my * 8);
            if (rc != NXVIDEO_SUCCESS) return rc;
        } else {
            for (int i = 0; i < ns; i++) {
                jcomp_t *k = sc[i];
                for (int by = 0; by < k->v; by++)
                    for (int bx = 0; bx < k->h; bx++) {
                        rc = decode_block(c, &br, k, ((int64_t)mx * k->h + bx) * 8, ((int64_t)my * k->v + by) * 8);
                        if (rc != NXVIDEO_SUCCESS) return rc;
                    }
            }
        }
        if (c->restart_interval) left--;
    }
    for (int i = 0; i < ns; i++) sc[i]->done = 1;
    *pos = br.pos;
    return NXVIDEO_SUCCESS;
}

/* APP14 "Adobe": transform byte 0 on a 3-component picture means RGB. */
static void parse_app14(mjpeg_ctx_t *c, const uint8_t *p, size_t len) {
    if (len >= 12 && memcmp(p, "Adobe", 5) == 0) c->adobe_rgb = p[11] == 0;
}

/* Decode one whole picture into c->frame. */
static nxvideo_error_t decode_picture(mjpeg_ctx_t *c, const uint8_t *data, size_t size) {
    size_t pos = 2;
    nxvideo_error_t rc;

    if (size < 4 || data[0] != 0xFF || data[1] != 0xD8) return NXVIDEO_ERROR_DECODE;
    for (;;) {
        int m = next_marker(data, size, &pos);
        size_t seglen;
        const uint8_t *seg;
        if (m < 0 || m == 0xD9) break;                  /* end of data / EOI */
        if (m == 0x01 || (m >= 0xD0 && m <= 0xD7)) continue;    /* TEM, stray RST: no length */
        if (m == 0xD8) return NXVIDEO_ERROR_DECODE;     /* SOI inside a picture */
        if (size - pos < 2) return NXVIDEO_ERROR_DECODE;
        seglen = nxv_rb16(data + pos);
        if (seglen < 2 || seglen > size - pos) return NXVIDEO_ERROR_DECODE;
        seg = data + pos + 2;
        seglen -= 2;
        pos += 2 + seglen;

        switch (m) {
        case 0xC0: case 0xC1:
            rc = parse_sof(c, seg, seglen);
            break;
        case 0xC2: case 0xC3: case 0xC5: case 0xC6: case 0xC7:
        case 0xC9: case 0xCA: case 0xCB: case 0xCC: case 0xCD: case 0xCE: case 0xCF:
        case 0xDC: case 0xDE: case 0xDF:
            /* progressive, lossless, arithmetic, hierarchical, DNL */
            return NXVIDEO_ERROR_UNSUPPORTED;
        case 0xC4:
            rc = parse_dht(c, seg, seglen);
            break;
        case 0xDB:
            rc = parse_dqt(c, seg, seglen);
            break;
        case 0xDD:
            rc = seglen == 2 ? NXVIDEO_SUCCESS : NXVIDEO_ERROR_DECODE;
            if (rc == NXVIDEO_SUCCESS) c->restart_interval = nxv_rb16(seg);
            break;
        case 0xDA:
            rc = decode_scan(c, seg, seglen, data, size, &pos);
            break;
        case 0xEE:
            parse_app14(c, seg, seglen);
            rc = NXVIDEO_SUCCESS;
            break;
        default:
            rc = NXVIDEO_SUCCESS;       /* APPn, COM, JPGn: skipped */
            break;
        }
        if (rc != NXVIDEO_SUCCESS) return rc;
    }
    if (!c->have_sof) return NXVIDEO_ERROR_DECODE;
    for (int i = 0; i < c->ncomp; i++)
        if (!c->comp[i].done) return NXVIDEO_ERROR_DECODE;
    return NXVIDEO_SUCCESS;
}

/* ---------------------------------------------------------------------------
 * Codec interface
 * -------------------------------------------------------------------------*/

static nxvideo_error_t mjpeg_open(const nxvideo_stream_t *st, void **priv) {
    mjpeg_ctx_t *c;
    if (!st || !priv) return NXVIDEO_ERROR_INVALID;
    *priv = NULL;
    if (st->type != NXVIDEO_MEDIA_VIDEO || st->codec != NXVIDEO_CODEC_MJPEG) return NXVIDEO_ERROR_INVALID;
    c = (mjpeg_ctx_t *)calloc(1, sizeof *c);
    if (!c) return NXVIDEO_ERROR_NO_MEMORY;
    if (huff_build(&c->def_dc[0], k_dc_lum_bits, k_dc_vals) != NXVIDEO_SUCCESS ||
        huff_build(&c->def_dc[1], k_dc_chr_bits, k_dc_vals) != NXVIDEO_SUCCESS ||
        huff_build(&c->def_ac[0], k_ac_lum_bits, k_ac_lum_vals) != NXVIDEO_SUCCESS ||
        huff_build(&c->def_ac[1], k_ac_chr_bits, k_ac_chr_vals) != NXVIDEO_SUCCESS) {
        free(c);
        return NXVIDEO_ERROR_INIT;
    }
    c->pool = nxvideo_frame_pool_create(MJPEG_POOL_FRAMES);
    if (!c->pool) { free(c); return NXVIDEO_ERROR_NO_MEMORY; }
    *priv = c;
    return NXVIDEO_SUCCESS;
}

static void mjpeg_close(void *priv) {
    mjpeg_ctx_t *c = (mjpeg_ctx_t *)priv;
    if (!c) return;
    nxvideo_frame_free(&c->frame);
    nxvideo_frame_free(&c->out);
    nxvideo_frame_pool_destroy(c->pool);
    free(c);
}

static nxvideo_error_t mjpeg_send(void *priv, const nxvideo_packet_t *pkt) {
    mjpeg_ctx_t *c = (mjpeg_ctx_t *)priv;
    nxvideo_error_t rc;
    if (!c || !pkt || (pkt->size && !pkt->data)) return NXVIDEO_ERROR_INVALID;
    if (c->draining) return NXVIDEO_ERROR_EOF;
    if (c->pending) return NXVIDEO_ERROR_AGAIN;
    if (pkt->size > NXVIDEO_MAX_PACKET_SIZE) return NXVIDEO_ERROR_LIMIT;

    reset_picture(c);
    rc = decode_picture(c, pkt->data, pkt->size);
    if (rc != NXVIDEO_SUCCESS) {
        nxvideo_frame_free(&c->frame);
        return rc;
    }
    c->frame.keyframe = 1;
    c->frame.full_range = 1;
    c->frame.matrix = NXVIDEO_MATRIX_BT601;
    c->frame.pts_us = pkt->pts_us;
    c->frame.duration_us = pkt->duration_us;
    c->frame.pts = (double)pkt->pts_us / 1000000.0;
    c->frame.duration = (double)pkt->duration_us / 1000000.0;
    c->out = c->frame;                  /* the reference moves to out */
    memset(&c->frame, 0, sizeof c->frame);
    c->pending = 1;
    return NXVIDEO_SUCCESS;
}

static nxvideo_error_t mjpeg_drain(void *priv) {
    mjpeg_ctx_t *c = (mjpeg_ctx_t *)priv;
    if (!c) return NXVIDEO_ERROR_INVALID;
    c->draining = 1;
    return NXVIDEO_SUCCESS;
}

static nxvideo_error_t mjpeg_receive(void *priv, nxvideo_frame_info_t *out) {
    mjpeg_ctx_t *c = (mjpeg_ctx_t *)priv;
    if (!c || !out) return NXVIDEO_ERROR_INVALID;
    if (!c->pending) return c->draining ? NXVIDEO_ERROR_EOF : NXVIDEO_ERROR_AGAIN;
    *out = c->out;
    memset(&c->out, 0, sizeof c->out);
    c->pending = 0;
    return NXVIDEO_SUCCESS;
}

static void mjpeg_flush(void *priv) {
    mjpeg_ctx_t *c = (mjpeg_ctx_t *)priv;
    if (!c) return;
    nxvideo_frame_free(&c->out);
    nxvideo_frame_free(&c->frame);
    c->pending = 0;
    c->draining = 0;
}

const nxvideo_codec_desc_t nxv_codec_mjpeg = {
    .id = NXVIDEO_CODEC_MJPEG,
    .name = "mjpeg",
    .type = NXVIDEO_MEDIA_VIDEO,
    .intra_only = 1,
    .open = mjpeg_open,
    .close = mjpeg_close,
    .send = mjpeg_send,
    .drain = mjpeg_drain,
    .receive_video = mjpeg_receive,
    .receive_audio = NULL,
    .flush = mjpeg_flush,
};
