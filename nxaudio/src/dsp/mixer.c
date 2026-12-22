/*
 * NXAudio - mixer
 *
 * Each voice owns a short FIFO of source frames, already folded to the
 * mixer's channel count. A block of output is produced by reading that FIFO
 * at the voice's step (source frames per output frame): directly when the
 * step is exactly 1, otherwise through a windowed-sinc interpolator. The
 * FIFO keeps MAX_HALF frames of history before the read position and is
 * topped up from the source (decoder, memory, queue) as far as the
 * interpolator looks ahead.
 *
 * Interpolator: sinc with a cutoff of 0.92 of the lower of the two Nyquist
 * frequencies, Kaiser window (beta 8.6), 24 zero crossings to each side
 * (48 taps when not slowing down below the source rate), read from a table
 * with 256 points per zero crossing and linear interpolation between them.
 *
 * Nothing here allocates after a voice was added.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <math.h>
#include "nxa_internal.h"
#include "nxaudio/nxaudio_mixer.h"

#define MIX_CHUNK       256
#define RS_ZC           24
#define RS_RES          256
#define RS_TAB          (RS_ZC * RS_RES)
#define RS_CUTOFF       0.92
#define RS_BETA         8.6
#define MAX_STEP        16
#define MAX_HALF        (RS_ZC * MAX_STEP + 2)
#define FIFO_CAP        (2 * MAX_HALF + MIX_CHUNK * MAX_STEP + 16)
#define FETCH_FRAMES    512
#define LIMIT_RELEASE_S 0.1

#define NXA_PI 3.14159265358979323846

enum { SRC_DECODER, SRC_PCM, SRC_QUEUE };

typedef struct {
    int         used;
    uint32_t    gen;
    int         kind;
    uint32_t    src_rate, src_ch;

    nxaudio_decoder_t *dec;
    int         own_dec;
    const float *pcm;
    uint64_t    pcm_frames, pcm_pos;
    float      *ring;               /* queue: ring_cap * src_ch floats */
    uint32_t    ring_cap, ring_head, ring_count;

    nxaudio_voice_state_t state;
    int         loop;
    int         ended;              /* played through: play() starts over */
    int         fade_out;           /* one more block, ramping to silence */
    int         rewind_pending;     /* stop(): rewind after the fade */
    nxaudio_error_t err;

    float       gain, pan, pitch;
    double      step;

    float      *fifo;               /* FIFO_CAP frames in the mixer's channel count */
    size_t      len;
    double      pos;                /* read position in the FIFO, >= MAX_HALF */
    int         src_eof;
    int         priming;            /* queue: waiting for 10 ms plus one block before (re)starting */
    size_t      real_end;           /* queue: FIFO index just past the last frame that came from the queue */
    uint64_t    write_mark;         /* queue: mixer frames_rendered at the last write */
    uint64_t    fed;                /* real frames put into the FIFO since the last rewind / seek */
    uint64_t    dropped;            /* frames removed from the front of the FIFO since then */
    uint64_t    base;               /* seek position */

    float       g_cur[2];
    int         g_valid;
} voice_t;

struct nxaudio_mixer {
    uint32_t    rate, ch;
    uint32_t    max_voices;
    voice_t    *voices;
    float       gain;
    int         muted;
    float       mg_cur;             /* master gain at the end of the last block */
    double      lim_g;              /* limiter gain */
    double      lim_release;
    uint64_t    frames_rendered, frames_limited;
    float       kernel[RS_TAB + 2];
    float       mix[MIX_CHUNK * 2];
    float       vbuf[MIX_CHUNK * 2];
    float       tmp[FETCH_FRAMES * NXAUDIO_MAX_CHANNELS];
};

/* Modified Bessel function of the first kind, order 0. */
static double bessel_i0(double x) {
    double sum = 1.0, term = 1.0, q = x * x / 4.0;
    for (int k = 1; k < 64; k++) {
        term *= q / ((double)k * (double)k);
        sum += term;
        if (term < sum * 1e-17) break;
    }
    return sum;
}

static void build_kernel(float *h) {
    const double i0b = bessel_i0(RS_BETA);
    for (int k = 0; k <= RS_TAB; k++) {
        double x = (double)k / RS_RES;                  /* in source samples */
        double r = (double)k / RS_TAB;                  /* 0 .. 1 across the window */
        double w = bessel_i0(RS_BETA * sqrt(1.0 - r * r)) / i0b;
        double a = NXA_PI * RS_CUTOFF * x;
        double s = (k == 0) ? 1.0 : sin(a) / a;
        h[k] = (float)(RS_CUTOFF * s * w);
    }
    h[RS_TAB] = 0.0f;
    h[RS_TAB + 1] = 0.0f;
}

