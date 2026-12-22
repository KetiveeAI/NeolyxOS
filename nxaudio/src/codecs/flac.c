/*
 * NXAudio - FLAC decoder
 *
 * Written from the FLAC format specification (RFC 9639). Native FLAC
 * streams ("fLaC" marker, optionally after an ID3v2 tag):
 *   - every subframe type: CONSTANT, VERBATIM, FIXED (order 0 - 4), LPC
 *     (order 1 - 32), with wasted bits
 *   - partitioned Rice residuals with 4 and 5 bit parameters and escaped
 *     (raw) partitions
 *   - independent, left/side, right/side and mid/side channels
 *   - 4 to 32 bits per sample, 1 to 8 channels, block sizes 1 to 65535
 *   - CRC-8 of each frame header and CRC-16 of each frame are checked
 *     before any sample of the frame is returned
 *   - the MD5 of STREAMINFO is checked when the stream is decoded from the
 *     first to the last sample
 *   - sample-exact seeking by bisection over the file
 * Not handled: FLAC inside Ogg, and streams that change sample rate,
 * channel count or bit depth between frames (refused as corrupt).
 *
 * Arithmetic: predictors run in 64-bit unsigned (wrapping) arithmetic, so a
 * hostile stream cannot cause signed overflow; for valid streams the result
 * is the exact integer the encoder saw.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxa_internal.h"

#define FLAC_SEEK_NEAR  (64u * 1024u)   /* below this distance, decode forward instead of bisecting */

typedef struct {
    uint32_t block_size;
    uint32_t channels;
    uint32_t assignment;    /* 0: independent, 1: left/side, 2: side/right, 3: mid/side */
    uint32_t bps;
    uint64_t first_sample;  /* from the coded frame / sample number */
} flac_hdr_t;

typedef struct {
    /* STREAMINFO */
    uint32_t min_block, max_block;
    uint32_t rate, channels, bps;
    uint64_t total;
    uint8_t  md5[16];
    int      have_md5;

    uint64_t first_frame;   /* byte offset of the first frame */

    /* bit reader over dec->src; at most 7 bits are held between reads */
    uint32_t acc;
    int      nbits;
    uint16_t crc16;
    int      eof;           /* ran out of data inside a frame */

    /* the decoded block */
    int32_t *ch[NXAUDIO_MAX_CHANNELS];
    int64_t *scratch[2];
    uint32_t block_len;     /* frames in the block */
    uint32_t block_pos;     /* next frame to hand out */
    uint64_t block_start;   /* stream position of the block's first frame */

    int      resync;        /* the next frame's position comes from its header */
    int      ended;
    nxaudio_error_t err;    /* sticky */

    nxa_md5_t md5_ctx;
    int      md5_active;
    int      verified;
} flac_t;

/* ============ CRC ============
 * CRC-8: polynomial x^8 + x^2 + x + 1. CRC-16: x^16 + x^15 + x^2 + 1.
 * Both start at 0 and take the most significant bit first. */
static uint8_t crc8_bytes(const uint8_t *p, size_t n) {
    uint8_t crc = 0;
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++) crc = (uint8_t)((crc & 0x80) ? ((crc << 1) ^ 0x07) : (crc << 1));
    }
    return crc;
}

static uint16_t g_crc16_tab[256];
static int g_crc16_ready;

static void crc16_init(void) {
    if (g_crc16_ready) return;
    for (int i = 0; i < 256; i++) {
        uint16_t c = (uint16_t)(i << 8);
        for (int b = 0; b < 8; b++) c = (uint16_t)((c & 0x8000) ? ((c << 1) ^ 0x8005) : (c << 1));
        g_crc16_tab[i] = c;
    }
    g_crc16_ready = 1;
}

/* ============ Bit reader ============ */
static inline uint32_t br_byte(nxaudio_decoder_t *dec, flac_t *f) {
    int b = nxa_src_byte(&dec->src);
    if (b < 0) { f->eof = 1; return 0; }
    f->crc16 = (uint16_t)((f->crc16 << 8) ^ g_crc16_tab[(f->crc16 >> 8) ^ (uint32_t)b]);
    return (uint32_t)b;
}

