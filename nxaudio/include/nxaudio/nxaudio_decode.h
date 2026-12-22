/*
 * NXAudio - decoders: audio file to PCM
 *
 * One front end for every format. nxaudio_decoder_open() looks at the first
 * bytes, picks the decoder, and from then on the caller pulls interleaved
 * float frames. A decoder never returns samples it did not decode: a format
 * without a decoder fails at open with NXAUDIO_ERROR_UNSUPPORTED, and
 * damaged data fails with NXAUDIO_ERROR_CORRUPT.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXAUDIO_DECODE_H
#define NXAUDIO_DECODE_H

#include "nxaudio_io.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NXAUDIO_CODEC_NONE = 0,
    NXAUDIO_CODEC_WAV,          /* RIFF/WAVE: PCM 8/16/24/32 bit, float 32/64 bit */
    NXAUDIO_CODEC_AIFF,         /* AIFF and AIFF-C: PCM 8/16/24/32 bit, float 32/64 bit */
    NXAUDIO_CODEC_FLAC,         /* native FLAC */
    NXAUDIO_CODEC_MP3,          /* MPEG-1/2/2.5 Layer III */
    NXAUDIO_CODEC_VORBIS,       /* recognised only: no decoder */
} nxaudio_codec_t;

typedef struct {
    nxaudio_codec_t codec;
    uint32_t        sample_rate;        /* Hz */
    uint32_t        channels;           /* 1 .. NXAUDIO_MAX_CHANNELS */
    uint32_t        bits_per_sample;    /* of the stored samples; 0 for MP3 */
    uint32_t        is_float;           /* the file stores floating point (WAV, AIFF-C) */
    uint32_t        lossless;           /* 1: nxaudio_decoder_read_s32() gives the stored integers */
    uint32_t        seekable;           /* nxaudio_decoder_seek() can work */
    uint64_t        total_frames;       /* 0 when the length is not known */
    uint32_t        bitrate;            /* MP3: bits per second of the first frame; else 0 */
} nxaudio_stream_info_t;

typedef struct nxaudio_decoder nxaudio_decoder_t;

/* Open a decoder on a reader. The reader struct is copied and belongs to the
 * decoder from this call on, also when the call fails: reader->close is
 * called by nxaudio_decoder_close() or before a failed open returns.
 *   NXAUDIO_ERROR_FORMAT       the bytes are no known audio format
 *   NXAUDIO_ERROR_UNSUPPORTED  a known format without a decoder (Ogg Vorbis,
 *                              MPEG Layer I/II, compressed WAV, ...)
 *   NXAUDIO_ERROR_CORRUPT      a known format with a damaged header
 *   NXAUDIO_ERROR_LIMIT        more channels or a higher rate than the limits */
nxaudio_error_t nxaudio_decoder_open(nxaudio_decoder_t **out, const nxaudio_reader_t *reader);

/* The same on a file (not with -DNXAUDIO_NO_STDIO) and on a buffer that the
 * caller keeps alive and unchanged until the decoder is closed. */
nxaudio_error_t nxaudio_decoder_open_file(nxaudio_decoder_t **out, const char *path);
nxaudio_error_t nxaudio_decoder_open_memory(nxaudio_decoder_t **out, const void *data, size_t size);

nxaudio_error_t nxaudio_decoder_info(const nxaudio_decoder_t *dec, nxaudio_stream_info_t *info);

/* Decode up to `frames` frames into out (frames * channels floats,
 * interleaved, nominally -1.0 .. 1.0). Returns the number of frames written:
 * fewer than asked only at the end or before an error; 0 at the end of the
 * stream; a negative nxaudio_error_t when nothing could be decoded.
 *
 * FLAC: every frame's CRC-16 is checked before its samples are returned, and
 * when the stream was decoded from its first to its last sample the MD5 of
 * STREAMINFO is checked: a mismatch makes the call that reaches the end
 * return NXAUDIO_ERROR_CORRUPT instead of 0. FLAC errors are final.
 * MP3: a damaged frame ends the call with NXAUDIO_ERROR_CORRUPT (after the
 * frames before it were returned); the next call continues after it. */
int64_t nxaudio_decoder_read(nxaudio_decoder_t *dec, float *out, size_t frames);

/* Lossless sources (info.lossless) only: the stored integers, sign-extended
 * to int32_t, at the file's bit depth (a 16-bit file gives -32768 .. 32767).
 * NXAUDIO_ERROR_UNSUPPORTED for MP3 and for float files. Do not mix with
 * nxaudio_decoder_read() on one decoder between seeks. */
int64_t nxaudio_decoder_read_s32(nxaudio_decoder_t *dec, int32_t *out, size_t frames);