/* ============ Channel folding ============
 * Channel orders are those of WAV and FLAC:
 *   3: L R C          4: L R Ls Rs        5: L R C Ls Rs
 *   6: L R C LFE Ls Rs                    7: L R C LFE Cs Ls Rs
 *   8: L R C LFE Lb Rb Ls Rs
 * To stereo: centre and surrounds are added at -3 dB (0.7071), the back
 * centre of 6.1 at -6 dB to each side, the LFE channel is left out.
 * To mono: the mean of that stereo pair. */
static void fold_channels(const float *src, uint32_t sch, float *dst, uint32_t dch, size_t n) {
    const float k = 0.70710678f;
    for (size_t i = 0; i < n; i++, src += sch) {
        float l, r;
        switch (sch) {
        case 1:  l = r = src[0]; break;
        case 2:  l = src[0]; r = src[1]; break;
        case 3:  l = src[0] + k * src[2]; r = src[1] + k * src[2]; break;
        case 4:  l = src[0] + k * src[2]; r = src[1] + k * src[3]; break;
        case 5:  l = src[0] + k * (src[2] + src[3]); r = src[1] + k * (src[2] + src[4]); break;
        case 6:  l = src[0] + k * (src[2] + src[4]); r = src[1] + k * (src[2] + src[5]); break;
        case 7:  l = src[0] + k * (src[2] + src[5]) + 0.5f * src[4];
                 r = src[1] + k * (src[2] + src[6]) + 0.5f * src[4]; break;
        default: l = src[0] + k * (src[2] + src[4] + src[6]);
                 r = src[1] + k * (src[2] + src[5] + src[7]); break;
        }
        if (dch == 2) { dst[2 * i] = l; dst[2 * i + 1] = r; }
        else dst[i] = (sch == 1) ? l : 0.5f * (l + r);
    }
}

/* ============ Handles ============ */
static voice_t *get_voice(const nxaudio_mixer_t *m, nxaudio_voice_t h) {
    voice_t *v;
    if (!m || h < 0) return NULL;
    if ((uint32_t)(h & 0xFF) >= m->max_voices) return NULL;
    v = &m->voices[h & 0xFF];
    if (!v->used || v->gen != (uint32_t)(h >> 8)) return NULL;
    return v;
}

static void voice_reset_fifo(const nxaudio_mixer_t *m, voice_t *v) {
    memset(v->fifo, 0, (size_t)MAX_HALF * m->ch * sizeof(float));
    v->len = MAX_HALF;
    v->pos = MAX_HALF;
    v->src_eof = 0;
    v->priming = 1;
    v->real_end = 0;
    v->fed = 0;
    v->dropped = 0;
}

/* Put the source back to its first frame. */
static nxaudio_error_t voice_rewind(const nxaudio_mixer_t *m, voice_t *v) {
    nxaudio_error_t err = NXAUDIO_SUCCESS;
    if (v->kind == SRC_DECODER) err = nxaudio_decoder_seek(v->dec, 0);
    else if (v->kind == SRC_PCM) v->pcm_pos = 0;
    else { v->ring_head = 0; v->ring_count = 0; }
    voice_reset_fifo(m, v);
    v->base = 0;
    v->ended = 0;
    v->g_valid = 0;
    v->fade_out = 0;
    v->rewind_pending = 0;
    return err;
}

static nxaudio_voice_t add_voice(nxaudio_mixer_t *m, int kind, uint32_t rate, uint32_t ch, voice_t **out) {
    voice_t *v = NULL;
    uint32_t idx, gen;
    if (rate == 0 || rate > NXAUDIO_MAX_SAMPLE_RATE || ch == 0 || ch > NXAUDIO_MAX_CHANNELS) return NXAUDIO_ERROR_INVALID;
    if ((double)rate / (double)m->rate > NXAUDIO_MIXER_MAX_STEP) return NXAUDIO_ERROR_UNSUPPORTED;
    for (idx = 0; idx < m->max_voices; idx++) {
        if (!m->voices[idx].used) { v = &m->voices[idx]; break; }
    }
    if (!v) return NXAUDIO_ERROR_BUSY;
    gen = v->gen;
    memset(v, 0, sizeof *v);
    v->fifo = (float *)nxa_calloc((size_t)FIFO_CAP * m->ch, sizeof(float));
    if (!v->fifo) { v->gen = gen; return NXAUDIO_ERROR_NO_MEMORY; }
    v->gen = (gen + 1) & 0x7FFFFFu;
    if (v->gen == 0) v->gen = 1;
    v->used = 1;
    v->kind = kind;
    v->src_rate = rate;
    v->src_ch = ch;
    v->gain = 1.0f;
    v->pitch = 1.0f;
    v->step = (double)rate / (double)m->rate;
    v->state = NXAUDIO_VOICE_STOPPED;
    voice_reset_fifo(m, v);
    *out = v;
    return (nxaudio_voice_t)((v->gen << 8) | idx);
}

