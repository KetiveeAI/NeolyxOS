/*
 * NXVideo - uncompressed video
 *
 * The demuxer says how the bytes are laid out (stream->raw_layout, one of
 * NXV_RAW_*) and what comes out (stream->raw_format); open() checks that
 * the two agree. Each packet holds one whole picture:
 *
 *   BGR24_* / BGRA_*   Windows DIB rows (24-bit rows padded to 4 bytes),
 *                      *_BOTTOMUP stores the last row first   -> BGR24 / BGRA32
 *   RGB24              QuickTime 'raw ' depth 24, rows packed  -> RGB24
 *   ARGB               QuickTime 'raw ' depth 32 (A,R,G,B)     -> BGRA32
 *   I420 / YV12        planar, chroma (w+1)/2 x (h+1)/2         -> YUV420P
 *   YUY2 / UYVY        packed 4:2:2, (w+1)/2 pairs per row      -> YUV422P
 *   GRAY8              one byte per pixel                       -> GRAY8
 *
 * A packet shorter than one picture is NXVIDEO_ERROR_DECODE (bytes past
 * the picture are ignored). YUV output is marked limited range with an
 * unspecified matrix; RGB and GRAY8 output is marked full range.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "../nxv_internal.h"

#define RAW_POOL_FRAMES 8     /* frames the caller may hold at once */

typedef struct {
    uint32_t                layout;
    nxvideo_pixel_format_t  format;
    int32_t                 width, height;
    uint64_t                frame_bytes;
    nxvideo_frame_pool_t    pool;
    nxvideo_frame_info_t    out;            /* waiting for receive */
    int                     pending, draining;
} raw_ctx_t;

/* Output format for a layout, or -1 for an unknown layout. */
static int layout_format(uint32_t layout) {
    switch (layout) {
    case NXV_RAW_BGR24_BOTTOMUP: case NXV_RAW_BGR24_TOPDOWN: return NXVIDEO_PIXEL_BGR24;
    case NXV_RAW_BGRA_BOTTOMUP: case NXV_RAW_BGRA_TOPDOWN:   return NXVIDEO_PIXEL_BGRA32;
    case NXV_RAW_RGB24:                                      return NXVIDEO_PIXEL_RGB24;
    case NXV_RAW_ARGB:                                       return NXVIDEO_PIXEL_BGRA32;
    case NXV_RAW_I420: case NXV_RAW_YV12:                    return NXVIDEO_PIXEL_YUV420P;
    case NXV_RAW_YUY2: case NXV_RAW_UYVY:                    return NXVIDEO_PIXEL_YUV422P;
    case NXV_RAW_GRAY8:                                      return NXVIDEO_PIXEL_GRAY8;
    default: break;
    }
    return -1;
}

/* Bytes in one row of the source (the first plane for planar layouts). */
static uint64_t src_stride(uint32_t layout, uint64_t w) {
    switch (layout) {
    case NXV_RAW_BGR24_BOTTOMUP: case NXV_RAW_BGR24_TOPDOWN: return (w * 3 + 3) & ~(uint64_t)3;
    case NXV_RAW_BGRA_BOTTOMUP: case NXV_RAW_BGRA_TOPDOWN:
    case NXV_RAW_ARGB:                                       return w * 4;
    case NXV_RAW_RGB24:                                      return w * 3;
    case NXV_RAW_YUY2: case NXV_RAW_UYVY:                    return (w + 1) / 2 * 4;
    default:                                                 return w;
    }
}

static uint64_t frame_size(uint32_t layout, uint64_t w, uint64_t h) {
    uint64_t size = src_stride(layout, w) * h;
    if (layout == NXV_RAW_I420 || layout == NXV_RAW_YV12)
        size += 2 * ((w + 1) / 2) * ((h + 1) / 2);
    return size;
}

