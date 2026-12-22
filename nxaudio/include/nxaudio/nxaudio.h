/*
 * NXAudio - the NeolyxOS audio library
 *
 * Umbrella header. It includes the layers below and declares the handle API
 * of NXAudio 1.0 (contexts, buffers, objects, streams), now implemented on
 * top of them:
 *
 *   nxaudio_types.h    error codes, formats, limits
 *   nxaudio_io.h       readers (file, memory, callbacks)
 *   nxaudio_decode.h   decoders: WAV, AIFF, FLAC, MP3
 *   nxaudio_mixer.h    mixer, resampler, limiter
 *   nxaudio_output.h   output backends (null, wavfile, neolyx)
 *
 * Sound output on NeolyxOS itself is not available yet: the kernel has no
 * PCM path for apps (docs/kernel/proposals/audio-out.md). A context mixes
 * and can be rendered or written to a WAV file; opening the system device
 * fails with NXAUDIO_ERROR_NOT_AVAILABLE.
 *
 * No threads. A context with an output is driven by the app:
 * nxaudio_context_update(ctx, nxsys_time()) from its loop.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXAUDIO_H
#define NXAUDIO_H

#include "nxaudio_types.h"
#include "nxaudio_io.h"
#include "nxaudio_decode.h"
#include "nxaudio_mixer.h"
#include "nxaudio_output.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============ Handle types ============ */
typedef int32_t nxaudio_context_t;
typedef int32_t nxaudio_device_t;
typedef int32_t nxaudio_object_t;
typedef int32_t nxaudio_stream_t;
typedef int32_t nxaudio_buffer_t;

#define NXAUDIO_INVALID_HANDLE (-1)

/* Table sizes of the handle API. */
#define NXAUDIO_MAX_CONTEXTS    16
#define NXAUDIO_MAX_BUFFERS     256
#define NXAUDIO_MAX_OBJECTS     512
#define NXAUDIO_MAX_STREAMS     64

/* ============ Distance models (objects with spatial = 1) ============
 * d is the distance to the listener, kept within min_distance ..
 * max_distance; r is the object's rolloff. */
typedef enum {
    NXAUDIO_DISTANCE_INVERSE,       /* min / (min + r * (d - min)) */
    NXAUDIO_DISTANCE_LINEAR,        /* 1 - r * (d - min) / (max - min), not below 0 */
    NXAUDIO_DISTANCE_EXPONENTIAL,   /* (d / min) ^ -r */
    NXAUDIO_DISTANCE_NONE,          /* 1 */
} nxaudio_distance_model_t;

typedef struct {
    float x, y, z;
} nxaudio_vec3_t;

/* Orientation. (0, 0, 0, 1) looks along -z with +x to the right and +y up. */
typedef struct {
    float x, y, z, w;
} nxaudio_quat_t;

typedef struct {
    nxaudio_vec3_t position;
    nxaudio_vec3_t velocity;        /* units per second, for the Doppler shift */
    nxaudio_quat_t orientation;
    float          gain;            /* multiplies every object's gain */
} nxaudio_listener_t;

/* What "spatial" means here: the object's level follows its distance and
 * its left/right position follows its direction (a pan), with a Doppler
 * pitch shift from the two velocities. There is no HRTF, no reverb and no
 * occlusion: the 1.0 fields and functions for those were removed. */
typedef struct {
    nxaudio_vec3_t position;
    nxaudio_vec3_t velocity;
    float          gain;            /* 0 or more */
    float          pitch;           /* playback speed; 0 means 1.0 */
    float          min_distance;    /* full level up to here; 0 means 1.0 */
    float          max_distance;    /* no further change beyond; 0 means 100.0 */
    float          rolloff;         /* 0 means 1.0 */
    uint8_t        looping;
    uint8_t        spatial;         /* 0: play as recorded; 1: distance, pan and Doppler */
    uint8_t        reserved[2];     /* must be 0 (were reverb, occlusion) */
} nxaudio_object_config_t;

typedef struct {
    char            name[128];
    char            id[64];         /* "neolyx", "null", "wavfile" */
    uint32_t        channels;
    uint32_t        sample_rate;
    nxaudio_format_t format;
    uint8_t         is_default;     /* the system's output device */
    uint8_t         is_output;
    uint8_t         available;      /* 0: opening it fails with NXAUDIO_ERROR_NOT_AVAILABLE */
    uint8_t         reserved;
} nxaudio_device_info_t;

typedef struct {
    uint32_t        sample_rate;    /* mixer rate; 0 means 48000 */
    uint32_t        buffer_size;    /* output queue in frames; 0 means 100 ms */
    uint32_t        max_objects;    /* voices of the mixer (objects + streams), up to 256; 0 means 64 */
    nxaudio_distance_model_t distance_model;
    float           doppler_factor; /* 0 turns the Doppler shift off */
    float           speed_of_sound; /* units per second; 0 means 343.3 */
} nxaudio_context_config_t;

/* ============ System ============ */

/* Must be called before the handle API below. Calling it twice is fine. */
nxaudio_error_t nxaudio_init(void);
/* Destroys every context, buffer, object and stream. */
void nxaudio_shutdown(void);

/* ============ Devices ============ */
int nxaudio_device_count(void);
nxaudio_error_t nxaudio_device_info(int index, nxaudio_device_info_t *info);
/* The system's output device, or NXAUDIO_INVALID_HANDLE while there is none
 * that works (always, until the kernel audio path exists). */