/* ============ Create / destroy ============ */
nxaudio_error_t nxaudio_mixer_create(nxaudio_mixer_t **out, const nxaudio_mixer_config_t *config) {
    nxaudio_mixer_t *m;
    uint32_t rate = 48000, ch = 2, voices = 32;
    if (!out) return NXAUDIO_ERROR_INVALID;
    *out = NULL;
    if (config) {
        if (config->sample_rate) rate = config->sample_rate;
        if (config->channels) ch = config->channels;
        if (config->max_voices) voices = config->max_voices;
    }
    if (rate < 1000 || rate > NXAUDIO_MAX_SAMPLE_RATE || ch < 1 || ch > 2 || voices > 256) return NXAUDIO_ERROR_INVALID;
    m = (nxaudio_mixer_t *)nxa_calloc(1, sizeof *m);
    if (!m) return NXAUDIO_ERROR_NO_MEMORY;
    m->voices = (voice_t *)nxa_calloc(voices, sizeof(voice_t));
    if (!m->voices) { nxa_free(m); return NXAUDIO_ERROR_NO_MEMORY; }
    m->rate = rate;
    m->ch = ch;
    m->max_voices = voices;
    m->gain = 1.0f;
    m->mg_cur = 1.0f;
    m->lim_g = 1.0;
    m->lim_release = 1.0 - exp(-1.0 / (LIMIT_RELEASE_S * (double)rate));
    build_kernel(m->kernel);
    *out = m;
    return NXAUDIO_SUCCESS;
}

static void free_voice(voice_t *v) {
    if (v->kind == SRC_DECODER && v->own_dec) nxaudio_decoder_close(v->dec);
    nxa_free(v->ring);
    nxa_free(v->fifo);
    v->ring = NULL;
    v->fifo = NULL;
    v->dec = NULL;
    v->used = 0;
}

void nxaudio_mixer_destroy(nxaudio_mixer_t *m) {
    if (!m) return;
    for (uint32_t i = 0; i < m->max_voices; i++) if (m->voices[i].used) free_voice(&m->voices[i]);
    nxa_free(m->voices);
    nxa_free(m);
}

uint32_t nxaudio_mixer_sample_rate(const nxaudio_mixer_t *m) { return m ? m->rate : 0; }
uint32_t nxaudio_mixer_channels(const nxaudio_mixer_t *m) { return m ? m->ch : 0; }

/* ============ Voices ============ */
nxaudio_voice_t nxaudio_mixer_add_decoder(nxaudio_mixer_t *m, nxaudio_decoder_t *dec, int take_ownership) {
    nxaudio_stream_info_t info;
    voice_t *v = NULL;
    nxaudio_voice_t h;
    if (!m || !dec || nxaudio_decoder_info(dec, &info) != NXAUDIO_SUCCESS) return NXAUDIO_ERROR_INVALID;
    h = add_voice(m, SRC_DECODER, info.sample_rate, info.channels, &v);
    if (h < 0) return h;
    v->dec = dec;
    v->own_dec = take_ownership ? 1 : 0;
    v->base = nxaudio_decoder_tell(dec);
    return h;
}

nxaudio_voice_t nxaudio_mixer_add_pcm(nxaudio_mixer_t *m, const float *samples, uint64_t frames,
                                      uint32_t sample_rate, uint32_t channels) {
    voice_t *v = NULL;
    nxaudio_voice_t h;
    if (!m || (!samples && frames)) return NXAUDIO_ERROR_INVALID;
    h = add_voice(m, SRC_PCM, sample_rate, channels, &v);
    if (h < 0) return h;
    v->pcm = samples;
    v->pcm_frames = frames;
    return h;
}

nxaudio_voice_t nxaudio_mixer_add_queue(nxaudio_mixer_t *m, uint32_t sample_rate, uint32_t channels,
                                        uint32_t capacity_frames) {
    voice_t *v = NULL;
    nxaudio_voice_t h;
    float *ring;
    if (!m || capacity_frames == 0 || capacity_frames > (1u << 24)) return NXAUDIO_ERROR_INVALID;
    if (channels == 0 || channels > NXAUDIO_MAX_CHANNELS) return NXAUDIO_ERROR_INVALID;
    ring = (float *)nxa_calloc((size_t)capacity_frames * channels, sizeof(float));
    if (!ring) return NXAUDIO_ERROR_NO_MEMORY;
    h = add_voice(m, SRC_QUEUE, sample_rate, channels, &v);
    if (h < 0) { nxa_free(ring); return h; }
    v->ring = ring;
    v->ring_cap = capacity_frames;
    return h;
}

nxaudio_error_t nxaudio_voice_remove(nxaudio_mixer_t *m, nxaudio_voice_t h) {
    voice_t *v = get_voice(m, h);
    if (!v) return NXAUDIO_ERROR_INVALID;
    free_voice(v);
    return NXAUDIO_SUCCESS;
}

