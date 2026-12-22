/*
 * NXVideo - codec registry and the generic decoder object
 *
 * The registry is a fixed list of codec descriptors (one per file under
 * src/codecs). A decoder is a descriptor, its private state and a private
 * copy of the stream description it was opened for (with its own copy of
 * the extradata, so the demuxer may be closed first).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "../nxv_internal.h"

static const nxvideo_codec_desc_t *const g_codecs[] = {
#ifdef NXVIDEO_HAVE_H264
    &nxv_codec_h264,
#endif
    &nxv_codec_mjpeg,
    &nxv_codec_rawvideo,
    &nxv_codec_pcm,
};

#define NXV_CODEC_COUNT ((int)(sizeof g_codecs / sizeof g_codecs[0]))

int nxvideo_codec_count(void) { return NXV_CODEC_COUNT; }

const nxvideo_codec_desc_t *nxvideo_codec_at(int index) {
    if (index < 0 || index >= NXV_CODEC_COUNT) return NULL;
    return g_codecs[index];
}

const nxvideo_codec_desc_t *nxvideo_codec_find(nxvideo_codec_t id) {
    for (int i = 0; i < NXV_CODEC_COUNT; i++)
        if (g_codecs[i]->id == id) return g_codecs[i];
    return NULL;
}

struct nxvideo_decoder {
    const nxvideo_codec_desc_t *codec;
    void                       *priv;
    nxvideo_stream_t            stream;     /* private copy; extradata points at the copy below */
    uint8_t                    *extradata;
};

nxvideo_error_t nxvideo_decoder_open(const nxvideo_stream_t *stream, nxvideo_decoder_t *out) {
    const nxvideo_codec_desc_t *c;
    struct nxvideo_decoder *d;
    nxvideo_error_t rc;

    if (!out) return NXVIDEO_ERROR_INVALID;
    *out = NULL;
    if (!stream) return NXVIDEO_ERROR_INVALID;
    if (stream->extradata_size && !stream->extradata) return NXVIDEO_ERROR_INVALID;
    if (stream->extradata_size > NXVIDEO_MAX_EXTRADATA) return NXVIDEO_ERROR_LIMIT;
    c = nxvideo_codec_find(stream->codec);
    if (!c) return NXVIDEO_ERROR_UNSUPPORTED;
    if (stream->type != c->type) return NXVIDEO_ERROR_INVALID;
    if (!c->open || !c->close || !c->send || !c->drain || !c->flush) return NXVIDEO_ERROR_INIT;
    if (c->type == NXVIDEO_MEDIA_VIDEO ? !c->receive_video : !c->receive_audio) return NXVIDEO_ERROR_INIT;

    d = (struct nxvideo_decoder *)calloc(1, sizeof *d);
    if (!d) return NXVIDEO_ERROR_NO_MEMORY;
    d->codec = c;
    d->stream = *stream;
    d->stream.codec_name[sizeof d->stream.codec_name - 1] = 0;
    d->stream.extradata = NULL;
    d->stream.extradata_size = 0;
    if (stream->extradata_size) {
        d->extradata = (uint8_t *)malloc(stream->extradata_size);
        if (!d->extradata) { free(d); return NXVIDEO_ERROR_NO_MEMORY; }
        memcpy(d->extradata, stream->extradata, stream->extradata_size);
        d->stream.extradata = d->extradata;
        d->stream.extradata_size = stream->extradata_size;
    }
    rc = c->open(&d->stream, &d->priv);
    if (rc != NXVIDEO_SUCCESS) {
        free(d->extradata);
        free(d);
        return rc;
    }
    *out = d;
    return NXVIDEO_SUCCESS;
}