/* n = 0 .. 32 */
static inline uint32_t br_bits(nxaudio_decoder_t *dec, flac_t *f, int n) {
    uint64_t v = f->acc;
    int have = f->nbits;
    while (have < n) { v = (v << 8) | br_byte(dec, f); have += 8; }
    have -= n;
    f->nbits = have;
    f->acc = (uint32_t)(v & ((1u << have) - 1u));
    return (uint32_t)((v >> have) & (n == 32 ? 0xFFFFFFFFull : ((1ull << n) - 1ull)));
}

/* A two's complement value of n bits (1 .. 33). */
static inline int64_t br_sbits(nxaudio_decoder_t *dec, flac_t *f, int n) {
    uint64_t v;
    if (n > 32) v = ((uint64_t)br_bits(dec, f, n - 32) << 32) | br_bits(dec, f, 32);
    else v = br_bits(dec, f, n);
    return (int64_t)(v ^ (1ull << (n - 1))) - (int64_t)(1ull << (n - 1));
}

/* Number of 0 bits before the next 1 bit; the 1 is consumed. */
static inline uint32_t br_unary(nxaudio_decoder_t *dec, flac_t *f) {
    uint32_t count = 0;
    if (f->nbits) {
        uint32_t bits = f->acc;
        if (bits) {
            int p = 0;
            while ((bits >> (p + 1)) != 0) p++;     /* position of the highest 1 */
            count = (uint32_t)(f->nbits - 1 - p);
            f->nbits = p;
            f->acc = bits & ((1u << p) - 1u);
            return count;
        }
        count = (uint32_t)f->nbits;
        f->nbits = 0;
    }
    for (;;) {
        uint32_t b = br_byte(dec, f);
        int lz = 0;
        if (f->eof) return count;
        if (b == 0) {
            count += 8;
            continue;
        }
        while (!(b & (0x80u >> lz))) lz++;
        count += (uint32_t)lz;
        f->nbits = 7 - lz;
        f->acc = b & ((1u << f->nbits) - 1u);
        return count;
    }
}

/* ============ Frame header ============ */

/* Bytes after the first four that the header needs, given the byte that
 * starts the coded number. 0 when that byte cannot start one. */
static size_t hdr_tail_len(const uint8_t *b) {
    size_t n;
    uint8_t c = b[4];
    if (c < 0x80) n = 1;
    else if (c < 0xC0) return 0;
    else if (c < 0xE0) n = 2;
    else if (c < 0xF0) n = 3;
    else if (c < 0xF8) n = 4;
    else if (c < 0xFC) n = 5;
    else if (c < 0xFE) n = 6;
    else if (c == 0xFE) n = 7;
    else return 0;
    if ((b[2] >> 4) == 6) n += 1; else if ((b[2] >> 4) == 7) n += 2;
    if ((b[2] & 15) == 12) n += 1; else if ((b[2] & 15) == 13 || (b[2] & 15) == 14) n += 2;
    return n + 1;   /* CRC-8 */
}

/* Parse a complete header (4 + hdr_tail_len bytes). 0, or -1 when it is not
 * a valid header of this stream. */