nxaudio_error_t nxaudio_voice_play(nxaudio_mixer_t *m, nxaudio_voice_t h) {
    voice_t *v = get_voice(m, h);
    nxaudio_error_t err = NXAUDIO_SUCCESS;
    if (!v) return NXAUDIO_ERROR_INVALID;
    if (v->rewind_pending || v->ended) err = voice_rewind(m, v);
    if (err != NXAUDIO_SUCCESS) { v->err = err; return err; }
    v->fade_out = 0;
    v->err = NXAUDIO_SUCCESS;
    v->state = NXAUDIO_VOICE_PLAYING;
    return NXAUDIO_SUCCESS;
}

nxaudio_error_t nxaudio_voice_pause(nxaudio_mixer_t *m, nxaudio_voice_t h) {
    voice_t *v = get_voice(m, h);
    if (!v) return NXAUDIO_ERROR_INVALID;
    if (v->state == NXAUDIO_VOICE_PLAYING) {
        v->state = NXAUDIO_VOICE_PAUSED;
        v->fade_out = v->g_valid;
    }
    return NXAUDIO_SUCCESS;
}

nxaudio_error_t nxaudio_voice_stop(nxaudio_mixer_t *m, nxaudio_voice_t h) {
    voice_t *v = get_voice(m, h);
    if (!v) return NXAUDIO_ERROR_INVALID;
    if (v->state == NXAUDIO_VOICE_PLAYING && v->g_valid) {
        v->fade_out = 1;
        v->rewind_pending = 1;
        v->state = NXAUDIO_VOICE_STOPPED;
        return NXAUDIO_SUCCESS;
    }
    v->state = NXAUDIO_VOICE_STOPPED;
    return voice_rewind(m, v);
}

nxaudio_voice_state_t nxaudio_voice_state(const nxaudio_mixer_t *m, nxaudio_voice_t h) {
    voice_t *v = get_voice(m, h);
    return v ? v->state : NXAUDIO_VOICE_STOPPED;
}

nxaudio_error_t nxaudio_voice_error(const nxaudio_mixer_t *m, nxaudio_voice_t h) {
    voice_t *v = get_voice(m, h);
    return v ? v->err : NXAUDIO_ERROR_INVALID;
}

nxaudio_error_t nxaudio_voice_set_gain(nxaudio_mixer_t *m, nxaudio_voice_t h, float gain) {
    voice_t *v = get_voice(m, h);
    if (!v || !(gain >= 0.0f) || gain > 1.0e6f) return NXAUDIO_ERROR_INVALID;
    v->gain = gain;
    return NXAUDIO_SUCCESS;
}

nxaudio_error_t nxaudio_voice_set_pan(nxaudio_mixer_t *m, nxaudio_voice_t h, float pan) {
    voice_t *v = get_voice(m, h);
    if (!v || !(pan >= -1.0f && pan <= 1.0f)) return NXAUDIO_ERROR_INVALID;
    v->pan = pan;
    return NXAUDIO_SUCCESS;
}

nxaudio_error_t nxaudio_voice_set_pitch(nxaudio_mixer_t *m, nxaudio_voice_t h, float pitch) {
    voice_t *v = get_voice(m, h);
    double step;
    if (!v || !(pitch > 0.0f)) return NXAUDIO_ERROR_INVALID;
    step = (double)v->src_rate * (double)pitch / (double)m->rate;
    if (!(step >= 1.0e-3) || step > NXAUDIO_MIXER_MAX_STEP) return NXAUDIO_ERROR_INVALID;
    v->pitch = pitch;
    v->step = step;
    return NXAUDIO_SUCCESS;
}

nxaudio_error_t nxaudio_voice_set_loop(nxaudio_mixer_t *m, nxaudio_voice_t h, int loop) {
    voice_t *v = get_voice(m, h);
    if (!v) return NXAUDIO_ERROR_INVALID;
    if (v->kind == SRC_QUEUE) return NXAUDIO_ERROR_UNSUPPORTED;
    v->loop = loop ? 1 : 0;
    return NXAUDIO_SUCCESS;
}

nxaudio_error_t nxaudio_voice_seek(nxaudio_mixer_t *m, nxaudio_voice_t h, uint64_t frame) {
    voice_t *v = get_voice(m, h);
    nxaudio_error_t err = NXAUDIO_SUCCESS;
    if (!v) return NXAUDIO_ERROR_INVALID;
    if (v->kind == SRC_QUEUE) return NXAUDIO_ERROR_UNSUPPORTED;
    if (v->kind == SRC_DECODER) {
        err = nxaudio_decoder_seek(v->dec, frame);
        if (err != NXAUDIO_SUCCESS) return err;
        frame = nxaudio_decoder_tell(v->dec);
    } else {
        if (frame > v->pcm_frames) frame = v->pcm_frames;
        v->pcm_pos = frame;
    }
    voice_reset_fifo(m, v);
    v->base = frame;
    v->ended = 0;
    v->rewind_pending = 0;
    v->g_valid = 0;
    v->fade_out = 0;
    v->err = NXAUDIO_SUCCESS;
    return NXAUDIO_SUCCESS;
}