nxaudio_device_t nxaudio_device_default_output(void);
/* The device with this id ("null", "wavfile", "neolyx"), or
 * NXAUDIO_INVALID_HANDLE. */
nxaudio_device_t nxaudio_device_find(const char *id);

/* ============ Contexts ============
 * A context is a mixer (stereo, at config.sample_rate) plus, optionally, an
 * output device. */
nxaudio_context_t nxaudio_context_create(void);
nxaudio_context_t nxaudio_context_create_ex(const nxaudio_context_config_t *config);
void nxaudio_context_destroy(nxaudio_context_t ctx);

nxaudio_error_t nxaudio_context_set_listener(nxaudio_context_t ctx, const nxaudio_listener_t *listener);
nxaudio_error_t nxaudio_context_get_listener(nxaudio_context_t ctx, nxaudio_listener_t *listener);
nxaudio_error_t nxaudio_context_set_gain(nxaudio_context_t ctx, float gain);

/* A suspended context does not advance: update does nothing and render is
 * refused with NXAUDIO_ERROR_STATE. */
nxaudio_error_t nxaudio_context_suspend(nxaudio_context_t ctx);
nxaudio_error_t nxaudio_context_resume(nxaudio_context_t ctx);

/* Attach an output device. path is the file for the "wavfile" device and
 * ignored otherwise. NXAUDIO_ERROR_NOT_AVAILABLE for the "neolyx" device. */
nxaudio_error_t nxaudio_context_open_output(nxaudio_context_t ctx, nxaudio_device_t device,
                                            const char *path, uint64_t now_ms);
nxaudio_error_t nxaudio_context_close_output(nxaudio_context_t ctx);
/* Feed the output from the mixer. Call it from the app's loop with a steady
 * millisecond clock. NXAUDIO_ERROR_STATE without an output. */
nxaudio_error_t nxaudio_context_update(nxaudio_context_t ctx, uint64_t now_ms);
/* Without an output: take the mix directly (frames * 2 floats). */
nxaudio_error_t nxaudio_context_render(nxaudio_context_t ctx, float *out, size_t frames);
/* The context's mixer, for voices the handle API has no call for (decoder
 * voices, the NXVideo sink). NULL for a bad handle. */
nxaudio_mixer_t *nxaudio_context_mixer(nxaudio_context_t ctx);
/* Milliseconds of audio queued in the output; 0 without one. */
uint32_t nxaudio_context_output_queued_ms(nxaudio_context_t ctx);

/* ============ Buffers (sounds held in memory) ============ */

/* Decode a whole file (WAV, AIFF, FLAC, MP3). NXAUDIO_INVALID_HANDLE when
 * it cannot be read or decoded; nothing is created from a file that fails
 * part way. */
nxaudio_buffer_t nxaudio_buffer_create(const char *filepath);
/* The same from an encoded file held in memory. */
nxaudio_buffer_t nxaudio_buffer_create_encoded(const void *data, size_t size);
/* Raw interleaved PCM; size is in bytes. The data is copied. */
nxaudio_buffer_t nxaudio_buffer_create_mem(const void *data, size_t size, nxaudio_format_t format,
                                           uint32_t sample_rate, uint32_t channels);
/* The memory is released when the last object that plays it is destroyed. */
void nxaudio_buffer_destroy(nxaudio_buffer_t buffer);
/* Seconds; 0 for a bad handle. */
float nxaudio_buffer_duration(nxaudio_buffer_t buffer);

/* ============ Objects (a buffer being played) ============ */

/* config may be NULL (gain 1, pitch 1, not spatial). When all object slots
 * are taken, objects that played to their end are reused. */
nxaudio_object_t nxaudio_object_create(nxaudio_context_t ctx, nxaudio_buffer_t buffer,
                                       const nxaudio_object_config_t *config);
void nxaudio_object_destroy(nxaudio_object_t obj);
nxaudio_error_t nxaudio_object_play(nxaudio_object_t obj);
nxaudio_error_t nxaudio_object_pause(nxaudio_object_t obj);
nxaudio_error_t nxaudio_object_stop(nxaudio_object_t obj);
nxaudio_error_t nxaudio_object_update(nxaudio_object_t obj, const nxaudio_object_config_t *config);
nxaudio_error_t nxaudio_object_set_position(nxaudio_object_t obj, float x, float y, float z);
nxaudio_error_t nxaudio_object_set_gain(nxaudio_object_t obj, float gain);
int nxaudio_object_is_playing(nxaudio_object_t obj);

/* ============ Streams (PCM pushed by the app) ============ */

/* A queue of half a second in the context's mixer; it plays as soon as it
 * has data. */
nxaudio_stream_t nxaudio_stream_create(nxaudio_context_t ctx, uint32_t sample_rate, uint32_t channels,
                                       nxaudio_format_t format);
/* Append frames in the stream's format. All or nothing:
 * NXAUDIO_ERROR_BUSY when the queue has less room than `frames`
 * (see nxaudio_stream_space). */
nxaudio_error_t nxaudio_stream_write(nxaudio_stream_t stream, const void *data, size_t frames);
/* Frames that can be written now. */
uint32_t nxaudio_stream_space(nxaudio_stream_t stream);
/* Frames written and not yet played by the mixer. */
uint32_t nxaudio_stream_pending(nxaudio_stream_t stream);
void nxaudio_stream_destroy(nxaudio_stream_t stream);

#ifdef __cplusplus
}
#endif

#endif /* NXAUDIO_H */
