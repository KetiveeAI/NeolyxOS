/*
 * NXVideo - internal declarations shared by the engine's source files
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXV_INTERNAL_H
#define NXV_INTERNAL_H

#include "nxvideo/nxvideo.h"
#include <string.h>
#include <stdlib.h>

/* ---- bytes ---- */
static inline uint32_t nxv_rb16(const uint8_t *p) { return ((uint32_t)p[0] << 8) | p[1]; }
static inline uint32_t nxv_rb24(const uint8_t *p) { return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2]; }
static inline uint32_t nxv_rb32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static inline uint64_t nxv_rb64(const uint8_t *p) { return ((uint64_t)nxv_rb32(p) << 32) | nxv_rb32(p + 4); }
static inline uint32_t nxv_rl16(const uint8_t *p) { return ((uint32_t)p[1] << 8) | p[0]; }
static inline uint32_t nxv_rl32(const uint8_t *p) {
    return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
}

/* Container tags as stored in nxvideo_stream_t.fourcc: first character in the low byte */
#define NXV_TAG(a, b, c, d) ((uint32_t)(uint8_t)(a) | ((uint32_t)(uint8_t)(b) << 8) | \
                             ((uint32_t)(uint8_t)(c) << 16) | ((uint32_t)(uint8_t)(d) << 24))

/* ---- reader with a known position ---- */
typedef struct {
    nxvideo_reader_t r;
    int64_t  size;          /* -1: unknown */
    uint64_t pos;
    int      pos_valid;
} nxv_io_t;

/* Exactly n bytes from offset off, or an error (NXVIDEO_ERROR_IO when the
 * data ends first). */
nxvideo_error_t nxv_io_read_at(nxv_io_t *io, uint64_t off, void *buf, size_t n);
/* Up to n bytes; returns the count (0 at the end) or a negative error. */
int64_t nxv_io_read_some(nxv_io_t *io, uint64_t off, void *buf, size_t n);

/* ---- sample index ----
 * Both containers are turned into the same thing at open: one array per
 * track that says where each sample is and when it plays. Reading and
 * seeking then work the same for every container (demux.c). */
#define NXV_SAMPLE_KEY  1u

typedef struct {
    uint64_t offset;        /* in the file */
    int64_t  dts;           /* decode time, in track ticks */
    uint32_t size;
    int32_t  cts;           /* presentation time minus decode time, ticks */
    uint32_t duration;      /* ticks */
    uint32_t flags;
} nxv_sample_t;

typedef struct {
    nxvideo_stream_t st;
    uint8_t     *extradata;     /* st.extradata points here */
    nxv_sample_t *samples;
    uint32_t     count, cap, cursor;
    uint32_t     ts_num, ts_den;    /* one tick lasts ts_num / ts_den seconds */
    int64_t      tick_shift;        /* taken off every time (MP4 edit list media time) */
    int64_t      offset_us;         /* added to every time (MP4 empty edit, AVI start) */
} nxv_track_t;

struct nxvideo_demuxer {
    nxv_io_t     io;
    const char  *container;
    nxv_track_t  tracks[NXVIDEO_MAX_STREAMS];
    int          ntracks;
    int64_t      duration_us;
};

typedef struct {
    const char *name;
    /* 0: not this format; higher: more certain (at most 100) */
    int (*probe)(const uint8_t *head, size_t len);
    /* Fill d->tracks. On failure demux.c frees whatever was added. */
    nxvideo_error_t (*open)(struct nxvideo_demuxer *d);
} nxv_format_t;

extern const nxv_format_t nxv_format_mp4;
extern const nxv_format_t nxv_format_avi;

/* Append a sample. NXVIDEO_ERROR_LIMIT past NXVIDEO_MAX_INDEX_ENTRIES. */
nxvideo_error_t nxv_track_add(nxv_track_t *t, const nxv_sample_t *s);
/* Copy codec setup data into the track. */
nxvideo_error_t nxv_track_set_extradata(nxv_track_t *t, const uint8_t *data, size_t size);
int64_t nxv_ticks_to_us(const nxv_track_t *t, int64_t ticks);

/* floor-free a * b / c rounded to nearest, saturating at UINT64_MAX; c != 0 */
uint64_t nxv_muldiv(uint64_t a, uint64_t b, uint64_t c);

nxvideo_error_t nxv_packet_reserve(nxvideo_packet_t *pkt, size_t size);
void nxv_copy_name(char *dst, size_t cap, const char *src);
/* Printable form of a container tag, for codecs the engine cannot name */
void nxv_tag_name(uint32_t tag, char *dst, size_t cap);
/* Decimal number into dst (the engine does not use printf: stdio is only
 * linked by the FILE reader). */
void nxv_append_str(char *dst, size_t cap, const char *s);
void nxv_append_int(char *dst, size_t cap, int64_t v);

/* ---- raw video layouts (nxvideo_stream_t.raw_layout) ---- */
enum {
    NXV_RAW_NONE = 0,
    NXV_RAW_BGR24_BOTTOMUP,     /* Windows DIB, rows padded to 4 bytes, last row first */
    NXV_RAW_BGR24_TOPDOWN,      /* the same with a negative height */
    NXV_RAW_BGRA_BOTTOMUP,
    NXV_RAW_BGRA_TOPDOWN,
    NXV_RAW_RGB24,              /* QuickTime 'raw ' depth 24 */
    NXV_RAW_ARGB,               /* QuickTime 'raw ' depth 32 */
    NXV_RAW_I420,               /* planar Y U V */
    NXV_RAW_YV12,               /* planar Y V U */
    NXV_RAW_YUY2,               /* packed Y0 U Y1 V */
    NXV_RAW_UYVY,               /* packed U Y0 V Y1 */
    NXV_RAW_GRAY8,
};

/* ---- codecs ---- */
extern const nxvideo_codec_desc_t nxv_codec_mjpeg;
extern const nxvideo_codec_desc_t nxv_codec_rawvideo;
extern const nxvideo_codec_desc_t nxv_codec_pcm;
#ifdef NXVIDEO_HAVE_H264
extern const nxvideo_codec_desc_t nxv_codec_h264;
#endif

/* Checks a picture size against the limits. */
nxvideo_error_t nxv_check_dimensions(int64_t width, int64_t height);

#endif /* NXV_INTERNAL_H */