uint64_t nxaudio_voice_position(const nxaudio_mixer_t *m, nxaudio_voice_t h) {
    voice_t *v = get_voice(m, h);
    uint64_t played, ahead;
    if (!v) return 0;
    if (v->kind == SRC_QUEUE) {
        /* real_end, not len: silence padded behind the last frame is not sound that waits */
        ahead = v->real_end > (size_t)v->pos ? v->real_end - (size_t)v->pos : 0;
        return v->fed > ahead ? v->fed - ahead : 0;
    }
    played = v->dropped + (uint64_t)v->pos - MAX_HALF;
    if (played > v->fed) played = v->fed;
    return v->base + played;
}

/* ============ Queue ============ */
int64_t nxaudio_voice_queue_write(nxaudio_mixer_t *m, nxaudio_voice_t h, const float *pcm, size_t frames) {
    voice_t *v = get_voice(m, h);
    uint32_t room, tail, first;
    if (!v || v->kind != SRC_QUEUE || (!pcm && frames)) return NXAUDIO_ERROR_INVALID;
    room = v->ring_cap - v->ring_count;
    if (frames > room) frames = room;
    if (frames == 0) return 0;
    tail = (v->ring_head + v->ring_count) % v->ring_cap;
    first = v->ring_cap - tail;
    if (first > frames) first = (uint32_t)frames;
    memcpy(v->ring + (size_t)tail * v->src_ch, pcm, (size_t)first * v->src_ch * sizeof(float));
    if (frames > first)
        memcpy(v->ring, pcm + (size_t)first * v->src_ch, (frames - first) * v->src_ch * sizeof(float));
    v->ring_count += (uint32_t)frames;
    v->write_mark = m->frames_rendered;
    return (int64_t)frames;
}

uint32_t nxaudio_voice_queue_space(const nxaudio_mixer_t *m, nxaudio_voice_t h) {
    voice_t *v = get_voice(m, h);
    return (v && v->kind == SRC_QUEUE) ? v->ring_cap - v->ring_count : 0;
}

uint32_t nxaudio_voice_queue_pending(const nxaudio_mixer_t *m, nxaudio_voice_t h) {
    voice_t *v = get_voice(m, h);
    size_t ahead;
    if (!v || v->kind != SRC_QUEUE) return 0;
    ahead = v->real_end > (size_t)v->pos ? v->real_end - (size_t)v->pos : 0;
    return v->ring_count + (uint32_t)ahead;
}

nxaudio_error_t nxaudio_voice_queue_flush(nxaudio_mixer_t *m, nxaudio_voice_t h) {
    voice_t *v = get_voice(m, h);
    uint64_t pos;
    if (!v || v->kind != SRC_QUEUE) return NXAUDIO_ERROR_INVALID;
    pos = nxaudio_voice_position(m, h);
    v->ring_head = 0;
    v->ring_count = 0;
    voice_reset_fifo(m, v);
    v->fed = pos;       /* the position keeps counting across a flush */
    v->g_valid = 0;
    return NXAUDIO_SUCCESS;
}

/* ============ Master ============ */
nxaudio_error_t nxaudio_mixer_set_gain(nxaudio_mixer_t *m, float gain) {
    if (!m || !(gain >= 0.0f) || gain > 1.0e6f) return NXAUDIO_ERROR_INVALID;
    m->gain = gain;
    return NXAUDIO_SUCCESS;
}

float nxaudio_mixer_get_gain(const nxaudio_mixer_t *m) { return m ? m->gain : 0.0f; }

nxaudio_error_t nxaudio_mixer_set_muted(nxaudio_mixer_t *m, int muted) {
    if (!m) return NXAUDIO_ERROR_INVALID;
    m->muted = muted ? 1 : 0;
    return NXAUDIO_SUCCESS;
}

int nxaudio_mixer_is_muted(const nxaudio_mixer_t *m) { return m ? m->muted : 0; }

nxaudio_error_t nxaudio_mixer_stats(const nxaudio_mixer_t *m, nxaudio_mixer_stats_t *stats) {
    if (!m || !stats) return NXAUDIO_ERROR_INVALID;
    stats->frames_rendered = m->frames_rendered;
    stats->frames_limited = m->frames_limited;
    stats->voices_playing = 0;
    for (uint32_t i = 0; i < m->max_voices; i++)
        if (m->voices[i].used && m->voices[i].state == NXAUDIO_VOICE_PLAYING) stats->voices_playing++;
    return NXAUDIO_SUCCESS;
}

