/*
 * NXVideo - H.264 / AVC codec: the engine side of the NXH264 decoder
 *
 * The decoder itself lives in src/codecs/h264/ (written from ITU-T Rec.
 * H.264, see nxh264.h for what it supports). This file feeds it packets
 * and turns its pictures into engine frames.
 *
 * Input: one access unit per packet.
 *   - MP4: the stream's extradata is the 'avcC' record; NAL units in a
 *     packet carry a length prefix.
 *   - AVI and bare streams: no extradata; packets hold Annex B start codes
 *     and carry their own parameter sets.
 * Output: YUV420P frames from a pool, in display order, cropped to the
 * visible size, with full_range / matrix from the stream's VUI.
 *
 * Timestamps. With B-frames, pictures leave the decoder in a different
 * order than their packets went in. MP4 packets carry the presentation
 * time of their own picture, and the decoder hands it back with that
 * picture. AVI has decode order times only, so there the times of the
 * packets still inside the decoder are kept sorted and each picture that
 * comes out takes the smallest one.
 *
 * Built only with NXVIDEO_HAVE_H264 (the Makefile sets it); without the
 * define this file is empty and the engine reports H.264 as unsupported.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "../nxv_internal.h"

#ifdef NXVIDEO_HAVE_H264

#include "h264/nxh264.h"

/* Memory for all reference and reordering pictures of one decoder. A
 * stream that needs more is refused with NXVIDEO_ERROR_LIMIT. */
#ifndef NXVIDEO_H264_MAX_DPB_BYTES
#define NXVIDEO_H264_MAX_DPB_BYTES  ((int64_t)256 * 1024 * 1024)
#endif

#define H264_POOL_FRAMES    24
#define H264_TIMES          64      /* packets whose times are remembered */

typedef struct {
    int64_t pts_us, duration_us;
} h264_time_t;

typedef struct {
    nxh264_t            *dec;
    nxvideo_frame_pool_t pool;
    int                  draining;
    int                  sort_times;        /* 1: container times are in decode order */
    h264_time_t          times[H264_TIMES];
    int                  ntimes;
} h264_ctx_t;

static nxvideo_error_t map_error(int rc) {
    switch (rc) {
    case NXH264_OK:              return NXVIDEO_SUCCESS;
    case NXH264_ERR_INVALID:     return NXVIDEO_ERROR_INVALID;
    case NXH264_ERR_NOMEM:       return NXVIDEO_ERROR_NO_MEMORY;
    case NXH264_ERR_UNSUPPORTED: return NXVIDEO_ERROR_UNSUPPORTED;
    case NXH264_ERR_LIMIT:       return NXVIDEO_ERROR_LIMIT;
    case NXH264_ERR_AGAIN:       return NXVIDEO_ERROR_AGAIN;
    default:                     return NXVIDEO_ERROR_DECODE;
    }
}

static void h264_close(void *priv) {
    h264_ctx_t *c = (h264_ctx_t *)priv;
    if (!c) return;
    nxh264_destroy(c->dec);
    nxvideo_frame_pool_destroy(c->pool);
    free(c);
}

