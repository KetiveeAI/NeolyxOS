/*
 * NXVideo - PCM audio "decoder"
 *
 * Turns every nxvideo_sample_format_t into interleaved 32-bit float. The
 * output buffer belongs to the decoder and is valid until the next call on
 * it. Integer formats map to -1..1 (the most negative value gives exactly
 * -1). Float input is passed through, except that NaN becomes 0 and values
 * outside -1..1 (infinities included) are clamped, so a damaged file
 * cannot push an out-of-range signal into the audio sink.
 *
 * Bytes at the end of a packet that do not make a whole frame (one sample
 * for every channel) are ignored.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "../nxv_internal.h"

typedef struct {
    nxvideo_sample_format_t fmt;
    int32_t     channels, sample_rate;
    uint32_t    bytes_per_sample;
    float      *buf;
    size_t      buf_cap;        /* floats */
    int32_t     frames;         /* in buf, waiting for receive */
    int64_t     pts_us;
    int         pending, draining;
} pcm_ctx_t;

static uint32_t sample_bytes(nxvideo_sample_format_t f) {
    switch (f) {
    case NXVIDEO_SAMPLE_U8: case NXVIDEO_SAMPLE_S8:
    case NXVIDEO_SAMPLE_ALAW: case NXVIDEO_SAMPLE_MULAW:   return 1;
    case NXVIDEO_SAMPLE_S16LE: case NXVIDEO_SAMPLE_S16BE:  return 2;
    case NXVIDEO_SAMPLE_S24LE: case NXVIDEO_SAMPLE_S24BE:  return 3;
    case NXVIDEO_SAMPLE_S32LE: case NXVIDEO_SAMPLE_S32BE:
    case NXVIDEO_SAMPLE_F32LE: case NXVIDEO_SAMPLE_F32BE:  return 4;
    case NXVIDEO_SAMPLE_F64LE: case NXVIDEO_SAMPLE_F64BE:  return 8;
    case NXVIDEO_SAMPLE_NONE: break;
    }
    return 0;
}

/* ITU-T G.711 expansion to 16-bit linear. */
static int32_t alaw_to_s16(uint8_t a) {
    int32_t t, seg;
    a ^= 0x55;
    t = (a & 0x0F) << 4;
    seg = (a & 0x70) >> 4;
    if (seg == 0) t += 8;
    else if (seg == 1) t += 0x108;
    else { t += 0x108; t <<= seg - 1; }
    return (a & 0x80) ? t : -t;
}

static int32_t mulaw_to_s16(uint8_t u) {
    int32_t t;
    u = (uint8_t)~u;
    t = ((u & 0x0F) << 3) + 0x84;
    t <<= (u & 0x70) >> 4;
    return (u & 0x80) ? (0x84 - t) : (t - 0x84);
}

/* Two's complement sign extension of an n-bit value without relying on
 * implementation-defined conversions. */
static int64_t sext(uint64_t v, unsigned bits) {
    uint64_t sign = (uint64_t)1 << (bits - 1);
    return (int64_t)(v & (sign - 1)) - (int64_t)(v & sign);
}

static float clamp_unit(double v) {
    if (v != v) return 0.0f;            /* NaN */
    if (v > 1.0) return 1.0f;
    if (v < -1.0) return -1.0f;
    return (float)v;
}

static float convert_one(nxvideo_sample_format_t f, const uint8_t *p) {
    switch (f) {
    case NXVIDEO_SAMPLE_U8:    return (float)((int32_t)p[0] - 128) / 128.0f;
    case NXVIDEO_SAMPLE_S8:    return (float)sext(p[0], 8) / 128.0f;
    case NXVIDEO_SAMPLE_S16LE: return (float)sext(nxv_rl16(p), 16) / 32768.0f;
    case NXVIDEO_SAMPLE_S16BE: return (float)sext(nxv_rb16(p), 16) / 32768.0f;
    case NXVIDEO_SAMPLE_S24LE:
        return (float)sext((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16), 24) / 8388608.0f;
    case NXVIDEO_SAMPLE_S24BE: return (float)sext(nxv_rb24(p), 24) / 8388608.0f;
    case NXVIDEO_SAMPLE_S32LE: return (float)((double)sext(nxv_rl32(p), 32) / 2147483648.0);
    case NXVIDEO_SAMPLE_S32BE: return (float)((double)sext(nxv_rb32(p), 32) / 2147483648.0);
    case NXVIDEO_SAMPLE_F32LE: case NXVIDEO_SAMPLE_F32BE: {
        uint32_t u = f == NXVIDEO_SAMPLE_F32LE ? nxv_rl32(p) : nxv_rb32(p);
        float v;
        memcpy(&v, &u, sizeof v);
        return clamp_unit((double)v);
    }
    case NXVIDEO_SAMPLE_F64LE: case NXVIDEO_SAMPLE_F64BE: {
        uint64_t u = f == NXVIDEO_SAMPLE_F64BE ? nxv_rb64(p)
                     : ((uint64_t)nxv_rl32(p + 4) << 32) | nxv_rl32(p);
        double v;
        memcpy(&v, &u, sizeof v);
        return clamp_unit(v);
    }
    case NXVIDEO_SAMPLE_ALAW:  return (float)alaw_to_s16(p[0]) / 32768.0f;
    case NXVIDEO_SAMPLE_MULAW: return (float)mulaw_to_s16(p[0]) / 32768.0f;
    case NXVIDEO_SAMPLE_NONE: break;
    }
    return 0.0f;
}