static int hdr_parse(const flac_t *f, const uint8_t *b, size_t len, flac_hdr_t *h) {
    static const uint32_t rates[12] = { 0, 88200, 176400, 192000, 8000, 16000, 22050, 24000, 32000, 44100, 48000, 96000 };
    static const uint32_t sizes[8] = { 0, 8, 12, 0, 16, 20, 24, 32 };
    uint32_t bs_code = b[2] >> 4, sr_code = b[2] & 15, ch_code = b[3] >> 4, ss_code = (b[3] >> 1) & 7;
    uint32_t rate, bps;
    uint64_t num;
    size_t i = 4, cont;
    int variable = b[1] & 1;

    if (b[0] != 0xFF || (b[1] & 0xFE) != 0xF8 || (b[3] & 1)) return -1;
    if (bs_code == 0 || sr_code == 15 || ch_code > 10 || ss_code == 3) return -1;

    /* coded number: UTF-8 style, up to 36 bits */
    if (b[4] < 0x80) { num = b[4]; cont = 0; }
    else if (b[4] < 0xC0) return -1;
    else if (b[4] < 0xE0) { num = b[4] & 0x1F; cont = 1; }
    else if (b[4] < 0xF0) { num = b[4] & 0x0F; cont = 2; }
    else if (b[4] < 0xF8) { num = b[4] & 0x07; cont = 3; }
    else if (b[4] < 0xFC) { num = b[4] & 0x03; cont = 4; }
    else if (b[4] < 0xFE) { num = b[4] & 0x01; cont = 5; }
    else if (b[4] == 0xFE) { num = 0; cont = 6; }
    else return -1;
    if (!variable && cont > 5) return -1;       /* frame numbers have 31 bits */
    i = 5;
    if (len < i + cont + 1) return -1;
    for (size_t k = 0; k < cont; k++, i++) {
        if ((b[i] & 0xC0) != 0x80) return -1;
        num = (num << 6) | (b[i] & 0x3F);
    }

    if (bs_code == 1) h->block_size = 192;
    else if (bs_code <= 5) h->block_size = 576u << (bs_code - 2);
    else if (bs_code == 6) { if (len < i + 2) return -1; h->block_size = (uint32_t)b[i] + 1; i += 1; }
    else if (bs_code == 7) { if (len < i + 3) return -1; h->block_size = (uint32_t)nxa_rd16be(b + i) + 1; i += 2; }
    else h->block_size = 256u << (bs_code - 8);

    if (sr_code == 0) rate = f->rate;
    else if (sr_code < 12) rate = rates[sr_code];
    else if (sr_code == 12) { if (len < i + 2) return -1; rate = (uint32_t)b[i] * 1000u; i += 1; }
    else { if (len < i + 3) return -1; rate = nxa_rd16be(b + i); if (sr_code == 14) rate *= 10u; i += 2; }

    if (len != i + 1 || crc8_bytes(b, i) != b[i]) return -1;

    bps = ss_code ? sizes[ss_code] : f->bps;
    if (ch_code < 8) { h->channels = ch_code + 1; h->assignment = 0; }
    else { h->channels = 2; h->assignment = ch_code - 7; }
    h->bps = bps;
    if (rate != f->rate || bps != f->bps || h->channels != f->channels) return -1;
    if (h->block_size > f->max_block) return -1;
    if (variable) h->first_sample = num;
    else h->first_sample = num * (uint64_t)f->max_block;
    return 0;
}

/* ============ Subframes ============ */

/* Read the residual of one subframe into out[order .. n-1] (as int64). */
static nxaudio_error_t read_residual(nxaudio_decoder_t *dec, flac_t *f, int64_t *out, uint32_t n, uint32_t order) {
    uint32_t method = br_bits(dec, f, 2);
    uint32_t porder = br_bits(dec, f, 4);
    uint32_t parts = 1u << porder;
    int pbits = method == 0 ? 4 : 5;
    uint32_t esc = method == 0 ? 15 : 31;
    uint32_t i = order;

    if (method > 1) return NXAUDIO_ERROR_CORRUPT;
    if ((n >> porder) < order || (porder > 0 && (n & (parts - 1)) != 0)) return NXAUDIO_ERROR_CORRUPT;
    if ((n >> porder) == 0) return NXAUDIO_ERROR_CORRUPT;

    for (uint32_t p = 0; p < parts; p++) {
        uint32_t count = (n >> porder) - (p == 0 ? order : 0);
        uint32_t k = br_bits(dec, f, pbits);
        if (k == esc) {
            int raw = (int)br_bits(dec, f, 5);
            for (uint32_t j = 0; j < count; j++) out[i++] = raw ? br_sbits(dec, f, raw) : 0;
        } else {
            for (uint32_t j = 0; j < count; j++) {
                uint64_t q = br_unary(dec, f);
                uint64_t u = (q << k) | br_bits(dec, f, (int)k);
                /* A residual has at most 32 bits. */
                if (u > 0xFFFFFFFFull) return NXAUDIO_ERROR_CORRUPT;
                out[i++] = (int64_t)(u >> 1) ^ -(int64_t)(u & 1);
                if (f->eof) return NXAUDIO_ERROR_CORRUPT;
            }
        }
        if (f->eof) return NXAUDIO_ERROR_CORRUPT;
    }
    return NXAUDIO_SUCCESS;
}

