/*
 * NXAudio - shared types: error codes, sample formats, limits
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXAUDIO_TYPES_H
#define NXAUDIO_TYPES_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============ Version ============ */
#define NXAUDIO_VERSION_MAJOR   2
#define NXAUDIO_VERSION_MINOR   0
#define NXAUDIO_VERSION_PATCH   0
#define NXAUDIO_VERSION_STRING  "2.0.0"

/* ============ Error codes ============
 * 0 is success; every failure is negative. Values -1 .. -8 are those of
 * NXAudio 1.0. */
typedef enum {
    NXAUDIO_SUCCESS             = 0,
    NXAUDIO_ERROR_INIT          = -1,   /* nxaudio_init() was not called */
    NXAUDIO_ERROR_INVALID       = -2,   /* bad argument or handle */
    NXAUDIO_ERROR_NO_MEMORY     = -3,
    NXAUDIO_ERROR_NO_DEVICE     = -4,
    NXAUDIO_ERROR_IO            = -5,   /* the reader or a file failed */
    NXAUDIO_ERROR_FORMAT        = -6,   /* not a format NXAudio knows */
    NXAUDIO_ERROR_TIMEOUT       = -7,
    NXAUDIO_ERROR_BUSY          = -8,   /* a queue is full, or no free slot */
    NXAUDIO_ERROR_UNSUPPORTED   = -9,   /* recognised, but there is no decoder / no such feature */
    NXAUDIO_ERROR_NOT_AVAILABLE = -10,  /* the system cannot do this yet (sound output on NeolyxOS) */
    NXAUDIO_ERROR_CORRUPT       = -11,  /* damaged data: bad checksum, impossible value, truncated */
    NXAUDIO_ERROR_LIMIT         = -12,  /* the data needs more than an NXAUDIO_MAX_* limit */
    NXAUDIO_ERROR_STATE         = -13,  /* the call is not allowed now */
} nxaudio_error_t;

/* ============ Sample layouts (interleaved, native byte order) ============ */
typedef enum {
    NXAUDIO_FORMAT_S16,         /* int16_t */
    NXAUDIO_FORMAT_S24,         /* 3 bytes, little-endian, packed */
    NXAUDIO_FORMAT_S32,         /* int32_t */
    NXAUDIO_FORMAT_F32,         /* float, -1.0 .. 1.0 */
} nxaudio_format_t;

/* Common rates. Any rate from 1 to NXAUDIO_MAX_SAMPLE_RATE is accepted. */
typedef enum {
    NXAUDIO_RATE_44100  = 44100,
    NXAUDIO_RATE_48000  = 48000,
    NXAUDIO_RATE_96000  = 96000,
    NXAUDIO_RATE_192000 = 192000,
} nxaudio_rate_t;

/* ============ Limits ============
 * Audio files are hostile input. A file that needs more than a limit is
 * refused with NXAUDIO_ERROR_LIMIT before anything is allocated for it. */
#ifndef NXAUDIO_MAX_CHANNELS
#define NXAUDIO_MAX_CHANNELS        8
#endif
#ifndef NXAUDIO_MAX_SAMPLE_RATE
#define NXAUDIO_MAX_SAMPLE_RATE     768000
#endif
/* Whole-file load (nxaudio_load_*): the decoded size in frames * channels. */
#ifndef NXAUDIO_MAX_LOAD_SAMPLES
#define NXAUDIO_MAX_LOAD_SAMPLES    (64u * 1024u * 1024u)   /* 256 MiB of float */
#endif
/* Tags in front of the audio (ID3v2, FLAC metadata) that are skipped. */
#ifndef NXAUDIO_MAX_TAG_BYTES
#define NXAUDIO_MAX_TAG_BYTES       (64u * 1024u * 1024u)
#endif
/* Bytes searched for the first MP3 frame after the tags. */
#ifndef NXAUDIO_MAX_SYNC_SCAN
#define NXAUDIO_MAX_SYNC_SCAN       (256u * 1024u)
#endif

/* The text of an error code. Never NULL. */
const char *nxaudio_error_string(nxaudio_error_t error);

/* NXAUDIO_VERSION_STRING of the library that was linked. */
const char *nxaudio_version(void);

#ifdef __cplusplus
}
#endif

#endif /* NXAUDIO_TYPES_H */
