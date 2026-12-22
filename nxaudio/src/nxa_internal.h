/*
 * NXAudio - internal interfaces shared by the source files
 *
 * Not installed. Tests include it to reach the allocation counters and the
 * MD5 helper.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXA_INTERNAL_H
#define NXA_INTERNAL_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>
#include "nxaudio/nxaudio_types.h"
#include "nxaudio/nxaudio_io.h"
#include "nxaudio/nxaudio_decode.h"

/* ============ Allocation ============
 * Every allocation of the library goes through these, so a test can read
 * how much is live and what the peak was. Single-threaded counters. */
void *nxa_alloc(size_t size);                       /* malloc; NULL for size 0 */
void *nxa_calloc(size_t count, size_t size);        /* zeroed; NULL on overflow */
void  nxa_free(void *ptr);
/* count * size, or 0 with *ok = 0 when the product does not fit in size_t. */
size_t nxa_mul_size(size_t count, size_t size, int *ok);

typedef struct {
    uint64_t live_bytes;
    uint64_t peak_bytes;
    uint64_t live_blocks;
    uint64_t total_allocs;
} nxa_alloc_stats_t;
void nxa_alloc_get_stats(nxa_alloc_stats_t *stats);
void nxa_alloc_reset_peak(void);

/* ============ Buffered byte source over a reader ============ */
#define NXA_SRC_BUF 8192
#define NXA_SRC_KEEP 2048       /* bytes behind the read position that stay reachable */

typedef struct {
    nxaudio_reader_t rd;
    uint64_t base;          /* file offset of buf[0] */
    size_t   pos, len;      /* next byte, bytes valid in buf */
    int      eof;           /* the reader returned 0 */
    int      io_error;      /* the reader returned an error (sticky) */
    uint8_t  buf[NXA_SRC_BUF];
} nxa_src_t;

void     nxa_src_init(nxa_src_t *s, const nxaudio_reader_t *rd);
/* Refill the buffer. 1 when at least one byte is available, 0 at the end or
 * on an I/O error (io_error tells which). */
int      nxa_src_fill(nxa_src_t *s);
/* Up to n bytes; fewer only at the end or on an error. */
size_t   nxa_src_read(nxa_src_t *s, void *dst, size_t n);
/* Skip n bytes forward (seeks when the reader can, reads otherwise).
 * 0, or NXAUDIO_ERROR_IO. Skipping past the end is not an error. */
int      nxa_src_skip(nxa_src_t *s, uint64_t n);
/* Absolute position. NXAUDIO_ERROR_UNSUPPORTED when the reader cannot seek
 * and the target is outside the buffer. */
int      nxa_src_seek(nxa_src_t *s, uint64_t offset);
/* -1 when unknown. */
int64_t  nxa_src_size(nxa_src_t *s);
int      nxa_src_can_seek(const nxa_src_t *s);

static inline uint64_t nxa_src_tell(const nxa_src_t *s) { return s->base + s->pos; }

/* One byte, or -1 at the end / on error. */
static inline int nxa_src_byte(nxa_src_t *s) {
    if (s->pos >= s->len && !nxa_src_fill(s)) return -1;
    return s->buf[s->pos++];
}

/* ============ MD5 (RFC 1321), for FLAC's STREAMINFO signature ============ */
typedef struct {
    uint32_t state[4];
    uint64_t bytes;
    uint8_t  block[64];
} nxa_md5_t;

void nxa_md5_init(nxa_md5_t *m);
void nxa_md5_update(nxa_md5_t *m, const void *data, size_t size);
void nxa_md5_final(nxa_md5_t *m, uint8_t digest[16]);

/* ============ Codec interface ============ */
typedef struct nxa_codec {
    const char *name;
    /* The source is positioned at byte 0. Parses headers, fills dec->info
     * and dec->priv. On failure it frees what it allocated. */
    nxaudio_error_t (*open)(nxaudio_decoder_t *dec);
    int64_t (*read_f32)(nxaudio_decoder_t *dec, float *out, size_t frames);
    /* NULL when the codec has no integer output. */
    int64_t (*read_s32)(nxaudio_decoder_t *dec, int32_t *out, size_t frames);
    nxaudio_error_t (*seek)(nxaudio_decoder_t *dec, uint64_t frame);
    uint64_t (*tell)(const nxaudio_decoder_t *dec);
    int (*verified)(const nxaudio_decoder_t *dec);     /* may be NULL */
    void (*close)(nxaudio_decoder_t *dec);
} nxa_codec_t;

struct nxaudio_decoder {
    const nxa_codec_t      *codec;
    nxaudio_stream_info_t   info;
    nxa_src_t               src;
    void                   *priv;
};

extern const nxa_codec_t nxa_codec_wav;
extern const nxa_codec_t nxa_codec_aiff;
extern const nxa_codec_t nxa_codec_flac;
extern const nxa_codec_t nxa_codec_mp3;

/* Size of an ID3v2 tag at p (10 header bytes given), or 0 when there is none. */
uint32_t nxa_id3v2_size(const uint8_t *p);

/* Shared PCM sample conversion (wav.c, aiff.c). */
typedef enum {
    NXA_PCM_U8, NXA_PCM_S8, NXA_PCM_S16LE, NXA_PCM_S16BE, NXA_PCM_S24LE, NXA_PCM_S24BE,
    NXA_PCM_S32LE, NXA_PCM_S32BE, NXA_PCM_F32LE, NXA_PCM_F32BE, NXA_PCM_F64LE, NXA_PCM_F64BE,
} nxa_pcm_layout_t;

typedef struct {
    nxa_pcm_layout_t layout;
    uint32_t bytes_per_sample;
    uint32_t block_align;       /* bytes per frame */
    uint64_t data_offset;       /* first byte of the samples */
    uint64_t total_frames;
    uint64_t pos;               /* next frame */
} nxa_pcm_stream_t;

int64_t nxa_pcm_read(nxaudio_decoder_t *dec, nxa_pcm_stream_t *st, float *out_f, int32_t *out_i, size_t frames);
nxaudio_error_t nxa_pcm_seek(nxaudio_decoder_t *dec, nxa_pcm_stream_t *st, uint64_t frame);

static inline uint16_t nxa_rd16le(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint16_t nxa_rd16be(const uint8_t *p) { return (uint16_t)(p[1] | (p[0] << 8)); }
static inline uint32_t nxa_rd32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint32_t nxa_rd32be(const uint8_t *p) {
    return (uint32_t)p[3] | ((uint32_t)p[2] << 8) | ((uint32_t)p[1] << 16) | ((uint32_t)p[0] << 24);
}

#endif /* NXA_INTERNAL_H */