/* Decode one subframe of n samples of `bps` bits into out. */
static nxaudio_error_t read_subframe(nxaudio_decoder_t *dec, flac_t *f, int64_t *out, uint32_t n, uint32_t bps) {
    uint32_t head = br_bits(dec, f, 8);
    uint32_t type = (head >> 1) & 0x3F;
    uint32_t wasted = 0;
    nxaudio_error_t err;

    if (head & 0x80) return NXAUDIO_ERROR_CORRUPT;
    if (head & 1) {
        wasted = br_unary(dec, f) + 1;
        if (f->eof || wasted >= bps) return NXAUDIO_ERROR_CORRUPT;
        bps -= wasted;
    }

    if (type == 0) {                                /* CONSTANT */
        int64_t v = br_sbits(dec, f, (int)bps);
        for (uint32_t i = 0; i < n; i++) out[i] = v;
    } else if (type == 1) {                         /* VERBATIM */
        for (uint32_t i = 0; i < n; i++) out[i] = br_sbits(dec, f, (int)bps);
    } else if (type >= 8 && type <= 12) {           /* FIXED */
        uint32_t order = type - 8;
        if (order > n) return NXAUDIO_ERROR_CORRUPT;
        for (uint32_t i = 0; i < order; i++) out[i] = br_sbits(dec, f, (int)bps);
        err = read_residual(dec, f, out, n, order);
        if (err != NXAUDIO_SUCCESS) return err;
        for (uint32_t i = order; i < n; i++) {
            uint64_t r = (uint64_t)out[i], p = 0;
            switch (order) {
            case 1: p = (uint64_t)out[i - 1]; break;
            case 2: p = 2u * (uint64_t)out[i - 1] - (uint64_t)out[i - 2]; break;
            case 3: p = 3u * (uint64_t)out[i - 1] - 3u * (uint64_t)out[i - 2] + (uint64_t)out[i - 3]; break;
            case 4: p = 4u * (uint64_t)out[i - 1] - 6u * (uint64_t)out[i - 2] + 4u * (uint64_t)out[i - 3]
                        - (uint64_t)out[i - 4]; break;
            default: break;
            }
            out[i] = (int64_t)(r + p);
        }
    } else if (type >= 32) {                        /* LPC */
        uint32_t order = type - 31;
        int32_t coef[32];
        uint32_t prec;
        int shift;
        if (order > n) return NXAUDIO_ERROR_CORRUPT;
        for (uint32_t i = 0; i < order; i++) out[i] = br_sbits(dec, f, (int)bps);
        prec = br_bits(dec, f, 4) + 1;
        if (prec == 16) return NXAUDIO_ERROR_CORRUPT;
        shift = (int)br_sbits(dec, f, 5);
        if (shift < 0) return NXAUDIO_ERROR_CORRUPT;
        for (uint32_t i = 0; i < order; i++) coef[i] = (int32_t)br_sbits(dec, f, (int)prec);
        err = read_residual(dec, f, out, n, order);
        if (err != NXAUDIO_SUCCESS) return err;
        for (uint32_t i = order; i < n; i++) {
            uint64_t sum = 0;
            for (uint32_t j = 0; j < order; j++)
                sum += (uint64_t)(int64_t)coef[j] * (uint64_t)out[i - 1 - j];
            /* arithmetic shift of the signed sum, as the format defines */
            out[i] = (int64_t)((uint64_t)((int64_t)sum >> shift) + (uint64_t)out[i]);
        }
    } else {
        return NXAUDIO_ERROR_CORRUPT;               /* reserved types */
    }
    if (f->eof) return NXAUDIO_ERROR_CORRUPT;
    if (wasted) {
        for (uint32_t i = 0; i < n; i++) out[i] = (int64_t)((uint64_t)out[i] << wasted);
    }
    return NXAUDIO_SUCCESS;
}