static nxvideo_error_t h264_open(const nxvideo_stream_t *st, void **priv) {
    h264_ctx_t *c;
    nxh264_config_t cfg;
    int rc;

    if (!st || !priv) return NXVIDEO_ERROR_INVALID;
    *priv = NULL;
    if (st->type != NXVIDEO_MEDIA_VIDEO || st->codec != NXVIDEO_CODEC_H264) return NXVIDEO_ERROR_INVALID;
    if (st->extradata_size && !st->extradata) return NXVIDEO_ERROR_INVALID;

    c = (h264_ctx_t *)calloc(1, sizeof *c);
    if (!c) return NXVIDEO_ERROR_NO_MEMORY;
    cfg.max_width = NXVIDEO_MAX_WIDTH;
    cfg.max_height = NXVIDEO_MAX_HEIGHT;
    cfg.max_pixels = NXVIDEO_MAX_PIXELS;
    cfg.max_dpb_bytes = NXVIDEO_H264_MAX_DPB_BYTES;
    rc = nxh264_create(&cfg, &c->dec);
    if (rc != NXH264_OK) {
        free(c);
        return rc == NXH264_ERR_NOMEM ? NXVIDEO_ERROR_NO_MEMORY : NXVIDEO_ERROR_INIT;
    }
    c->pool = nxvideo_frame_pool_create(H264_POOL_FRAMES);
    if (!c->pool) {
        h264_close(c);
        return NXVIDEO_ERROR_NO_MEMORY;
    }
    /* An 'avcC' record starts with configurationVersion 1; Annex B data
     * (which some AVI writers store as extradata) starts with a zero byte. */
    if (st->extradata_size >= 7 && st->extradata[0] == 1) {
        rc = nxh264_set_avcc(c->dec, st->extradata, st->extradata_size);
        if (rc == NXH264_OK) rc = nxh264_check_support(c->dec);
        if (rc != NXH264_OK) {
            nxvideo_error_t e = rc == NXH264_ERR_DATA ? NXVIDEO_ERROR_FORMAT : map_error(rc);
            h264_close(c);
            return e;
        }
    } else {
        c->sort_times = 1;
        if (st->extradata_size) {
            /* parameter sets with start codes: decode them like a packet */
            rc = nxh264_decode(c->dec, st->extradata, st->extradata_size, 0);
            if (rc == NXH264_OK) rc = nxh264_check_support(c->dec);
            if (rc == NXH264_ERR_UNSUPPORTED || rc == NXH264_ERR_LIMIT || rc == NXH264_ERR_NOMEM) {
                nxvideo_error_t e = map_error(rc);
                h264_close(c);
                return e;
            }
        }
    }
    *priv = c;
    return NXVIDEO_SUCCESS;
}

/* Remember a packet's times; the oldest entry goes when the table is full. */
static void times_add(h264_ctx_t *c, int64_t pts_us, int64_t duration_us) {
    if (c->ntimes == H264_TIMES) {
        memmove(&c->times[0], &c->times[1], (H264_TIMES - 1) * sizeof c->times[0]);
        c->ntimes--;
    }
    c->times[c->ntimes].pts_us = pts_us;
    c->times[c->ntimes].duration_us = duration_us;
    c->ntimes++;
}

/* Take the entry for a picture: the one with this pts, or with the
 * smallest pts when the container's times are in decode order. */
static h264_time_t times_take(h264_ctx_t *c, int64_t pts_us) {
    h264_time_t t;
    int best = -1;
    t.pts_us = pts_us;
    t.duration_us = 0;
    for (int i = 0; i < c->ntimes; i++) {
        if (c->sort_times) {
            if (best < 0 || c->times[i].pts_us < c->times[best].pts_us) best = i;
        } else if (c->times[i].pts_us == pts_us) {
            best = i;
            break;
        }
    }
    if (best < 0) return t;
    t = c->times[best];
    memmove(&c->times[best], &c->times[best + 1], (size_t)(c->ntimes - best - 1) * sizeof c->times[0]);
    c->ntimes--;
    return t;
}

static nxvideo_error_t h264_send(void *priv, const nxvideo_packet_t *pkt) {
    h264_ctx_t *c = (h264_ctx_t *)priv;
    int rc;
    if (!c || !pkt || (pkt->size && !pkt->data)) return NXVIDEO_ERROR_INVALID;
    if (c->draining) return NXVIDEO_ERROR_EOF;
    /* pictures of the decoder stay valid only until its next call */
    if (nxh264_frames_ready(c->dec) > 0) return NXVIDEO_ERROR_AGAIN;
    if (pkt->size > NXVIDEO_MAX_PACKET_SIZE) return NXVIDEO_ERROR_LIMIT;
    if (pkt->size == 0) return NXVIDEO_SUCCESS;

    times_add(c, pkt->pts_us, pkt->duration_us);
    rc = nxh264_decode(c->dec, pkt->data, pkt->size, pkt->pts_us);
    /* A damaged picture is concealed and still comes out; the caller
     * learns about the damage from the result. */
    return map_error(rc);
}