static nxvideo_error_t raw_open(const nxvideo_stream_t *st, void **priv) {
    raw_ctx_t *c;
    int fmt;
    nxvideo_error_t rc;
    if (!st || !priv) return NXVIDEO_ERROR_INVALID;
    *priv = NULL;
    if (st->type != NXVIDEO_MEDIA_VIDEO || st->codec != NXVIDEO_CODEC_RAWVIDEO) return NXVIDEO_ERROR_INVALID;
    fmt = layout_format(st->raw_layout);
    if (fmt < 0 || (nxvideo_pixel_format_t)fmt != st->raw_format) return NXVIDEO_ERROR_UNSUPPORTED;
    rc = nxv_check_dimensions(st->width, st->height);
    if (rc != NXVIDEO_SUCCESS) return rc;
    c = (raw_ctx_t *)calloc(1, sizeof *c);
    if (!c) return NXVIDEO_ERROR_NO_MEMORY;
    c->layout = st->raw_layout;
    c->format = (nxvideo_pixel_format_t)fmt;
    c->width = st->width;
    c->height = st->height;
    c->frame_bytes = frame_size(c->layout, (uint64_t)c->width, (uint64_t)c->height);
    if (c->frame_bytes > NXVIDEO_MAX_PACKET_SIZE) { free(c); return NXVIDEO_ERROR_LIMIT; }
    c->pool = nxvideo_frame_pool_create(RAW_POOL_FRAMES);
    if (!c->pool) { free(c); return NXVIDEO_ERROR_NO_MEMORY; }
    *priv = c;
    return NXVIDEO_SUCCESS;
}

static void raw_close(void *priv) {
    raw_ctx_t *c = (raw_ctx_t *)priv;
    if (!c) return;
    nxvideo_frame_free(&c->out);
    nxvideo_frame_pool_destroy(c->pool);
    free(c);
}

/* Copy / reorder one picture from src (at least c->frame_bytes long). */
static void convert(const raw_ctx_t *c, const uint8_t *src, nxvideo_frame_info_t *f) {
    const size_t w = (size_t)c->width, h = (size_t)c->height;
    const size_t stride = (size_t)src_stride(c->layout, w);

    switch (c->layout) {
    case NXV_RAW_BGR24_BOTTOMUP: case NXV_RAW_BGR24_TOPDOWN:
    case NXV_RAW_BGRA_BOTTOMUP: case NXV_RAW_BGRA_TOPDOWN:
    case NXV_RAW_RGB24: case NXV_RAW_GRAY8: {
        int bottom_up = c->layout == NXV_RAW_BGR24_BOTTOMUP || c->layout == NXV_RAW_BGRA_BOTTOMUP;
        size_t row_bytes = c->layout == NXV_RAW_GRAY8 ? w
                         : (c->layout == NXV_RAW_BGRA_BOTTOMUP || c->layout == NXV_RAW_BGRA_TOPDOWN) ? w * 4 : w * 3;
        for (size_t y = 0; y < h; y++) {
            const uint8_t *s = src + (bottom_up ? h - 1 - y : y) * stride;
            memcpy(f->data[0] + y * (size_t)f->linesize[0], s, row_bytes);
        }
        break;
    }
    case NXV_RAW_ARGB:
        for (size_t y = 0; y < h; y++) {
            const uint8_t *s = src + y * stride;
            uint8_t *d = f->data[0] + y * (size_t)f->linesize[0];
            for (size_t x = 0; x < w; x++, s += 4, d += 4) {
                d[0] = s[3]; d[1] = s[2]; d[2] = s[1]; d[3] = s[0];
            }
        }
        break;
    case NXV_RAW_I420: case NXV_RAW_YV12: {
        const size_t cw = (w + 1) / 2, ch = (h + 1) / 2;
        const uint8_t *p1 = src + w * h, *p2 = p1 + cw * ch;
        const uint8_t *u = c->layout == NXV_RAW_I420 ? p1 : p2;
        const uint8_t *v = c->layout == NXV_RAW_I420 ? p2 : p1;
        for (size_t y = 0; y < h; y++)
            memcpy(f->data[0] + y * (size_t)f->linesize[0], src + y * w, w);
        for (size_t y = 0; y < ch; y++) {
            memcpy(f->data[1] + y * (size_t)f->linesize[1], u + y * cw, cw);
            memcpy(f->data[2] + y * (size_t)f->linesize[2], v + y * cw, cw);
        }
        break;
    }
    case NXV_RAW_YUY2: case NXV_RAW_UYVY: {
        /* byte offsets of Y0, U, Y1, V inside each 4-byte pair */
        const int yuy2 = c->layout == NXV_RAW_YUY2;
        const size_t oy0 = yuy2 ? 0 : 1, ou = yuy2 ? 1 : 0, oy1 = yuy2 ? 2 : 3, ov = yuy2 ? 3 : 2;
        for (size_t y = 0; y < h; y++) {
            const uint8_t *s = src + y * stride;
            uint8_t *dy = f->data[0] + y * (size_t)f->linesize[0];
            uint8_t *du = f->data[1] + y * (size_t)f->linesize[1];
            uint8_t *dv = f->data[2] + y * (size_t)f->linesize[2];
            for (size_t x = 0; x < w; x += 2, s += 4) {
                dy[x] = s[oy0];
                if (x + 1 < w) dy[x + 1] = s[oy1];
                du[x / 2] = s[ou];
                dv[x / 2] = s[ov];
            }
        }
        break;
    }
    default:
        break;      /* rejected at open */
    }
}

