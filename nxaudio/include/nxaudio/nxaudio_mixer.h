/*
 * NXAudio - mixer: voices, resampling to one output rate, gain, pan, limiter
 *
 * Pull model, single-threaded. The owner calls nxaudio_mixer_render() and
 * gets the mix of every playing voice at the mixer's rate. The render call
 * never allocates: all memory is taken when the mixer and its voices are
 * created.
 *
 * A voice is one sound source:
 *   - a decoder (a file being streamed),
 *   - PCM in memory (a loaded sound; the mixer borrows it), or
 *   - a queue that a client fills with PCM (NXVideo's audio, a game's
 *     generated sound).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXAUDIO_MIXER_H
#define NXAUDIO_MIXER_H

#include "nxaudio_decode.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nxaudio_mixer nxaudio_mixer_t;

/* A voice handle: 0 or more. Negative values are nxaudio_error_t. A handle
 * of a removed voice is refused (NXAUDIO_ERROR_INVALID), also after its
 * slot was given to a new voice. */
typedef int32_t nxaudio_voice_t;

typedef struct {
    uint32_t sample_rate;       /* output rate; 0 means 48000 */
    uint32_t channels;          /* output channels: 1 or 2; 0 means 2 */
    uint32_t max_voices;        /* 1 .. 256; 0 means 32 */
} nxaudio_mixer_config_t;

typedef enum {
    NXAUDIO_VOICE_STOPPED = 0,  /* not playing; position at the start, or at the end after playing through */
    NXAUDIO_VOICE_PLAYING = 1,
    NXAUDIO_VOICE_PAUSED  = 2,  /* not playing; position kept */
} nxaudio_voice_state_t;

/* Highest ratio of source frames per output frame (source rate * pitch /
 * mixer rate). A voice that would need more is refused. */
#define NXAUDIO_MIXER_MAX_STEP  16.0

nxaudio_error_t nxaudio_mixer_create(nxaudio_mixer_t **out, const nxaudio_mixer_config_t *config);
/* Removes every voice (closing decoders the mixer owns) and frees the mixer. */
void nxaudio_mixer_destroy(nxaudio_mixer_t *mixer);

uint32_t nxaudio_mixer_sample_rate(const nxaudio_mixer_t *mixer);
uint32_t nxaudio_mixer_channels(const nxaudio_mixer_t *mixer);

/* ============ Voices ============
 * New voices are stopped, with gain 1, pan 0, pitch 1, no loop. */

/* Stream from a decoder. With take_ownership the mixer closes the decoder
 * when the voice is removed; otherwise the caller does, after removing the
 * voice. The decoder must not be read by anyone else while the voice exists. */
nxaudio_voice_t nxaudio_mixer_add_decoder(nxaudio_mixer_t *mixer, nxaudio_decoder_t *decoder, int take_ownership);

/* Play interleaved float PCM that the caller keeps alive and unchanged
 * until the voice is removed. */
nxaudio_voice_t nxaudio_mixer_add_pcm(nxaudio_mixer_t *mixer, const float *samples, uint64_t frames,
                                      uint32_t sample_rate, uint32_t channels);

/* A queue of capacity_frames frames that the caller fills with
 * nxaudio_voice_queue_write(). It never ends on its own. It starts playing
 * once 10 ms plus one block (256 output frames) are queued. When it runs
 * empty the voice is silent (the frames it had are all played, nothing is
 * repeated) and starts again the same way; if nothing was written for 50 ms
 * it plays whatever arrives without waiting. A client that keeps 20 ms or
 * more queued never runs it empty. */
nxaudio_voice_t nxaudio_mixer_add_queue(nxaudio_mixer_t *mixer, uint32_t sample_rate, uint32_t channels,
                                        uint32_t capacity_frames);

nxaudio_error_t nxaudio_voice_remove(nxaudio_mixer_t *mixer, nxaudio_voice_t voice);

/* play: start or resume; after the end, start again from the beginning.
 * pause: keep the position. stop: go back to the start (a queue is emptied).
 * Resume, pause and stop fade over one internal block (256 frames) so they
 * do not click. */
nxaudio_error_t nxaudio_voice_play(nxaudio_mixer_t *mixer, nxaudio_voice_t voice);
nxaudio_error_t nxaudio_voice_pause(nxaudio_mixer_t *mixer, nxaudio_voice_t voice);
nxaudio_error_t nxaudio_voice_stop(nxaudio_mixer_t *mixer, nxaudio_voice_t voice);
nxaudio_voice_state_t nxaudio_voice_state(const nxaudio_mixer_t *mixer, nxaudio_voice_t voice);

/* The error that stopped a decoder voice (NXAUDIO_SUCCESS when none). */
nxaudio_error_t nxaudio_voice_error(const nxaudio_mixer_t *mixer, nxaudio_voice_t voice);

