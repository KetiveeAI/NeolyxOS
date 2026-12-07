/*
 * NXVideo - small helpers: checked reads, packets, time arithmetic, names
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "../nxv_internal.h"

/* ---- reader ---- */

int64_t nxv_io_read_some(nxv_io_t *io, uint64_t off, void *buf, size_t n) {
    size_t got = 0;
    if (!io || !io->r.read || (!buf && n)) return NXVIDEO_ERROR_INVALID;
    if (!io->pos_valid || io->pos != off) {
        int rc;
        if (!io->r.seek) return NXVIDEO_ERROR_IO;
        rc = io->r.seek(io->r.user, off);
        if (rc < 0) { io->pos_valid = 0; return rc; }
        io->pos = off;
        io->pos_valid = 1;
    }
    while (got < n) {
        int64_t rc = io->r.read(io->r.user, (uint8_t *)buf + got, n - got);
        if (rc < 0) { io->pos_valid = 0; return rc; }
        /* A reader that claims more than it was asked for would make us
         * trust bytes that were never written into buf. */
        if ((uint64_t)rc > n - got) { io->pos_valid = 0; return NXVIDEO_ERROR_IO; }
        if (rc == 0) break;
        got += (size_t)rc;
    }
    io->pos += got;
    return (int64_t)got;
}

nxvideo_error_t nxv_io_read_at(nxv_io_t *io, uint64_t off, void *buf, size_t n) {
    int64_t rc = nxv_io_read_some(io, off, buf, n);
    if (rc < 0) return (nxvideo_error_t)rc;
    return (uint64_t)rc == n ? NXVIDEO_SUCCESS : NXVIDEO_ERROR_IO;
}

void nxvideo_reader_close(nxvideo_reader_t *reader) {
    if (!reader) return;
    if (reader->close) reader->close(reader->user);
    memset(reader, 0, sizeof *reader);
}

/* ---- packets ---- */

void nxvideo_packet_init(nxvideo_packet_t *pkt) {
    if (pkt) memset(pkt, 0, sizeof *pkt);
}

void nxvideo_packet_free(nxvideo_packet_t *pkt) {
    if (!pkt) return;
    free(pkt->data);
    memset(pkt, 0, sizeof *pkt);
}

#define NXV_PACKET_PAD 16u

nxvideo_error_t nxv_packet_reserve(nxvideo_packet_t *pkt, size_t size) {
    if (size > NXVIDEO_MAX_PACKET_SIZE) return NXVIDEO_ERROR_LIMIT;
    if (!pkt->data || pkt->capacity < size + NXV_PACKET_PAD) {
        /* Grow in steps so a stream of slowly growing packets does not
         * reallocate every time. The old contents are not needed. */
        size_t want = size + NXV_PACKET_PAD + (size >> 2);
        uint8_t *p = (uint8_t *)malloc(want);
        if (!p) return NXVIDEO_ERROR_NO_MEMORY;
        free(pkt->data);
        pkt->data = p;
        pkt->capacity = want;
    }
    memset(pkt->data + size, 0, NXV_PACKET_PAD);
    pkt->size = size;
    return NXVIDEO_SUCCESS;
}

/* ---- sample index ---- */

nxvideo_error_t nxv_track_add(nxv_track_t *t, const nxv_sample_t *s) {
    if (t->count >= NXVIDEO_MAX_INDEX_ENTRIES) return NXVIDEO_ERROR_LIMIT;
    if (t->count == t->cap) {
        uint32_t ncap = t->cap ? t->cap * 2 : 256;
        nxv_sample_t *p;
        if (ncap > NXVIDEO_MAX_INDEX_ENTRIES) ncap = NXVIDEO_MAX_INDEX_ENTRIES;
        p = (nxv_sample_t *)realloc(t->samples, (size_t)ncap * sizeof *p);
        if (!p) return NXVIDEO_ERROR_NO_MEMORY;
        t->samples = p;
        t->cap = ncap;
    }
    t->samples[t->count++] = *s;
    return NXVIDEO_SUCCESS;
}

nxvideo_error_t nxv_track_set_extradata(nxv_track_t *t, const uint8_t *data, size_t size) {
    uint8_t *p;
    if (size == 0) return NXVIDEO_SUCCESS;
    if (!data) return NXVIDEO_ERROR_INVALID;
    if (size > NXVIDEO_MAX_EXTRADATA) return NXVIDEO_ERROR_LIMIT;
    p = (uint8_t *)malloc(size);
    if (!p) return NXVIDEO_ERROR_NO_MEMORY;
    memcpy(p, data, size);
    free(t->extradata);
    t->extradata = p;
    t->st.extradata = p;
    t->st.extradata_size = size;
    return NXVIDEO_SUCCESS;
}

/* ---- time ---- */

/* a * b / c without losing the top of the 128-bit product. Written out by
 * hand because NeolyxOS programs do not link libgcc's 128-bit division. */