static void md5_block_samples(flac_t *f) {
    uint8_t buf[4096];
    const uint32_t bytes = (f->bps + 7) / 8;
    size_t fill = 0;
    for (uint32_t i = 0; i < f->block_len; i++) {
        for (uint32_t c = 0; c < f->channels; c++) {
            uint32_t v = (uint32_t)f->ch[c][i];
            for (uint32_t b = 0; b < bytes; b++) buf[fill++] = (uint8_t)(v >> (8 * b));
        }
        if (fill + (size_t)bytes * f->channels > sizeof buf) {
            nxa_md5_update(&f->md5_ctx, buf, fill);
            fill = 0;
        }
    }
    if (fill) nxa_md5_update(&f->md5_ctx, buf, fill);
}

/* Decode the next frame into the block. 1: a block is ready; 0: clean end
 * of the stream; negative: error. */
static int decode_frame(nxaudio_decoder_t *dec, flac_t *f) {
    uint8_t hb[20];
    flac_hdr_t h;
    size_t tail;
    uint64_t next = f->block_start + f->block_len;
    nxaudio_error_t err;
    uint16_t crc_calc, crc_read;

    f->block_len = 0;
    f->block_pos = 0;
    f->block_start = next;
    if (!f->resync && f->total && next >= f->total)
        return next == f->total ? 0 : NXAUDIO_ERROR_CORRUPT;

    f->acc = 0; f->nbits = 0; f->crc16 = 0; f->eof = 0;
    hb[0] = (uint8_t)br_bits(dec, f, 8);
    if (f->eof) {
        if (dec->src.io_error) return NXAUDIO_ERROR_IO;
        /* No more bytes at a frame boundary: the end, unless STREAMINFO
         * promised more samples. */
        return (f->total && next < f->total && !f->resync) ? NXAUDIO_ERROR_CORRUPT : 0;
    }
    for (int i = 1; i < 5; i++) hb[i] = (uint8_t)br_bits(dec, f, 8);
    if (f->eof) return NXAUDIO_ERROR_CORRUPT;
    if (hb[0] != 0xFF || (hb[1] & 0xFE) != 0xF8) {
        /* Bytes that are no frame. With an unknown length this is where
         * tags appended to the file start: treat it as the end. */
        return f->total ? NXAUDIO_ERROR_CORRUPT : 0;
    }
    tail = hdr_tail_len(hb);
    if (tail == 0) return NXAUDIO_ERROR_CORRUPT;
    for (size_t i = 1; i < tail; i++) hb[4 + i] = (uint8_t)br_bits(dec, f, 8);
    if (f->eof || hdr_parse(f, hb, 4 + tail, &h) != 0) return NXAUDIO_ERROR_CORRUPT;

    for (uint32_t c = 0; c < h.channels; c++) {
        /* The side channel carries one more bit. */
        uint32_t bps = h.bps;
        int64_t *s = f->scratch[c & 1];
        if ((h.assignment == 1 && c == 1) || (h.assignment == 2 && c == 0) || (h.assignment == 3 && c == 1)) bps++;
        err = read_subframe(dec, f, s, h.block_size, bps);
        if (err != NXAUDIO_SUCCESS) return err;
        if (h.assignment == 0) {
            int32_t *d = f->ch[c];
            for (uint32_t i = 0; i < h.block_size; i++) d[i] = (int32_t)(uint32_t)(uint64_t)s[i];
        }
    }
    if (h.assignment != 0) {
        const int64_t *a = f->scratch[0], *b = f->scratch[1];
        int32_t *l = f->ch[0], *r = f->ch[1];
        for (uint32_t i = 0; i < h.block_size; i++) {
            uint64_t x = (uint64_t)a[i], y = (uint64_t)b[i], left, right;
            if (h.assignment == 1) { left = x; right = x - y; }             /* left, side */
            else if (h.assignment == 2) { left = x + y; right = y; }        /* side, right */
            else {                                                          /* mid, side */
                int64_t mid = (int64_t)((x << 1) | (y & 1));
                left = (uint64_t)((int64_t)((uint64_t)mid + y) >> 1);
                right = (uint64_t)((int64_t)((uint64_t)mid - y) >> 1);
            }
            l[i] = (int32_t)(uint32_t)left;
            r[i] = (int32_t)(uint32_t)right;
        }
    }

    /* Padding to a byte boundary, then the CRC-16 of everything before it. */
    f->nbits = 0; f->acc = 0;
    crc_calc = f->crc16;
    crc_read = (uint16_t)br_bits(dec, f, 16);
    if (f->eof) return dec->src.io_error ? NXAUDIO_ERROR_IO : NXAUDIO_ERROR_CORRUPT;
    if (crc_calc != crc_read) return NXAUDIO_ERROR_CORRUPT;

    if (f->resync) {
        f->block_start = h.first_sample;
        f->resync = 0;
    }
    f->block_len = h.block_size;
    if (f->md5_active) md5_block_samples(f);
    return 1;
}