/* gain: linear, 0 or more (1 = unchanged). Changes are ramped over one block. */
nxaudio_error_t nxaudio_voice_set_gain(nxaudio_mixer_t *mixer, nxaudio_voice_t voice, float gain);
/* pan: -1 (left) .. 0 .. 1 (right). Ignored by a mono mixer.
 *   mono source:   constant power, left = cos((pan+1)*pi/4), right = sin((pan+1)*pi/4);
 *                  centre is -3.01 dB in each channel
 *   stereo source: balance; the channel on the far side is turned down by
 *                  cos(|pan|*pi/2), the near side is unchanged */
nxaudio_error_t nxaudio_voice_set_pan(nxaudio_mixer_t *mixer, nxaudio_voice_t voice, float pan);
/* pitch: playback speed, more than 0 (1 = unchanged, 2 = twice as fast and
 * an octave up). NXAUDIO_ERROR_INVALID when source rate * pitch / mixer
 * rate would pass NXAUDIO_MIXER_MAX_STEP. */
nxaudio_error_t nxaudio_voice_set_pitch(nxaudio_mixer_t *mixer, nxaudio_voice_t voice, float pitch);
/* Decoder and PCM voices: start again at the end, without a gap. */
nxaudio_error_t nxaudio_voice_set_loop(nxaudio_mixer_t *mixer, nxaudio_voice_t voice, int loop);
/* Decoder and PCM voices: continue at this source frame. */
nxaudio_error_t nxaudio_voice_seek(nxaudio_mixer_t *mixer, nxaudio_voice_t voice, uint64_t frame);
/* Source frames played so far, counted from the start or the last seek,
 * plus the seek position. A looping voice keeps counting through its
 * restarts. For a queue: frames taken out of the queue and played. */
uint64_t nxaudio_voice_position(const nxaudio_mixer_t *mixer, nxaudio_voice_t voice);

/* ============ Queue voices ============ */
/* Append frames (frames * channels floats). Returns how many were taken:
 * fewer than offered when the queue is full, 0 when it has no room. */
int64_t nxaudio_voice_queue_write(nxaudio_mixer_t *mixer, nxaudio_voice_t voice, const float *pcm, size_t frames);
/* Room left, in frames. 0 for a bad handle. */
uint32_t nxaudio_voice_queue_space(const nxaudio_mixer_t *mixer, nxaudio_voice_t voice);
/* Frames written and not yet played (the queue plus what the resampler
 * holds). */
uint32_t nxaudio_voice_queue_pending(const nxaudio_mixer_t *mixer, nxaudio_voice_t voice);
/* Drop everything pending. */
nxaudio_error_t nxaudio_voice_queue_flush(nxaudio_mixer_t *mixer, nxaudio_voice_t voice);

/* ============ Master ============ */
nxaudio_error_t nxaudio_mixer_set_gain(nxaudio_mixer_t *mixer, float gain);    /* linear, >= 0; ramped */
float nxaudio_mixer_get_gain(const nxaudio_mixer_t *mixer);
nxaudio_error_t nxaudio_mixer_set_muted(nxaudio_mixer_t *mixer, int muted);    /* ramped */
int nxaudio_mixer_is_muted(const nxaudio_mixer_t *mixer);

/* Mix `frames` frames into out (frames * channels floats). Voices that are
 * not at the mixer's rate are resampled (windowed sinc, 48 taps); voices
 * with more than two channels are folded down (see README). After the
 * master gain a limiter keeps every sample within -1.0 .. 1.0: it turns the
 * gain down at once when a peak would pass 1.0 and lets it recover over
 * about 100 ms. A mix that stays within the range is not changed by it.
 * No allocation, no I/O other than the decoders' reads. */
nxaudio_error_t nxaudio_mixer_render(nxaudio_mixer_t *mixer, float *out, size_t frames);

typedef struct {
    uint64_t frames_rendered;
    uint64_t frames_limited;    /* frames in which the limiter reduced the gain */
    uint32_t voices_playing;
} nxaudio_mixer_stats_t;
nxaudio_error_t nxaudio_mixer_stats(const nxaudio_mixer_t *mixer, nxaudio_mixer_stats_t *stats);

/* ============ Sample conversion (no allocation) ============ */
/* Round to nearest, clip to the int16_t range. */
void nxaudio_f32_to_s16(const float *in, int16_t *out, size_t samples);
/* Any nxaudio_format_t to float. in holds `samples` samples. */
nxaudio_error_t nxaudio_pcm_to_f32(const void *in, nxaudio_format_t format, float *out, size_t samples);

#ifdef __cplusplus
}
#endif

#endif /* NXAUDIO_MIXER_H */