uint64_t nxv_muldiv(uint64_t a, uint64_t b, uint64_t c) {
    uint64_t a0 = (uint32_t)a, a1 = a >> 32, b0 = (uint32_t)b, b1 = b >> 32;
    uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    uint64_t mid = (p00 >> 32) + (uint32_t)p01 + (uint32_t)p10;
    uint64_t lo = (p00 & 0xFFFFFFFFu) | (mid << 32);
    uint64_t hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
    uint64_t q, rem;
    if (c == 0) return UINT64_MAX;
    if (hi >= c) return UINT64_MAX;         /* the quotient does not fit */
    if (hi == 0) {
        q = lo / c;
        rem = lo % c;
    } else {
        /* schoolbook division, one bit at a time; hi < c holds throughout */
        for (int i = 0; i < 64; i++) {
            uint64_t carry = hi >> 63;
            hi = (hi << 1) | (lo >> 63);
            lo <<= 1;
            if (carry || hi >= c) { hi -= c; lo |= 1; }
        }
        q = lo;
        rem = hi;
    }
    if (rem >= c - rem && q != UINT64_MAX) q++;     /* round to nearest */
    return q;
}

int64_t nxv_ticks_to_us(const nxv_track_t *t, int64_t ticks) {
    /* Work on magnitudes so that negative times (samples before an edit
     * list's start) round the same way as positive ones. */
    const uint64_t limit = (uint64_t)INT64_MAX / 4;
    uint64_t mag, us;
    int neg = 0;
    int64_t v;
    if (ticks >= 0 && t->tick_shift < 0 && ticks > INT64_MAX + t->tick_shift) v = INT64_MAX;
    else if (ticks < 0 && t->tick_shift > 0 && ticks < INT64_MIN + t->tick_shift) v = INT64_MIN + 1;
    else v = ticks - t->tick_shift;
    if (v < 0) { neg = 1; mag = (uint64_t)(-(v + 1)) + 1u; } else mag = (uint64_t)v;
    us = nxv_muldiv(mag, (uint64_t)t->ts_num * 1000000u, t->ts_den ? t->ts_den : 1u);
    if (us > limit) us = limit;
    v = neg ? -(int64_t)us : (int64_t)us;
    return v + t->offset_us;    /* |offset_us| is kept below limit by the demuxers */
}

/* ---- names ---- */

void nxv_copy_name(char *dst, size_t cap, const char *src) {
    size_t i = 0;
    if (!dst || cap == 0) return;
    if (src) for (; i + 1 < cap && src[i]; i++) dst[i] = src[i];
    dst[i] = 0;
}

void nxv_append_str(char *dst, size_t cap, const char *s) {
    size_t n;
    if (!dst || cap == 0 || !s) return;
    n = strlen(dst);
    if (n >= cap) return;
    nxv_copy_name(dst + n, cap - n, s);
}

void nxv_append_int(char *dst, size_t cap, int64_t v) {
    char tmp[24];
    int i = (int)sizeof tmp;
    uint64_t u = v < 0 ? (uint64_t)(-(v + 1)) + 1u : (uint64_t)v;
    tmp[--i] = 0;
    do { tmp[--i] = (char)('0' + (int)(u % 10)); u /= 10; } while (u && i > 1);
    if (v < 0) tmp[--i] = '-';
    nxv_append_str(dst, cap, tmp + i);
}

void nxv_tag_name(uint32_t tag, char *dst, size_t cap) {
    char tmp[5];
    for (int i = 0; i < 4; i++) {
        uint8_t c = (uint8_t)(tag >> (8 * i));
        /* A tag is file data: never copy control or non-ASCII bytes into
         * a string that ends up in logs and on screen. */
        tmp[i] = (c > 32 && c < 127) ? (char)c : (c == 32 ? ' ' : '?');
    }
    tmp[4] = 0;
    nxv_copy_name(dst, cap, tmp);
}

const char *nxvideo_codec_name(nxvideo_codec_t id) {
    switch (id) {
    case NXVIDEO_CODEC_H264:     return "H.264";
    case NXVIDEO_CODEC_H265:     return "H.265";
    case NXVIDEO_CODEC_VP8:      return "VP8";
    case NXVIDEO_CODEC_VP9:      return "VP9";
    case NXVIDEO_CODEC_AV1:      return "AV1";
    case NXVIDEO_CODEC_MPEG4:    return "MPEG-4 Part 2";
    case NXVIDEO_CODEC_MPEG2:    return "MPEG-2";
    case NXVIDEO_CODEC_MJPEG:    return "Motion JPEG";
    case NXVIDEO_CODEC_RAWVIDEO: return "raw video";
    case NXVIDEO_CODEC_PCM:      return "PCM";
    case NXVIDEO_CODEC_AAC:      return "AAC";
    case NXVIDEO_CODEC_MP3:      return "MP3";
    case NXVIDEO_CODEC_AC3:      return "AC-3";
    case NXVIDEO_CODEC_OPUS:     return "Opus";
    case NXVIDEO_CODEC_VORBIS:   return "Vorbis";
    case NXVIDEO_CODEC_FLAC:     return "FLAC";
    case NXVIDEO_CODEC_UNKNOWN:  break;
    }
    return "unknown";
}

nxvideo_error_t nxv_check_dimensions(int64_t width, int64_t height) {
    if (width <= 0 || height <= 0) return NXVIDEO_ERROR_INVALID;
    if (width > NXVIDEO_MAX_WIDTH || height > NXVIDEO_MAX_HEIGHT) return NXVIDEO_ERROR_LIMIT;
    if (width * height > (int64_t)NXVIDEO_MAX_PIXELS) return NXVIDEO_ERROR_LIMIT;
    return NXVIDEO_SUCCESS;
}