/* ============ Render ============ */

/* Append up to `want` frames from the source to dst (mixer channels).
 * Returns the frames appended; sets src_eof when a finite source is done. */
static size_t voice_fetch(nxaudio_mixer_t *m, voice_t *v, float *dst, size_t want) {
    size_t got = 0;
    int restarted = 0, bad = 0;
    while (got < want && !v->src_eof) {
        size_t n = want - got;
        if (n > FETCH_FRAMES) n = FETCH_FRAMES;
        if (v->kind == SRC_PCM) {
            uint64_t left = v->pcm_frames - v->pcm_pos;
            if (left == 0) {
                if (v->loop && v->pcm_frames) { v->pcm_pos = 0; continue; }
                v->src_eof = 1;
                break;
            }
            if ((uint64_t)n > left) n = (size_t)left;
            fold_channels(v->pcm + v->pcm_pos * v->src_ch, v->src_ch, dst + got * m->ch, m->ch, n);
            v->pcm_pos += n;
        } else if (v->kind == SRC_DECODER) {
            int64_t r = nxaudio_decoder_read(v->dec, m->tmp, n);
            if (r == NXAUDIO_ERROR_CORRUPT && bad < 16) {
                /* A damaged frame of a lossy stream (MP3) is skipped: the
                 * decoder continues behind it. Lossless decoders repeat
                 * their error, which ends the voice below. */
                nxaudio_stream_info_t si;
                if (nxaudio_decoder_info(v->dec, &si) == NXAUDIO_SUCCESS && !si.lossless) { bad++; continue; }
            }
            if (r < 0) { v->err = (nxaudio_error_t)r; v->src_eof = 1; break; }
            bad = 0;
            if (r == 0) {
                /* A loop restart that yields nothing again ends the voice
                 * instead of spinning here. */
                if (v->loop && !restarted && nxaudio_decoder_seek(v->dec, 0) == NXAUDIO_SUCCESS) { restarted = 1; continue; }
                v->src_eof = 1;
                break;
            }
            restarted = 0;
            n = (size_t)r;
            fold_channels(m->tmp, v->src_ch, dst + got * m->ch, m->ch, n);
        } else {
            uint32_t first;
            if ((size_t)v->ring_count < n) n = v->ring_count;
            if (n == 0) break;
            first = v->ring_cap - v->ring_head;
            if ((size_t)first > n) first = (uint32_t)n;
            fold_channels(v->ring + (size_t)v->ring_head * v->src_ch, v->src_ch, dst + got * m->ch, m->ch, first);
            if (n > first) fold_channels(v->ring, v->src_ch, dst + (got + first) * m->ch, m->ch, n - first);
            v->ring_head = (uint32_t)((v->ring_head + n) % v->ring_cap);
            v->ring_count -= (uint32_t)n;
        }
        got += n;
    }
    return got;
}

/* Produce n output frames of one voice into m->vbuf (silence where it has
 * nothing). Returns 0 when the voice produced nothing at all. */