/* The stream ended cleanly at block_start. Check length and MD5. */
static nxaudio_error_t finish_stream(flac_t *f) {
    f->ended = 1;
    if (f->md5_active) {
        f->md5_active = 0;
        if (f->have_md5) {
            uint8_t digest[16];
            nxa_md5_final(&f->md5_ctx, digest);
            f->verified = memcmp(digest, f->md5, 16) == 0 ? 1 : -1;
            if (f->verified < 0) return NXAUDIO_ERROR_CORRUPT;
        }
    }
    return NXAUDIO_SUCCESS;
}

static int64_t flac_read(nxaudio_decoder_t *dec, float *out_f, int32_t *out_i, size_t frames) {
    flac_t *f = (flac_t *)dec->priv;
    const uint32_t nch = f->channels;
    size_t done = 0;

    while (done < frames) {
        uint32_t avail = f->block_len - f->block_pos;
        if (avail == 0) {
            int r;
            if (f->err != NXAUDIO_SUCCESS) break;
            if (f->ended) break;
            r = decode_frame(dec, f);
            if (r == 0) r = finish_stream(f);
            if (r < 0) { f->err = (nxaudio_error_t)r; f->block_len = f->block_pos = 0; break; }
            continue;
        }
        if ((size_t)avail > frames - done) avail = (uint32_t)(frames - done);
        if (out_f) {
            const double scale = 1.0 / (double)(1ull << (f->bps - 1));
            float *o = out_f + done * nch;
            for (uint32_t c = 0; c < nch; c++) {
                const int32_t *s = f->ch[c] + f->block_pos;
                for (uint32_t i = 0; i < avail; i++) o[(size_t)i * nch + c] = (float)((double)s[i] * scale);
            }
        } else {
            int32_t *o = out_i + done * nch;
            for (uint32_t c = 0; c < nch; c++) {
                const int32_t *s = f->ch[c] + f->block_pos;
                for (uint32_t i = 0; i < avail; i++) o[(size_t)i * nch + c] = s[i];
            }
        }
        f->block_pos += avail;
        done += avail;
    }
    if (done == 0 && f->err != NXAUDIO_SUCCESS) return f->err;
    return (int64_t)done;
}

static int64_t flac_read_f32(nxaudio_decoder_t *dec, float *out, size_t frames) {
    return flac_read(dec, out, NULL, frames);
}

static int64_t flac_read_s32(nxaudio_decoder_t *dec, int32_t *out, size_t frames) {
    return flac_read(dec, NULL, out, frames);
}

static uint64_t flac_tell(const nxaudio_decoder_t *dec) {
    const flac_t *f = (const flac_t *)dec->priv;
    return f->block_start + f->block_pos;
}

static int flac_verified(const nxaudio_decoder_t *dec) {
    return ((const flac_t *)dec->priv)->verified;
}

/* Find the first valid frame header at or after `from` and before `limit`.
 * 1 and the frame's offset and header, or 0. */