nxvideo_decoder_t nxvideo_decoder_create(nxvideo_codec_t codec, const nxvideo_decoder_config_t *config) {
    nxvideo_stream_t st;
    nxvideo_decoder_t d = NULL;
    (void)config;   /* every field is documented as ignored */
    /* Only codecs whose packets describe themselves can do without a
     * stream description. */
    if (codec != NXVIDEO_CODEC_MJPEG
#ifdef NXVIDEO_HAVE_H264
        && codec != NXVIDEO_CODEC_H264      /* Annex B: parameter sets travel in the stream */
#endif
        ) return NULL;
    memset(&st, 0, sizeof st);
    st.type = NXVIDEO_MEDIA_VIDEO;
    st.codec = codec;
    st.frame_rate.den = 1;
    nxv_copy_name(st.codec_name, sizeof st.codec_name, nxvideo_codec_name(codec));
    if (nxvideo_decoder_open(&st, &d) != NXVIDEO_SUCCESS) return NULL;
    return d;
}

void nxvideo_decoder_destroy(nxvideo_decoder_t decoder) {
    if (!decoder) return;
    decoder->codec->close(decoder->priv);
    free(decoder->extradata);
    free(decoder);
}

nxvideo_error_t nxvideo_decoder_send_packet(nxvideo_decoder_t decoder, const nxvideo_packet_t *pkt) {
    if (!decoder || !pkt) return NXVIDEO_ERROR_INVALID;
    if (pkt->size && !pkt->data) return NXVIDEO_ERROR_INVALID;
    if (pkt->size > NXVIDEO_MAX_PACKET_SIZE) return NXVIDEO_ERROR_LIMIT;
    return decoder->codec->send(decoder->priv, pkt);
}

nxvideo_error_t nxvideo_decoder_send(nxvideo_decoder_t decoder, const uint8_t *data, size_t size, double pts) {
    nxvideo_packet_t pkt;
    double us = pts * 1000000.0;
    if (!decoder) return NXVIDEO_ERROR_INVALID;
    memset(&pkt, 0, sizeof pkt);
    pkt.data = (uint8_t *)(uintptr_t)data;     /* codecs never write into packets */
    pkt.size = size;
    pkt.keyframe = 1;
    /* NaN fails both comparisons and becomes 0; huge values saturate. */
    if (us > 9.0e18) pkt.pts_us = INT64_C(9000000000000000000);
    else if (us < -9.0e18) pkt.pts_us = -INT64_C(9000000000000000000);
    else if (us == us) pkt.pts_us = (int64_t)us;
    pkt.dts_us = pkt.pts_us;
    pkt.pos = -1;
    return nxvideo_decoder_send_packet(decoder, &pkt);
}

nxvideo_error_t nxvideo_decoder_drain(nxvideo_decoder_t decoder) {
    if (!decoder) return NXVIDEO_ERROR_INVALID;
    return decoder->codec->drain(decoder->priv);
}

nxvideo_error_t nxvideo_decoder_receive(nxvideo_decoder_t decoder, nxvideo_frame_info_t *frame) {
    if (frame) memset(frame, 0, sizeof *frame);
    if (!decoder || !frame) return NXVIDEO_ERROR_INVALID;
    if (decoder->codec->type != NXVIDEO_MEDIA_VIDEO) return NXVIDEO_ERROR_INVALID;
    return decoder->codec->receive_video(decoder->priv, frame);
}

nxvideo_error_t nxvideo_decoder_receive_audio(nxvideo_decoder_t decoder, nxvideo_audio_frame_t *audio) {
    if (audio) memset(audio, 0, sizeof *audio);
    if (!decoder || !audio) return NXVIDEO_ERROR_INVALID;
    if (decoder->codec->type != NXVIDEO_MEDIA_AUDIO) return NXVIDEO_ERROR_INVALID;
    return decoder->codec->receive_audio(decoder->priv, audio);
}

nxvideo_error_t nxvideo_decoder_flush(nxvideo_decoder_t decoder) {
    if (!decoder) return NXVIDEO_ERROR_INVALID;
    decoder->codec->flush(decoder->priv);
    return NXVIDEO_SUCCESS;
}

const nxvideo_codec_desc_t *nxvideo_decoder_codec(nxvideo_decoder_t decoder) {
    return decoder ? decoder->codec : NULL;
}