static nxvideo_error_t h264_drain(void *priv) {
    h264_ctx_t *c = (h264_ctx_t *)priv;
    if (!c) return NXVIDEO_ERROR_INVALID;
    if (!c->draining) {
        /* Frames not received yet stay in the decoder's queue. */
        nxh264_flush(c->dec);
        c->draining = 1;
    }
    return NXVIDEO_SUCCESS;
}

static void copy_plane(uint8_t *dst, int32_t dst_stride, const uint8_t *src, int32_t src_stride, int32_t w, int32_t h) {
    for (int32_t y = 0; y < h; y++)
        memcpy(dst + (size_t)y * (size_t)dst_stride, src + (size_t)y * (size_t)src_stride, (size_t)w);
}

static nxvideo_error_t h264_receive(void *priv, nxvideo_frame_info_t *out) {
    h264_ctx_t *c = (h264_ctx_t *)priv;
    nxh264_frame_t f;
    nxvideo_frame_info_t fr;
    nxvideo_error_t rc;
    h264_time_t t;
    int32_t cw, ch;

    if (!c || !out) return NXVIDEO_ERROR_INVALID;
    if (nxh264_get_frame(c->dec, &f) != NXH264_OK) return c->draining ? NXVIDEO_ERROR_EOF : NXVIDEO_ERROR_AGAIN;
    t = times_take(c, f.pts);

    rc = nxv_check_dimensions(f.width, f.height);
    if (rc != NXVIDEO_SUCCESS) return rc;
    memset(&fr, 0, sizeof fr);
    rc = nxvideo_frame_pool_get(c->pool, NXVIDEO_PIXEL_YUV420P, f.width, f.height, &fr);
    if (rc == NXVIDEO_ERROR_LIMIT) {
        /* the application holds every pool buffer: a one-off buffer instead */
        memset(&fr, 0, sizeof fr);
        rc = nxvideo_frame_alloc(&fr, NXVIDEO_PIXEL_YUV420P, f.width, f.height);
    }
    if (rc != NXVIDEO_SUCCESS) return rc;

    cw = (f.width + 1) / 2;
    ch = (f.height + 1) / 2;
    copy_plane(fr.data[0], fr.linesize[0], f.plane[0], f.stride[0], f.width, f.height);
    copy_plane(fr.data[1], fr.linesize[1], f.plane[1], f.stride[1], cw, ch);
    copy_plane(fr.data[2], fr.linesize[2], f.plane[2], f.stride[2], cw, ch);

    fr.keyframe = f.keyframe;
    fr.full_range = f.full_range;
    /* VUI matrix_coefficients (Table E-5): 1 BT.709; 5 and 6 BT.601 */
    fr.matrix = f.matrix == 1 ? NXVIDEO_MATRIX_BT709
              : (f.matrix == 5 || f.matrix == 6) ? NXVIDEO_MATRIX_BT601 : NXVIDEO_MATRIX_UNSPECIFIED;
    fr.pts_us = t.pts_us;
    fr.duration_us = t.duration_us;
    fr.pts = (double)t.pts_us / 1000000.0;
    fr.duration = (double)t.duration_us / 1000000.0;
    *out = fr;
    return NXVIDEO_SUCCESS;
}

static void h264_flush(void *priv) {
    h264_ctx_t *c = (h264_ctx_t *)priv;
    if (!c) return;
    nxh264_reset(c->dec);
    c->ntimes = 0;
    c->draining = 0;
}

const nxvideo_codec_desc_t nxv_codec_h264 = {
    .id = NXVIDEO_CODEC_H264,
    .name = "h264",
    .type = NXVIDEO_MEDIA_VIDEO,
    .intra_only = 0,
    .open = h264_open,
    .close = h264_close,
    .send = h264_send,
    .drain = h264_drain,
    .receive_video = h264_receive,
    .receive_audio = NULL,
    .flush = h264_flush,
};

#else

/* ISO C does not allow an empty translation unit. */
typedef int nxv_h264_not_built;

#endif /* NXVIDEO_HAVE_H264 */