static int find_frame(nxaudio_decoder_t *dec, flac_t *f, uint64_t from, uint64_t limit, uint64_t *offset, flac_hdr_t *h) {
    nxa_src_t *s = &dec->src;
    uint8_t hb[20];
    if (nxa_src_seek(s, from) != 0) return 0;
    for (;;) {
        uint64_t at = nxa_src_tell(s);
        int b;
        size_t tail;
        if (at >= limit) return 0;
        b = nxa_src_byte(s);
        if (b < 0) return 0;
        if (b != 0xFF) continue;
        hb[0] = 0xFF;
        if (nxa_src_read(s, hb + 1, 4) == 4 && (hb[1] & 0xFE) == 0xF8 && (tail = hdr_tail_len(hb)) != 0 &&
            nxa_src_read(s, hb + 5, tail - 1) == tail - 1 && hdr_parse(f, hb, 4 + tail, h) == 0 &&
            (f->total == 0 || h->first_sample < f->total)) {
            *offset = at;
            return 1;
        }
        if (nxa_src_seek(s, at + 1) != 0) return 0;
    }
}

static nxaudio_error_t flac_seek(nxaudio_decoder_t *dec, uint64_t frame) {
    flac_t *f = (flac_t *)dec->priv;
    uint64_t lo = f->first_frame, hi;
    int64_t size = nxa_src_size(&dec->src);
    int tried_start = 0;

    f->md5_active = 0;
    if (f->err == NXAUDIO_SUCCESS && f->block_len && frame >= f->block_start &&
        frame < f->block_start + f->block_len) {
        f->block_pos = (uint32_t)(frame - f->block_start);
        f->ended = 0;
        return NXAUDIO_SUCCESS;
    }
    f->err = NXAUDIO_SUCCESS;
    f->ended = 0;
    f->resync = 0;
    if (f->total && frame >= f->total) {
        f->block_start = f->total; f->block_len = 0; f->block_pos = 0;
        f->ended = 1;
        return NXAUDIO_SUCCESS;
    }

    if (size > 0 && (uint64_t)size > lo && frame > 0) {
        hi = (uint64_t)size;
        for (int it = 0; it < 64 && hi - lo > FLAC_SEEK_NEAR; it++) {
            uint64_t mid = lo + (hi - lo) / 2, off = 0;
            flac_hdr_t h;
            if (!find_frame(dec, f, mid, hi, &off, &h) || h.first_sample > frame) hi = mid;
            else lo = off;
        }
    } else {
        tried_start = 1;
    }
    if (lo == f->first_frame) tried_start = 1;

    for (;;) {
        int r = 1;
        if (nxa_src_seek(&dec->src, lo) != 0) return NXAUDIO_ERROR_IO;
        f->block_start = 0; f->block_len = 0; f->block_pos = 0;
        f->resync = 1;
        while (r == 1) {
            r = decode_frame(dec, f);
            if (r == 1 && frame < f->block_start + f->block_len) {
                if (frame < f->block_start) { r = NXAUDIO_ERROR_CORRUPT; break; }   /* landed too far */
                f->block_pos = (uint32_t)(frame - f->block_start);
                return NXAUDIO_SUCCESS;
            }
        }
        if (r == 0) {
            /* The position is at or past the end: the next read returns 0. */
            f->resync = 0;
            f->ended = 1;
            return NXAUDIO_SUCCESS;
        }
        /* The bisection can land on bytes that only look like a frame.
         * Decode from the first frame instead; that cannot be fooled. */
        if (tried_start) { f->err = (nxaudio_error_t)r; f->block_len = f->block_pos = 0; return f->err; }
        tried_start = 1;
        lo = f->first_frame;
    }
}

static void flac_close(nxaudio_decoder_t *dec) {
    flac_t *f = (flac_t *)dec->priv;
    if (!f) return;
    for (uint32_t c = 0; c < NXAUDIO_MAX_CHANNELS; c++) nxa_free(f->ch[c]);
    nxa_free(f->scratch[0]);
    nxa_free(f->scratch[1]);
    nxa_free(f);
    dec->priv = NULL;
}

