/*
 * NXAudio - audio sink for the NXVideo player (see nxaudio_video_sink.h)
 *
 * Built only when the NXVideo headers are present (nxaudio/Makefile).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxaudio/nxaudio_video_sink.h"
#include "../nxa_internal.h"

#define VS_DEFAULT_QUEUE_MS 500u
#define VS_MIN_QUEUE_MS     300u
#define VS_MAX_QUEUE_MS     5000u

struct nxaudio_video_sink {
    nxaudio_mixer_t  *mixer;
    nxaudio_output_t *output;
    uint32_t          queue_ms;
    nxaudio_voice_t   voice;        /* negative: none yet */
    uint32_t          rate, channels;
    float             gain, pan;
    int               paused;
    uint64_t          written;
    /* Where the film's sound ends in the output: the output's write count
     * when the voice last moved. Sound behind that mark is other sound or
     * silence and does not count as "not yet heard". */
    uint64_t          last_pos;
    uint64_t          out_mark;
};

/* Note how far the film's sound has reached in the output. Called from the
 * sink functions, that is between two pumps of the output. */
static void vs_track(nxaudio_video_sink_t *vs) {
    uint64_t pos;
    if (vs->voice < 0 || !vs->output) return;
    pos = nxaudio_voice_position(vs->mixer, vs->voice);
    if (pos != vs->last_pos) {
        vs->last_pos = pos;
        vs->out_mark = nxaudio_output_frames_written(vs->output);
    }
}

/* Make the voice for this stream format, replacing an older one. */
static nxaudio_error_t vs_make_voice(nxaudio_video_sink_t *vs, uint32_t rate, uint32_t channels) {
    uint64_t cap = (uint64_t)rate * vs->queue_ms / 1000u;
    nxaudio_voice_t v;
    if (vs->voice >= 0) {
        (void)nxaudio_voice_remove(vs->mixer, vs->voice);
        vs->voice = NXAUDIO_ERROR_STATE;
    }
    vs->last_pos = 0;
    if (cap < 1 || cap > 0x7fffffffu) return NXAUDIO_ERROR_INVALID;
    v = nxaudio_mixer_add_queue(vs->mixer, rate, channels, (uint32_t)cap);
    if (v < 0) return (nxaudio_error_t)v;
    (void)nxaudio_voice_set_gain(vs->mixer, v, vs->gain);
    (void)nxaudio_voice_set_pan(vs->mixer, v, vs->pan);
    if (!vs->paused) (void)nxaudio_voice_play(vs->mixer, v);
    vs->voice = v;
    vs->rate = rate;
    vs->channels = channels;
    return NXAUDIO_SUCCESS;
}

static int vs_write(void *user, const void *pcm, int frames, int sample_rate, int channels) {
    nxaudio_video_sink_t *vs = (nxaudio_video_sink_t *)user;
    int64_t took;
    if (!vs || !pcm || frames < 0 || sample_rate <= 0 || channels <= 0 || channels > NXAUDIO_MAX_CHANNELS) return -1;
    if (frames == 0) return 0;
    if (vs->voice < 0 || vs->rate != (uint32_t)sample_rate || vs->channels != (uint32_t)channels) {
        if (vs_make_voice(vs, (uint32_t)sample_rate, (uint32_t)channels) != NXAUDIO_SUCCESS) return -1;
    }
    vs_track(vs);
    took = nxaudio_voice_queue_write(vs->mixer, vs->voice, (const float *)pcm, (size_t)frames);
    if (took < 0) return -1;
    vs->written += (uint64_t)took;
    return (int)took;
}

/* Sound that was written and is not heard yet. While sound waits in the
 * voice, it has the whole queue of the output in front of it. Once the
 * voice is empty, only the part of the output's queue before the mark is
 * still the film's sound. */
static int vs_queued_ms(void *user) {
    nxaudio_video_sink_t *vs = (nxaudio_video_sink_t *)user;
    uint64_t ms = 0;
    uint32_t pending;
    if (!vs || vs->voice < 0 || !vs->rate) return 0;
    pending = nxaudio_voice_queue_pending(vs->mixer, vs->voice);
    ms = (uint64_t)pending * 1000u / vs->rate;
    if (vs->output) {
        const uint64_t rate = nxaudio_output_sample_rate(vs->output);
        const uint64_t out_ms = nxaudio_output_queued_ms(vs->output);
        vs_track(vs);
        if (pending > 0) {
            ms += out_ms;
        } else if (rate) {
            const uint64_t queued = out_ms * rate / 1000u;
            const uint64_t behind = nxaudio_output_frames_written(vs->output) - vs->out_mark;
            if (queued > behind) ms += (queued - behind) * 1000u / rate;
        }
    }
    return ms > 0x7fffffffu ? 0x7fffffff : (int)ms;
}

