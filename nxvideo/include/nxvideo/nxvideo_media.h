/*
 * NXVideo - demuxers and decoders (the explicit pipeline)
 *
 *   reader -> demuxer -> packets -> decoder -> frames / audio
 *
 * A player, a browser media element or an editor that wants every frame
 * drives these calls itself. nxvideo.h adds the timed player on top.
 * Nothing here keeps hidden global state: any number of demuxers and
 * decoders can be open at once. Nothing is thread-safe; NeolyxOS programs
 * are single-threaded.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXVIDEO_MEDIA_H
#define NXVIDEO_MEDIA_H

#include "nxvideo_types.h"
#include "nxvideo_io.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ===========================================================================
 * Demuxer
 * =========================================================================*/

typedef struct nxvideo_demuxer *nxvideo_demuxer_t;

/* Probe the container, read its headers and build the sample index.
 * The demuxer copies *reader and calls its close() from
 * nxvideo_demuxer_close(); when open fails the reader is left open and
 * still belongs to the caller.
 * NXVIDEO_ERROR_FORMAT (unknown container or broken structure),
 * NXVIDEO_ERROR_IO, NXVIDEO_ERROR_LIMIT, NXVIDEO_ERROR_NO_MEMORY. */
nxvideo_error_t nxvideo_demuxer_open(const nxvideo_reader_t *reader, nxvideo_demuxer_t *out);
void nxvideo_demuxer_close(nxvideo_demuxer_t demuxer);

/* "mp4" or "avi" */
const char *nxvideo_demuxer_container(nxvideo_demuxer_t demuxer);
int nxvideo_demuxer_stream_count(nxvideo_demuxer_t demuxer);
/* NULL when index is out of range. Valid until the demuxer is closed. */
const nxvideo_stream_t *nxvideo_demuxer_stream(nxvideo_demuxer_t demuxer, int index);
/* The longest stream, in microseconds. */
int64_t nxvideo_demuxer_duration(nxvideo_demuxer_t demuxer);
/* Size of the source in bytes, -1 when the reader does not know. */
int64_t nxvideo_demuxer_size(nxvideo_demuxer_t demuxer);
/* First video / audio stream, or -1. */
int nxvideo_demuxer_find_stream(nxvideo_demuxer_t demuxer, nxvideo_media_type_t type);

/* The next packet of all streams in decode-time order.
 * NXVIDEO_ERROR_EOF when every stream is at its end. */
nxvideo_error_t nxvideo_demuxer_read(nxvideo_demuxer_t demuxer, nxvideo_packet_t *pkt);

/* The next packet of one stream. Each stream has its own position, so a
 * player can pull video and audio at different speeds without queues. */
nxvideo_error_t nxvideo_demuxer_read_stream(nxvideo_demuxer_t demuxer, int stream_index, nxvideo_packet_t *pkt);

/* Move every stream so that decoding can restart cleanly at or before
 * time_us: the video stream goes to the last keyframe whose presentation
 * time is <= time_us (the first keyframe when there is none), the other
 * streams to the sample that contains that keyframe's time. *actual_us
 * (may be NULL) receives the keyframe's presentation time. */
nxvideo_error_t nxvideo_demuxer_seek(nxvideo_demuxer_t demuxer, int64_t time_us, int64_t *actual_us);

/* ===========================================================================
 * Codec registry
 * =========================================================================*/

/* One decoder implementation. To add a codec: fill one of these in a new
 * file under src/codecs and list it in src/core/decoder.c. */
typedef struct nxvideo_codec_desc {
    nxvideo_codec_t         id;
    const char             *name;
    nxvideo_media_type_t    type;
    /* 1: every packet decodes on its own, so late packets may be skipped */
    int                     intra_only;

    nxvideo_error_t (*open)(const nxvideo_stream_t *stream, void **priv);
    void            (*close)(void *priv);
    /* Take one packet. AGAIN: output must be received first. */
    nxvideo_error_t (*send)(void *priv, const nxvideo_packet_t *pkt);
    /* No more packets will come: make held-back frames receivable. */
    nxvideo_error_t (*drain)(void *priv);
    /* SUCCESS with a new reference in *out; AGAIN: send more; EOF after a
     * drain. NULL in audio codecs. */
    nxvideo_error_t (*receive_video)(void *priv, nxvideo_frame_info_t *out);
    /* The same for audio. NULL in video codecs. */
    nxvideo_error_t (*receive_audio)(void *priv, nxvideo_audio_frame_t *out);
    /* Forget everything in flight (after a seek). */
    void            (*flush)(void *priv);
} nxvideo_codec_desc_t;

int nxvideo_codec_count(void);
const nxvideo_codec_desc_t *nxvideo_codec_at(int index);
/* NULL when the engine has no decoder for this codec. */
const nxvideo_codec_desc_t *nxvideo_codec_find(nxvideo_codec_t id);
/* A readable name for any codec number, decodable or not ("H.264", ...). */
const char *nxvideo_codec_name(nxvideo_codec_t id);

/* ===========================================================================
 * Decoder
 * =========================================================================*/

typedef struct nxvideo_decoder *nxvideo_decoder_t;

/* Decoder settings. Kept from NXVideo 1.0; decoding is software and
 * single-threaded, so the fields are accepted and have no effect. */
typedef struct {
    int                     preferred_hw;       /* ignored: software only */
    int                     threads;            /* ignored: NeolyxOS has no threads */
    int                     low_latency;        /* ignored */
    nxvideo_pixel_format_t  output_format;      /* ignored: decoders output their native format */
} nxvideo_decoder_config_t;

/* A decoder for one stream of a demuxer (copies the stream's setup data).
 * NXVIDEO_ERROR_UNSUPPORTED when there is no decoder for stream->codec;
 * stream->codec_name says which codec that was. */
nxvideo_error_t nxvideo_decoder_open(const nxvideo_stream_t *stream, nxvideo_decoder_t *out);

/* A decoder from a codec number alone, for data that carries its own
 * headers (JPEG pictures, H.264 with start codes). NULL when the codec is
 * not decodable or needs a stream description (raw video, PCM). */
nxvideo_decoder_t nxvideo_decoder_create(nxvideo_codec_t codec, const nxvideo_decoder_config_t *config);
void nxvideo_decoder_destroy(nxvideo_decoder_t decoder);

/* Feed one packet, then call receive until it returns AGAIN. */
nxvideo_error_t nxvideo_decoder_send_packet(nxvideo_decoder_t decoder, const nxvideo_packet_t *pkt);
/* The 1.0 form: pts in seconds. */
nxvideo_error_t nxvideo_decoder_send(nxvideo_decoder_t decoder, const uint8_t *data, size_t size, double pts);
/* End of stream: after this, receive returns the frames the decoder held
 * back for reordering and then NXVIDEO_ERROR_EOF. */
nxvideo_error_t nxvideo_decoder_drain(nxvideo_decoder_t decoder);
/* One decoded picture; free it with nxvideo_frame_free(). */
nxvideo_error_t nxvideo_decoder_receive(nxvideo_decoder_t decoder, nxvideo_frame_info_t *frame);
nxvideo_error_t nxvideo_decoder_receive_audio(nxvideo_decoder_t decoder, nxvideo_audio_frame_t *audio);
/* Drop everything in flight, for use after a seek. (In 1.0 this call was
 * declared and never defined.) */
nxvideo_error_t nxvideo_decoder_flush(nxvideo_decoder_t decoder);
const nxvideo_codec_desc_t *nxvideo_decoder_codec(nxvideo_decoder_t decoder);

#ifdef __cplusplus
}
#endif

#endif /* NXVIDEO_MEDIA_H */