static int voice_produce(nxaudio_mixer_t *m, voice_t *v, size_t n) {
    const uint32_t ch = m->ch;
    const double step = v->step;
    const int bypass = (step == 1.0 && v->pos == floor(v->pos));
    const double fcs = step > 1.0 ? 1.0 / step : 1.0;
    const size_t half = bypass ? 0 : (size_t)ceil(RS_ZC / fcs);
    size_t need = (size_t)(v->pos + (double)(n - 1) * step) + half + 1;
    size_t count = n;
    float *out = m->vbuf;

    if (v->kind == SRC_QUEUE) {
        /* A queue voice starts (and starts again after it ran empty) once
         * 10 ms plus one block are queued, so a client that keeps a little
         * ahead never runs it empty. A queue that was not written to for
         * 50 ms of output is not waited for: what it holds is played. */
        if (v->priming) {
            const int idle = (m->frames_rendered - v->write_mark) >= m->rate / 20;
            if (!idle && v->len + v->ring_count < need + v->src_rate / 100) {
                memset(out, 0, n * ch * sizeof(float));
                return 0;
            }
            v->priming = 0;
        }
        if (v->len < need) {
            size_t want = need - v->len;
            size_t got = voice_fetch(m, v, v->fifo + v->len * ch, want);
            v->len += got;
            v->fed += got;
            if (got) v->real_end = v->len;
            if (got < want) {
                /* Ran empty. The frames that are left play out into
                 * silence; nothing is repeated or made up. */
                v->priming = 1;
                if (v->real_end + half > (size_t)v->pos) {     /* the last frame's filter tail included */
                    memset(v->fifo + v->len * ch, 0, (want - got) * ch * sizeof(float));
                    v->len = need;
                } else {
                    count = 0;
                }
            }
        }
    } else if (v->len < need) {
        size_t want = need - v->len;
        size_t got = voice_fetch(m, v, v->fifo + v->len * ch, want);
        v->len += got;
        v->fed += got;
        if (got < want) {
            /* The source is finished: the tail runs out into silence. */
            memset(v->fifo + v->len * ch, 0, (want - got) * ch * sizeof(float));
            v->len = need;
        }
    }

    if (count < n) memset(out, 0, n * ch * sizeof(float));
    if (count == 0) return 0;

    if (bypass) {
        memcpy(out, v->fifo + (size_t)v->pos * ch, count * ch * sizeof(float));
    } else {
        const float *h = m->kernel;
        const float tstep = (float)(fcs * RS_RES);
        const float scale = (float)fcs;
        for (size_t j = 0; j < count; j++) {
            double q = v->pos + (double)j * step;
            size_t i0 = (size_t)q;
            float frac = (float)(q - (double)i0);
            float accl = 0.0f, accr = 0.0f;
            const float *p = v->fifo + i0 * ch;
            float t = frac * tstep;
            /* taps at and before the position */
            for (; t < (float)RS_TAB; t += tstep, p -= ch) {
                int ti = (int)t;
                float w = h[ti] + (h[ti + 1] - h[ti]) * (t - (float)ti);
                accl += p[0] * w;
                if (ch == 2) accr += p[1] * w;
            }
            /* taps after it */
            p = v->fifo + (i0 + 1) * ch;
            t = (1.0f - frac) * tstep;
            for (; t < (float)RS_TAB; t += tstep, p += ch) {
                int ti = (int)t;
                float w = h[ti] + (h[ti + 1] - h[ti]) * (t - (float)ti);
                accl += p[0] * w;
                if (ch == 2) accr += p[1] * w;
            }
            out[j * ch] = accl * scale;
            if (ch == 2) out[j * ch + 1] = accr * scale;
        }
    }

    v->pos += (double)count * step;
    if ((size_t)v->pos > MAX_HALF) {
        size_t drop = (size_t)v->pos - MAX_HALF;
        memmove(v->fifo, v->fifo + drop * ch, (v->len - drop) * ch * sizeof(float));
        v->len -= drop;
        v->real_end = v->real_end > drop ? v->real_end - drop : 0;
        v->pos -= (double)drop;
        v->dropped += drop;
    }
    return 1;
}

static void voice_gains(const nxaudio_mixer_t *m, const voice_t *v, float g[2]) {
    if (m->ch == 1) { g[0] = g[1] = v->gain; return; }
    if (v->src_ch == 1) {
        double a = ((double)v->pan + 1.0) * (NXA_PI / 4.0);
        g[0] = v->gain * (float)cos(a);
        g[1] = v->gain * (float)sin(a);
    } else {
        g[0] = v->pan > 0.0f ? v->gain * (float)cos((double)v->pan * (NXA_PI / 2.0)) : v->gain;
        g[1] = v->pan < 0.0f ? v->gain * (float)cos((double)-v->pan * (NXA_PI / 2.0)) : v->gain;
    }
}