static void vs_flush(void *user) {
    nxaudio_video_sink_t *vs = (nxaudio_video_sink_t *)user;
    if (vs && vs->voice >= 0) (void)nxaudio_voice_queue_flush(vs->mixer, vs->voice);
}

static void vs_pause(void *user, int paused) {
    nxaudio_video_sink_t *vs = (nxaudio_video_sink_t *)user;
    if (!vs) return;
    vs->paused = paused ? 1 : 0;
    if (vs->voice < 0) return;
    if (vs->paused) (void)nxaudio_voice_pause(vs->mixer, vs->voice);
    else (void)nxaudio_voice_play(vs->mixer, vs->voice);
}

nxaudio_error_t nxaudio_video_sink_create(nxaudio_video_sink_t **out, nxaudio_mixer_t *mixer,
                                          nxaudio_output_t *output, uint32_t queue_ms) {
    nxaudio_video_sink_t *vs;
    if (!out) return NXAUDIO_ERROR_INVALID;
    *out = NULL;
    if (!mixer) return NXAUDIO_ERROR_INVALID;
    if (queue_ms == 0) queue_ms = VS_DEFAULT_QUEUE_MS;
    if (queue_ms < VS_MIN_QUEUE_MS || queue_ms > VS_MAX_QUEUE_MS) return NXAUDIO_ERROR_INVALID;
    vs = (nxaudio_video_sink_t *)nxa_calloc(1, sizeof *vs);
    if (!vs) return NXAUDIO_ERROR_NO_MEMORY;
    vs->mixer = mixer;
    vs->output = output;
    vs->queue_ms = queue_ms;
    vs->voice = NXAUDIO_ERROR_STATE;
    vs->gain = 1.0f;
    vs->pan = 0.0f;
    *out = vs;
    return NXAUDIO_SUCCESS;
}

void nxaudio_video_sink_destroy(nxaudio_video_sink_t *vs) {
    if (!vs) return;
    if (vs->voice >= 0) (void)nxaudio_voice_remove(vs->mixer, vs->voice);
    nxa_free(vs);
}

nxaudio_error_t nxaudio_video_sink_get(nxaudio_video_sink_t *vs, nxvideo_audio_sink_t *sink) {
    if (!vs || !sink) return NXAUDIO_ERROR_INVALID;
    memset(sink, 0, sizeof *sink);
    sink->user = vs;
    sink->format = NXVIDEO_SINK_F32;
    sink->write = vs_write;
    sink->queued_ms = vs_queued_ms;
    sink->flush = vs_flush;
    sink->pause = vs_pause;
    return NXAUDIO_SUCCESS;
}

nxaudio_voice_t nxaudio_video_sink_voice(const nxaudio_video_sink_t *vs) {
    return vs ? vs->voice : NXAUDIO_ERROR_INVALID;
}

nxaudio_error_t nxaudio_video_sink_set_gain(nxaudio_video_sink_t *vs, float gain) {
    if (!vs || !(gain >= 0.0f) || gain > 1.0e6f) return NXAUDIO_ERROR_INVALID;
    vs->gain = gain;
    return vs->voice >= 0 ? nxaudio_voice_set_gain(vs->mixer, vs->voice, gain) : NXAUDIO_SUCCESS;
}

nxaudio_error_t nxaudio_video_sink_set_pan(nxaudio_video_sink_t *vs, float pan) {
    if (!vs || !(pan >= -1.0f && pan <= 1.0f)) return NXAUDIO_ERROR_INVALID;
    vs->pan = pan;
    return vs->voice >= 0 ? nxaudio_voice_set_pan(vs->mixer, vs->voice, pan) : NXAUDIO_SUCCESS;
}

uint64_t nxaudio_video_sink_frames_written(const nxaudio_video_sink_t *vs) {
    return vs ? vs->written : 0;
}