/* Continue at this frame (0 = the first). Exact. A position at or past the
 * end is allowed: the next read returns 0. NXAUDIO_ERROR_UNSUPPORTED when
 * the reader cannot seek. */
nxaudio_error_t nxaudio_decoder_seek(nxaudio_decoder_t *dec, uint64_t frame);

/* The frame the next read starts at. */
uint64_t nxaudio_decoder_tell(const nxaudio_decoder_t *dec);

/* FLAC: 1 after the whole stream was decoded in one pass from its first to
 * its last sample and matched its MD5, -1 after a mismatch, 0 when not (yet)
 * checked (no MD5 stored, or no such pass has finished). A result of 1 is
 * kept when the decoder seeks afterwards. Other codecs: 0. */
int nxaudio_decoder_verified(const nxaudio_decoder_t *dec);

/* Closes the reader too. NULL is allowed. */
void nxaudio_decoder_close(nxaudio_decoder_t *dec);

/* ============ Whole-file load ============ */
typedef struct {
    float       *samples;       /* frames * channels, interleaved; free with nxaudio_pcm_free() */
    uint64_t     frames;
    uint32_t     sample_rate;
    uint32_t     channels;
    nxaudio_codec_t codec;
} nxaudio_pcm_t;

/* Decode a whole stream into memory. Fails (and returns nothing) when any
 * part of the stream fails to decode, or when frames * channels is more
 * than NXAUDIO_MAX_LOAD_SAMPLES (NXAUDIO_ERROR_LIMIT). */
nxaudio_error_t nxaudio_load(const nxaudio_reader_t *reader, nxaudio_pcm_t *pcm);
nxaudio_error_t nxaudio_load_file(const char *path, nxaudio_pcm_t *pcm);
nxaudio_error_t nxaudio_load_memory(const void *data, size_t size, nxaudio_pcm_t *pcm);
void nxaudio_pcm_free(nxaudio_pcm_t *pcm);

/* ============ MP3, one frame at a time ============
 * For callers that already have MP3 frames, such as a demuxer that takes an
 * MP3 track out of an AVI or MP4 file. The decoder keeps the bit reservoir
 * and the filter state between calls, so frames must be given in order. */
typedef struct nxaudio_mp3 nxaudio_mp3_t;

#define NXAUDIO_MP3_MAX_FRAME_SAMPLES   1152    /* per channel */
#define NXAUDIO_MP3_MAX_FRAME_BYTES     1441    /* largest Layer III frame: MPEG-1, 320 kbit/s, 32 kHz, padded */

typedef struct {
    uint32_t sample_rate;
    uint32_t channels;          /* 1 or 2 */
    uint32_t samples;           /* per channel in this frame: 1152 or 576 */
    uint32_t frame_bytes;       /* size of the frame including its header */
    uint32_t bitrate;           /* bits per second */
    uint32_t version;           /* 1: MPEG-1, 2: MPEG-2, 25: MPEG-2.5 */
} nxaudio_mp3_frame_info_t;

nxaudio_error_t nxaudio_mp3_create(nxaudio_mp3_t **out);
void nxaudio_mp3_destroy(nxaudio_mp3_t *mp3);

/* Forget the bit reservoir and the filter state (after a seek). */
void nxaudio_mp3_reset(nxaudio_mp3_t *mp3);

/* Read the 4-byte header at data. NXAUDIO_ERROR_FORMAT when it is no MPEG
 * audio header, NXAUDIO_ERROR_UNSUPPORTED for Layer I/II and free-format
 * streams. Nothing is decoded. */
nxaudio_error_t nxaudio_mp3_parse_header(const uint8_t *data, size_t size, nxaudio_mp3_frame_info_t *info);

/* Decode the frame that starts at data[0] (size >= info.frame_bytes).
 * pcm receives info->samples * info->channels interleaved floats and must
 * have room for NXAUDIO_MP3_MAX_FRAME_SAMPLES * 2.
 * Returns the number of samples per channel written, or
 *   0                          the frame is valid but its audio depends on
 *                              earlier frames the decoder has not seen (the
 *                              first frames after a reset): nothing written
 *   NXAUDIO_ERROR_FORMAT       no frame header at data
 *   NXAUDIO_ERROR_UNSUPPORTED  Layer I/II, free format
 *   NXAUDIO_ERROR_CORRUPT      truncated frame or impossible values: nothing
 *                              written; the decoder state is reset */
int nxaudio_mp3_decode_frame(nxaudio_mp3_t *mp3, const uint8_t *data, size_t size,
                             float *pcm, nxaudio_mp3_frame_info_t *info);

#ifdef __cplusplus
}
#endif

#endif /* NXAUDIO_DECODE_H */