static void render_chunk(nxaudio_mixer_t *m, float *out, size_t n) {
    const uint32_t ch = m->ch;
    float target, g0, dg;

    memset(m->mix, 0, n * ch * sizeof(float));
    for (uint32_t vi = 0; vi < m->max_voices; vi++) {
        voice_t *v = &m->voices[vi];
        float tg[2];
        if (!v->used) continue;
        if (v->state != NXAUDIO_VOICE_PLAYING && !v->fade_out) continue;
        if (v->state == NXAUDIO_VOICE_PLAYING) voice_gains(m, v, tg);
        else tg[0] = tg[1] = 0.0f;
        if (!v->g_valid) { v->g_cur[0] = tg[0]; v->g_cur[1] = tg[1]; v->g_valid = 1; }

        if (voice_produce(m, v, n)) {
            for (uint32_t c = 0; c < ch; c++) {
                const float a = v->g_cur[c], d = (tg[c] - a) / (float)n;
                const float *s = m->vbuf + c;
                float *o = m->mix + c;
                if (d == 0.0f) {
                    if (a == 1.0f) for (size_t i = 0; i < n; i++) o[i * ch] += s[i * ch];
                    else for (size_t i = 0; i < n; i++) o[i * ch] += s[i * ch] * a;
                } else {
                    for (size_t i = 0; i < n; i++) o[i * ch] += s[i * ch] * (a + d * (float)(i + 1));
                }
            }
        }
        v->g_cur[0] = tg[0];
        v->g_cur[1] = tg[1];

        if (v->fade_out) {
            v->fade_out = 0;
            if (v->rewind_pending) {
                nxaudio_error_t err = voice_rewind(m, v);
                if (err != NXAUDIO_SUCCESS) v->err = err;
            }
        } else if (v->kind != SRC_QUEUE && v->src_eof) {
            /* Finished once the read position is past the last real frame
             * and the interpolator's tail has run out. */
            uint64_t played = v->dropped + (uint64_t)v->pos - MAX_HALF;
            uint64_t tail = (v->step == 1.0 && v->pos == floor(v->pos))
                          ? 0 : (uint64_t)(RS_ZC * (v->step > 1.0 ? v->step : 1.0)) + 1;
            if (played >= v->fed + tail) {
                v->state = NXAUDIO_VOICE_STOPPED;
                v->ended = 1;
            }
        }
    }

    /* master gain, ramped from where the last block ended */
    target = m->muted ? 0.0f : m->gain;
    g0 = m->mg_cur;
    dg = (target - g0) / (float)n;
    m->mg_cur = target;

    for (size_t i = 0; i < n; i++) {
        const float g = (dg == 0.0f) ? g0 : g0 + dg * (float)(i + 1);
        float l = m->mix[i * ch] * g;
        float r = (ch == 2) ? m->mix[i * ch + 1] * g : 0.0f;
        float peak;
        double want;
        if (!(l == l)) l = 0.0f;            /* NaN never reaches a device */
        if (!(r == r)) r = 0.0f;
        peak = fabsf(l) > fabsf(r) ? fabsf(l) : fabsf(r);
        want = peak > 1.0f ? 1.0 / (double)peak : 1.0;
        if (want < m->lim_g) {
            m->lim_g = want;
        } else if (m->lim_g < 1.0) {
            double ng = m->lim_g + (1.0 - m->lim_g) * m->lim_release;
            if (ng > 0.999999) ng = 1.0;
            m->lim_g = ng < want ? ng : want;
        }
        if (m->lim_g < 1.0) {
            l = (float)((double)l * m->lim_g);
            r = (float)((double)r * m->lim_g);
            /* rounding in the product must not pass full scale */
            if (l > 1.0f) l = 1.0f; else if (l < -1.0f) l = -1.0f;
            if (r > 1.0f) r = 1.0f; else if (r < -1.0f) r = -1.0f;
            m->frames_limited++;
        }
        out[i * ch] = l;
        if (ch == 2) out[i * ch + 1] = r;
    }
    m->frames_rendered += n;
}

nxaudio_error_t nxaudio_mixer_render(nxaudio_mixer_t *m, float *out, size_t frames) {
    if (!m || (!out && frames)) return NXAUDIO_ERROR_INVALID;
    while (frames > 0) {
        size_t n = frames > MIX_CHUNK ? MIX_CHUNK : frames;
        render_chunk(m, out, n);
        out += n * m->ch;
        frames -= n;
    }
    return NXAUDIO_SUCCESS;
}

/* ============ Sample conversion ============ */
void nxaudio_f32_to_s16(const float *in, int16_t *out, size_t samples) {
    if (!in || !out) return;
    for (size_t i = 0; i < samples; i++) {
        float x = in[i] * 32768.0f;
        if (!(x == x)) x = 0.0f;
        x += x >= 0.0f ? 0.5f : -0.5f;
        if (x > 32767.0f) x = 32767.0f;
        else if (x < -32768.0f) x = -32768.0f;
        out[i] = (int16_t)x;
    }
}

nxaudio_error_t nxaudio_pcm_to_f32(const void *in, nxaudio_format_t format, float *out, size_t samples) {
    const uint8_t *p = (const uint8_t *)in;
    if ((!in || !out) && samples) return NXAUDIO_ERROR_INVALID;
    switch (format) {
    case NXAUDIO_FORMAT_S16:
        for (size_t i = 0; i < samples; i++) { int16_t v; memcpy(&v, p + 2 * i, 2); out[i] = (float)v / 32768.0f; }
        return NXAUDIO_SUCCESS;
    case NXAUDIO_FORMAT_S24:
        for (size_t i = 0; i < samples; i++) {
            uint32_t u = (uint32_t)p[3 * i] | ((uint32_t)p[3 * i + 1] << 8) | ((uint32_t)p[3 * i + 2] << 16);
            out[i] = (float)(int32_t)((u ^ 0x800000u) - 0x800000u) / 8388608.0f;
        }
        return NXAUDIO_SUCCESS;
    case NXAUDIO_FORMAT_S32:
        for (size_t i = 0; i < samples; i++) { int32_t v; memcpy(&v, p + 4 * i, 4); out[i] = (float)((double)v / 2147483648.0); }
        return NXAUDIO_SUCCESS;
    case NXAUDIO_FORMAT_F32:
        for (size_t i = 0; i < samples; i++) {
            float f; memcpy(&f, p + 4 * i, 4);
            out[i] = (f == f && f < 3.0e38f && f > -3.0e38f) ? f : 0.0f;
        }
        return NXAUDIO_SUCCESS;
    }
    return NXAUDIO_ERROR_INVALID;
}