static nxvideo_error_t raw_send(void *priv, const nxvideo_packet_t *pkt) {
    raw_ctx_t *c = (raw_ctx_t *)priv;
    nxvideo_frame_info_t f;
    nxvideo_error_t rc;
    if (!c || !pkt || (pkt->size && !pkt->data)) return NXVIDEO_ERROR_INVALID;
    if (c->draining) return NXVIDEO_ERROR_EOF;
    if (c->pending) return NXVIDEO_ERROR_AGAIN;
    if ((uint64_t)pkt->size < c->frame_bytes) return NXVIDEO_ERROR_DECODE;
    rc = nxvideo_frame_pool_get(c->pool, c->format, c->width, c->height, &f);
    if (rc != NXVIDEO_SUCCESS) return rc;
    convert(c, pkt->data, &f);
    f.keyframe = 1;
    f.full_range = (c->format == NXVIDEO_PIXEL_YUV420P || c->format == NXVIDEO_PIXEL_YUV422P) ? 0 : 1;
    f.matrix = NXVIDEO_MATRIX_UNSPECIFIED;
    f.pts_us = pkt->pts_us;
    f.duration_us = pkt->duration_us;
    f.pts = (double)pkt->pts_us / 1000000.0;
    f.duration = (double)pkt->duration_us / 1000000.0;
    c->out = f;
    c->pending = 1;
    return NXVIDEO_SUCCESS;
}

static nxvideo_error_t raw_drain(void *priv) {
    raw_ctx_t *c = (raw_ctx_t *)priv;
    if (!c) return NXVIDEO_ERROR_INVALID;
    c->draining = 1;
    return NXVIDEO_SUCCESS;
}

static nxvideo_error_t raw_receive(void *priv, nxvideo_frame_info_t *out) {
    raw_ctx_t *c = (raw_ctx_t *)priv;
    if (!c || !out) return NXVIDEO_ERROR_INVALID;
    if (!c->pending) return c->draining ? NXVIDEO_ERROR_EOF : NXVIDEO_ERROR_AGAIN;
    *out = c->out;                  /* the decoder's reference moves to the caller */
    memset(&c->out, 0, sizeof c->out);
    c->pending = 0;
    return NXVIDEO_SUCCESS;
}

static void raw_flush(void *priv) {
    raw_ctx_t *c = (raw_ctx_t *)priv;
    if (!c) return;
    nxvideo_frame_free(&c->out);
    c->pending = 0;
    c->draining = 0;
}

const nxvideo_codec_desc_t nxv_codec_rawvideo = {
    .id = NXVIDEO_CODEC_RAWVIDEO,
    .name = "rawvideo",
    .type = NXVIDEO_MEDIA_VIDEO,
    .intra_only = 1,
    .open = raw_open,
    .close = raw_close,
    .send = raw_send,
    .drain = raw_drain,
    .receive_video = raw_receive,
    .receive_audio = NULL,
    .flush = raw_flush,
};