static nxaudio_error_t flac_open(nxaudio_decoder_t *dec) {
    nxa_src_t *s = &dec->src;
    uint8_t h[42];
    flac_t *f;
    int last = 0, have_info = 0;
    nxaudio_error_t err = NXAUDIO_ERROR_CORRUPT;

    crc16_init();
    if (nxa_src_read(s, h, 10) != 10) return NXAUDIO_ERROR_CORRUPT;
    if (nxa_id3v2_size(h)) {
        if (nxa_src_seek(s, 0) != 0 || nxa_src_skip(s, nxa_id3v2_size(h)) != 0) return NXAUDIO_ERROR_IO;
    } else if (nxa_src_seek(s, 0) != 0) {
        return NXAUDIO_ERROR_IO;
    }
    if (nxa_src_read(s, h, 4) != 4 || memcmp(h, "fLaC", 4) != 0) return NXAUDIO_ERROR_FORMAT;

    f = (flac_t *)nxa_calloc(1, sizeof *f);
    if (!f) return NXAUDIO_ERROR_NO_MEMORY;
    dec->priv = f;

    while (!last) {
        uint32_t type, len;
        if (nxa_src_read(s, h, 4) != 4) goto fail;
        last = h[0] >> 7;
        type = h[0] & 0x7F;
        len = ((uint32_t)h[1] << 16) | ((uint32_t)h[2] << 8) | h[3];
        if (type == 127) goto fail;
        if (!have_info) {
            /* STREAMINFO must be the first block. */
            if (type != 0 || len != 34 || nxa_src_read(s, h, 34) != 34) goto fail;
            f->min_block = nxa_rd16be(h);
            f->max_block = nxa_rd16be(h + 2);
            f->rate = ((uint32_t)h[10] << 12) | ((uint32_t)h[11] << 4) | (h[12] >> 4);
            f->channels = ((h[12] >> 1) & 7u) + 1;
            f->bps = (((uint32_t)(h[12] & 1) << 4) | (h[13] >> 4)) + 1;
            f->total = ((uint64_t)(h[13] & 15) << 32) | nxa_rd32be(h + 14);
            memcpy(f->md5, h + 18, 16);
            for (int i = 0; i < 16; i++) if (f->md5[i]) f->have_md5 = 1;
            if (f->min_block < 16 || f->max_block < f->min_block || f->rate == 0 || f->bps < 4) goto fail;
            have_info = 1;
        } else {
            if (type == 0) goto fail;
            if (nxa_src_skip(s, len) != 0) { err = NXAUDIO_ERROR_IO; goto fail; }
        }
    }
    f->first_frame = nxa_src_tell(s);

    if (f->rate > NXAUDIO_MAX_SAMPLE_RATE) { err = NXAUDIO_ERROR_LIMIT; goto fail; }
    for (uint32_t c = 0; c < f->channels; c++) {
        f->ch[c] = (int32_t *)nxa_calloc(f->max_block, sizeof(int32_t));
        if (!f->ch[c]) { err = NXAUDIO_ERROR_NO_MEMORY; goto fail; }
    }
    for (int i = 0; i < 2; i++) {
        f->scratch[i] = (int64_t *)nxa_calloc(f->max_block, sizeof(int64_t));
        if (!f->scratch[i]) { err = NXAUDIO_ERROR_NO_MEMORY; goto fail; }
    }
    nxa_md5_init(&f->md5_ctx);
    f->md5_active = 1;

    dec->info.codec = NXAUDIO_CODEC_FLAC;
    dec->info.sample_rate = f->rate;
    dec->info.channels = f->channels;
    dec->info.bits_per_sample = f->bps;
    dec->info.lossless = 1;
    dec->info.total_frames = f->total;
    return NXAUDIO_SUCCESS;

fail:
    if (s->io_error) err = NXAUDIO_ERROR_IO;
    flac_close(dec);
    return err;
}

const nxa_codec_t nxa_codec_flac = {
    "flac", flac_open, flac_read_f32, flac_read_s32, flac_seek, flac_tell, flac_verified, flac_close,
};
