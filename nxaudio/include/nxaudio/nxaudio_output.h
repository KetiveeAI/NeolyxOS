/*
 * NXAudio - output: where mixed audio goes
 *
 * An output is a queue of PCM in front of a device. The owner writes frames
 * into it (usually with nxaudio_output_pump(), which pulls from a mixer) and
 * the device plays them. NXAudio has no threads and reads no clock: every
 * call takes the caller's steady millisecond clock (nxsys_time() on
 * NeolyxOS), as NXVideo's player does.
 *
 * Backends:
 *   null     discards the audio but keeps time: the queue drains at the
 *            sample rate against the caller's clock.
 *   wavfile  the same timing, and writes what it was given to a 16-bit WAV
 *            file. For tests and debugging.
 *   neolyx   the NeolyxOS sound device. NOT AVAILABLE: the kernel has no
 *            call that takes PCM from an app yet
 *            (docs/kernel/proposals/audio-out.md). Opening it fails with
 *            NXAUDIO_ERROR_NOT_AVAILABLE.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXAUDIO_OUTPUT_H
#define NXAUDIO_OUTPUT_H

#include "nxaudio_mixer.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t    sample_rate;    /* 8000 .. NXAUDIO_MAX_SAMPLE_RATE */
    uint32_t    channels;       /* 1 or 2 */
    uint32_t    latency_ms;     /* size of the queue; 0 means 100; at most 2000 */
    const char *path;           /* wavfile: the file to write; ignored by the others */
} nxaudio_output_config_t;

/* A backend: four functions. Apps normally use the three built-in ones;
 * a port to another device implements this struct. */
typedef struct nxaudio_backend {
    const char *name;
    /* Open the device for interleaved float PCM. *state is the backend's
     * own data, passed to the other calls. */
    nxaudio_error_t (*open)(void **state, const nxaudio_output_config_t *config, uint64_t now_ms);
    /* Queue frames. Returns how many were taken (0 when the queue is full)
     * or a negative nxaudio_error_t. */
    int64_t (*write)(void *state, const float *pcm, size_t frames, uint64_t now_ms);
    /* Frames taken by write and not yet played. */
    int64_t (*queued_frames)(void *state, uint64_t now_ms);
    void (*close)(void *state);
} nxaudio_backend_t;

const nxaudio_backend_t *nxaudio_backend_null(void);
/* NULL when the library was built with -DNXAUDIO_NO_STDIO. */
const nxaudio_backend_t *nxaudio_backend_wavfile(void);
const nxaudio_backend_t *nxaudio_backend_neolyx(void);

typedef struct nxaudio_output nxaudio_output_t;

nxaudio_error_t nxaudio_output_open(nxaudio_output_t **out, const nxaudio_backend_t *backend,
                                    const nxaudio_output_config_t *config, uint64_t now_ms);
/* Writes the WAV header of a wavfile output and closes the device. */
void nxaudio_output_close(nxaudio_output_t *output);

uint32_t nxaudio_output_sample_rate(const nxaudio_output_t *output);
uint32_t nxaudio_output_channels(const nxaudio_output_t *output);

/* Frames accepted (possibly fewer than offered), or a negative error. */
int64_t nxaudio_output_write(nxaudio_output_t *output, const float *pcm, size_t frames, uint64_t now_ms);
int64_t nxaudio_output_queued_frames(nxaudio_output_t *output, uint64_t now_ms);
/* The same in milliseconds, at the time of the last write, pump or query. */
uint32_t nxaudio_output_queued_ms(nxaudio_output_t *output);
/* Total frames the device accepted since it was opened. */
uint64_t nxaudio_output_frames_written(const nxaudio_output_t *output);

/* Render from the mixer until the output's queue is full. Call it from the
 * app's loop, every 5 - 20 ms. The mixer must have the output's rate and
 * channel count. No allocation. */
nxaudio_error_t nxaudio_output_pump(nxaudio_output_t *output, nxaudio_mixer_t *mixer, uint64_t now_ms);

#ifdef __cplusplus
}
#endif

#endif /* NXAUDIO_OUTPUT_H */