static nxvideo_error_t pcm_open(const nxvideo_stream_t *st, void **priv) {
    pcm_ctx_t *c;
    uint32_t bps;
    if (!st || !priv) return NXVIDEO_ERROR_INVALID;
    *priv = NULL;
    if (st->type != NXVIDEO_MEDIA_AUDIO || st->codec != NXVIDEO_CODEC_PCM) return NXVIDEO_ERROR_INVALID;
    bps = sample_bytes(st->sample_format);
    if (!bps) return NXVIDEO_ERROR_UNSUPPORTED;
    if (st->channels < 1 || st->channels > NXVIDEO_MAX_CHANNELS) return NXVIDEO_ERROR_UNSUPPORTED;
    if (st->sample_rate < 1 || st->sample_rate > NXVIDEO_MAX_SAMPLE_RATE) return NXVIDEO_ERROR_UNSUPPORTED;
    c = (pcm_ctx_t *)calloc(1, sizeof *c);
    if (!c) return NXVIDEO_ERROR_NO_MEMORY;
    c->fmt = st->sample_format;
    c->channels = st->channels;
    c->sample_rate = st->sample_rate;
    c->bytes_per_sample = bps;
    *priv = c;
    return NXVIDEO_SUCCESS;
}

static void pcm_close(void *priv) {
    pcm_ctx_t *c = (pcm_ctx_t *)priv;
    if (!c) return;
    free(c->buf);
    free(c);
}

static nxvideo_error_t pcm_send(void *priv, const nxvideo_packet_t *pkt) {
    pcm_ctx_t *c = (pcm_ctx_t *)priv;
    size_t frame_bytes, frames, n;
    if (!c || !pkt || (pkt->size && !pkt->data)) return NXVIDEO_ERROR_INVALID;
    if (c->draining) return NXVIDEO_ERROR_EOF;
    if (c->pending) return NXVIDEO_ERROR_AGAIN;
    if (pkt->size > NXVIDEO_MAX_PACKET_SIZE) return NXVIDEO_ERROR_LIMIT;
    frame_bytes = (size_t)c->bytes_per_sample * (size_t)c->channels;
    frames = pkt->size / frame_bytes;           /* a partial last frame is dropped */
    if (frames == 0) return NXVIDEO_SUCCESS;    /* nothing to hand out */
    n = frames * (size_t)c->channels;           /* <= NXVIDEO_MAX_PACKET_SIZE */
    if (n > c->buf_cap) {
        float *nb = (float *)malloc(n * sizeof *nb);
        if (!nb) return NXVIDEO_ERROR_NO_MEMORY;
        free(c->buf);
        c->buf = nb;
        c->buf_cap = n;
    }
    for (size_t i = 0; i < n; i++)
        c->buf[i] = convert_one(c->fmt, pkt->data + i * c->bytes_per_sample);
    c->frames = (int32_t)frames;
    c->pts_us = pkt->pts_us;
    c->pending = 1;
    return NXVIDEO_SUCCESS;
}

static nxvideo_error_t pcm_drain(void *priv) {
    pcm_ctx_t *c = (pcm_ctx_t *)priv;
    if (!c) return NXVIDEO_ERROR_INVALID;
    c->draining = 1;
    return NXVIDEO_SUCCESS;
}

static nxvideo_error_t pcm_receive(void *priv, nxvideo_audio_frame_t *out) {
    pcm_ctx_t *c = (pcm_ctx_t *)priv;
    if (!c || !out) return NXVIDEO_ERROR_INVALID;
    if (!c->pending) return c->draining ? NXVIDEO_ERROR_EOF : NXVIDEO_ERROR_AGAIN;
    out->samples = c->buf;
    out->frames = c->frames;
    out->channels = c->channels;
    out->sample_rate = c->sample_rate;
    out->pts_us = c->pts_us;
    c->pending = 0;
    return NXVIDEO_SUCCESS;
}

static void pcm_flush(void *priv) {
    pcm_ctx_t *c = (pcm_ctx_t *)priv;
    if (!c) return;
    c->pending = 0;
    c->draining = 0;
    c->frames = 0;
}

const nxvideo_codec_desc_t nxv_codec_pcm = {
    .id = NXVIDEO_CODEC_PCM,
    .name = "pcm",
    .type = NXVIDEO_MEDIA_AUDIO,
    .intra_only = 1,
    .open = pcm_open,
    .close = pcm_close,
    .send = pcm_send,
    .drain = pcm_drain,
    .receive_video = NULL,
    .receive_audio = pcm_receive,
    .flush = pcm_flush,
};
