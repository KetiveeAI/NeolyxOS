/*
 * NXAudio - output front end and the null, wavfile and neolyx backends
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxa_internal.h"
#include "nxaudio/nxaudio_output.h"

#define PUMP_FRAMES 512

/* ============ A queue that drains against the caller's clock ============
 * Shared by null and wavfile. It models a device that plays `rate` frames
 * per second: nothing is stored, only the fill level is tracked. */
typedef struct {
    uint32_t rate;
    uint32_t cap;           /* frames */
    uint32_t queued;        /* frames */
    uint64_t last_ms;
    uint32_t carry;         /* (elapsed ms * rate) mod 1000 left over from the last drain */
} paced_t;

static void paced_init(paced_t *p, uint32_t rate, uint32_t latency_ms, uint64_t now_ms) {
    uint64_t cap = (uint64_t)rate * latency_ms / 1000u;
    p->rate = rate;
    p->cap = cap < 64 ? 64 : (uint32_t)cap;
    p->queued = 0;
    p->last_ms = now_ms;
    p->carry = 0;
}

static void paced_drain(paced_t *p, uint64_t now_ms) {
    uint64_t dt, units, frames;
    if (now_ms <= p->last_ms) return;       /* a clock that steps back plays nothing */
    dt = now_ms - p->last_ms;
    p->last_ms = now_ms;
    if (dt > 3600000u) dt = 3600000u;       /* more than the queue can hold anyway */
    units = dt * p->rate + p->carry;
    frames = units / 1000u;
    p->carry = (uint32_t)(units % 1000u);
    if (frames >= p->queued) {
        /* Ran empty: a device does not play ahead, so the remainder is dropped. */
        p->queued = 0;
        p->carry = 0;
    } else {
        p->queued -= (uint32_t)frames;
    }
}

static size_t paced_accept(paced_t *p, size_t frames, uint64_t now_ms) {
    uint32_t room;
    paced_drain(p, now_ms);
    room = p->cap - p->queued;
    if (frames > room) frames = room;
    p->queued += (uint32_t)frames;
    return frames;
}

static nxaudio_error_t check_config(const nxaudio_output_config_t *c, uint32_t *latency) {
    if (!c) return NXAUDIO_ERROR_INVALID;
    if (c->sample_rate < 8000 || c->sample_rate > NXAUDIO_MAX_SAMPLE_RATE) return NXAUDIO_ERROR_INVALID;
    if (c->channels < 1 || c->channels > 2) return NXAUDIO_ERROR_INVALID;
    if (c->latency_ms > 2000) return NXAUDIO_ERROR_INVALID;
    *latency = c->latency_ms ? c->latency_ms : 100;
    return NXAUDIO_SUCCESS;
}

/* ============ null ============ */
static nxaudio_error_t null_open(void **state, const nxaudio_output_config_t *config, uint64_t now_ms) {
    paced_t *p;
    uint32_t latency;
    nxaudio_error_t err = check_config(config, &latency);
    if (err != NXAUDIO_SUCCESS || !state) return err != NXAUDIO_SUCCESS ? err : NXAUDIO_ERROR_INVALID;
    p = (paced_t *)nxa_calloc(1, sizeof *p);
    if (!p) return NXAUDIO_ERROR_NO_MEMORY;
    paced_init(p, config->sample_rate, latency, now_ms);
    *state = p;
    return NXAUDIO_SUCCESS;
}

static int64_t null_write(void *state, const float *pcm, size_t frames, uint64_t now_ms) {
    if (!state || (!pcm && frames)) return NXAUDIO_ERROR_INVALID;
    return (int64_t)paced_accept((paced_t *)state, frames, now_ms);
}

static int64_t null_queued(void *state, uint64_t now_ms) {
    paced_t *p = (paced_t *)state;
    if (!p) return NXAUDIO_ERROR_INVALID;
    paced_drain(p, now_ms);
    return p->queued;
}

static void null_close(void *state) {
    nxa_free(state);
}

static const nxaudio_backend_t g_null = { "null", null_open, null_write, null_queued, null_close };

const nxaudio_backend_t *nxaudio_backend_null(void) { return &g_null; }

/* ============ wavfile ============ */
#ifndef NXAUDIO_NO_STDIO
#include <stdio.h>

typedef struct {
    paced_t  paced;
    FILE    *f;
    uint32_t rate, ch;
    uint64_t data_bytes;
    int      failed;
} wavfile_t;

static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, v & 0xFFFF); put16(p + 2, v >> 16); }

static int wav_write_header(wavfile_t *w) {
    uint8_t h[44];
    uint32_t data = w->data_bytes > 0xFFFFFFFFu - 36u ? 0xFFFFFFFFu - 36u : (uint32_t)w->data_bytes;
    memcpy(h, "RIFF", 4); put32(h + 4, 36 + data); memcpy(h + 8, "WAVEfmt ", 8);
    put32(h + 16, 16); put16(h + 20, 1); put16(h + 22, w->ch);
    put32(h + 24, w->rate); put32(h + 28, w->rate * w->ch * 2); put16(h + 32, w->ch * 2); put16(h + 34, 16);
    memcpy(h + 36, "data", 4); put32(h + 40, data);
    return fwrite(h, 1, sizeof h, w->f) == sizeof h ? 0 : -1;
}

static nxaudio_error_t wavfile_open(void **state, const nxaudio_output_config_t *config, uint64_t now_ms) {
    wavfile_t *w;
    uint32_t latency;
    nxaudio_error_t err = check_config(config, &latency);
    if (err != NXAUDIO_SUCCESS) return err;
    if (!state || !config->path || !config->path[0]) return NXAUDIO_ERROR_INVALID;
    w = (wavfile_t *)nxa_calloc(1, sizeof *w);
    if (!w) return NXAUDIO_ERROR_NO_MEMORY;
    w->f = fopen(config->path, "wb");
    if (!w->f) { nxa_free(w); return NXAUDIO_ERROR_IO; }
    w->rate = config->sample_rate;
    w->ch = config->channels;
    paced_init(&w->paced, w->rate, latency, now_ms);
    if (wav_write_header(w) != 0) { fclose(w->f); nxa_free(w); return NXAUDIO_ERROR_IO; }
    *state = w;
    return NXAUDIO_SUCCESS;
}

static int64_t wavfile_write(void *state, const float *pcm, size_t frames, uint64_t now_ms) {
    wavfile_t *w = (wavfile_t *)state;
    int16_t s16[256];
    uint8_t bytes[512];
    size_t samples, done = 0;
    if (!w || (!pcm && frames)) return NXAUDIO_ERROR_INVALID;
    if (w->failed) return NXAUDIO_ERROR_IO;
    frames = paced_accept(&w->paced, frames, now_ms);
    samples = frames * w->ch;
    while (done < samples) {
        size_t n = samples - done;
        if (n > 256) n = 256;
        nxaudio_f32_to_s16(pcm + done, s16, n);
        for (size_t i = 0; i < n; i++) put16(bytes + 2 * i, (uint16_t)s16[i]);
        if (fwrite(bytes, 2, n, w->f) != n) { w->failed = 1; return NXAUDIO_ERROR_IO; }
        w->data_bytes += 2 * n;
        done += n;
    }
    return (int64_t)frames;
}

static int64_t wavfile_queued(void *state, uint64_t now_ms) {
    wavfile_t *w = (wavfile_t *)state;
    if (!w) return NXAUDIO_ERROR_INVALID;
    paced_drain(&w->paced, now_ms);
    return w->paced.queued;
}

static void wavfile_close(void *state) {
    wavfile_t *w = (wavfile_t *)state;
    if (!w) return;
    /* Go back and write the sizes now that they are known. A failure here
     * leaves a header that says "0 bytes"; readers then use the file size. */
    if (!w->failed && fseek(w->f, 0, SEEK_SET) == 0) (void)wav_write_header(w);
    fclose(w->f);
    nxa_free(w);
}

static const nxaudio_backend_t g_wavfile = { "wavfile", wavfile_open, wavfile_write, wavfile_queued, wavfile_close };

const nxaudio_backend_t *nxaudio_backend_wavfile(void) { return &g_wavfile; }
#else
const nxaudio_backend_t *nxaudio_backend_wavfile(void) { return NULL; }
#endif

/* ============ neolyx ============
 * The NeolyxOS sound device. There is nothing to call yet: the kernel
 * detects HDA and AC'97 controllers (kernel/src/drivers/audio/nxaudio_kdrv.c)
 * but cannot start a stream, and no syscall takes PCM from a process. The
 * missing kernel side is specified in docs/kernel/proposals/audio-out.md.
 * When it exists this backend opens the device with audio.open, writes into
 * its shared ring and reports the ring's fill level; until then every open
 * fails, so no app can believe it is playing sound. */
static nxaudio_error_t neolyx_open(void **state, const nxaudio_output_config_t *config, uint64_t now_ms) {
    (void)state; (void)config; (void)now_ms;
    return NXAUDIO_ERROR_NOT_AVAILABLE;
}

static int64_t neolyx_write(void *state, const float *pcm, size_t frames, uint64_t now_ms) {
    (void)state; (void)pcm; (void)frames; (void)now_ms;
    return NXAUDIO_ERROR_NOT_AVAILABLE;
}

static int64_t neolyx_queued(void *state, uint64_t now_ms) {
    (void)state; (void)now_ms;
    return NXAUDIO_ERROR_NOT_AVAILABLE;
}

static void neolyx_close(void *state) {
    (void)state;
}

static const nxaudio_backend_t g_neolyx = { "neolyx", neolyx_open, neolyx_write, neolyx_queued, neolyx_close };

const nxaudio_backend_t *nxaudio_backend_neolyx(void) { return &g_neolyx; }

/* ============ Front end ============ */
struct nxaudio_output {
    const nxaudio_backend_t *backend;
    void    *state;
    uint32_t rate, ch;
    uint32_t cap;               /* frames the queue holds */
    uint64_t written;
    uint64_t last_ms;
    uint32_t held_pos, held_len;    /* rendered frames in buf the device has not taken yet */
    float    buf[PUMP_FRAMES * 2];
};

nxaudio_error_t nxaudio_output_open(nxaudio_output_t **out, const nxaudio_backend_t *backend,
                                    const nxaudio_output_config_t *config, uint64_t now_ms) {
    nxaudio_output_t *o;
    nxaudio_error_t err;
    uint32_t latency;
    if (out) *out = NULL;
    if (!out || !backend || !backend->open || !backend->write || !backend->queued_frames || !backend->close)
        return NXAUDIO_ERROR_INVALID;
    err = check_config(config, &latency);
    if (err != NXAUDIO_SUCCESS) return err;
    o = (nxaudio_output_t *)nxa_calloc(1, sizeof *o);
    if (!o) return NXAUDIO_ERROR_NO_MEMORY;
    err = backend->open(&o->state, config, now_ms);
    if (err != NXAUDIO_SUCCESS) { nxa_free(o); return err; }
    o->backend = backend;
    o->rate = config->sample_rate;
    o->ch = config->channels;
    o->last_ms = now_ms;
    o->cap = (uint32_t)((uint64_t)config->sample_rate * latency / 1000u);
    if (o->cap < 64) o->cap = 64;
    *out = o;
    return NXAUDIO_SUCCESS;
}

void nxaudio_output_close(nxaudio_output_t *o) {
    if (!o) return;
    o->backend->close(o->state);
    nxa_free(o);
}

uint32_t nxaudio_output_sample_rate(const nxaudio_output_t *o) { return o ? o->rate : 0; }
uint32_t nxaudio_output_channels(const nxaudio_output_t *o) { return o ? o->ch : 0; }
uint64_t nxaudio_output_frames_written(const nxaudio_output_t *o) { return o ? o->written : 0; }

int64_t nxaudio_output_write(nxaudio_output_t *o, const float *pcm, size_t frames, uint64_t now_ms) {
    int64_t n;
    if (!o || (!pcm && frames)) return NXAUDIO_ERROR_INVALID;
    o->last_ms = now_ms;
    n = o->backend->write(o->state, pcm, frames, now_ms);
    if (n < 0) return n;
    if ((uint64_t)n > frames) return NXAUDIO_ERROR_IO;      /* a backend that claims more than it was given */
    o->written += (uint64_t)n;
    return n;
}

int64_t nxaudio_output_queued_frames(nxaudio_output_t *o, uint64_t now_ms) {
    int64_t q;
    if (!o) return NXAUDIO_ERROR_INVALID;
    o->last_ms = now_ms;
    q = o->backend->queued_frames(o->state, now_ms);
    return q < 0 ? q : q + (int64_t)(o->held_len - o->held_pos);
}

uint32_t nxaudio_output_queued_ms(nxaudio_output_t *o) {
    int64_t q;
    if (!o) return 0;
    q = nxaudio_output_queued_frames(o, o->last_ms);
    if (q <= 0) return 0;
    return (uint32_t)(((uint64_t)q * 1000u + o->rate / 2) / o->rate);
}

nxaudio_error_t nxaudio_output_pump(nxaudio_output_t *o, nxaudio_mixer_t *mixer, uint64_t now_ms) {
    if (!o || !mixer) return NXAUDIO_ERROR_INVALID;
    if (nxaudio_mixer_sample_rate(mixer) != o->rate || nxaudio_mixer_channels(mixer) != o->ch)
        return NXAUDIO_ERROR_INVALID;
    o->last_ms = now_ms;
    /* Each round renders at most what the queue has room for. A device that
     * takes less than that (a backend with a smaller queue than it was
     * configured for) leaves a remainder in buf; it goes out first on the
     * next round, so rendered audio is never thrown away. */
    for (uint32_t rounds = 0; rounds <= o->cap / PUMP_FRAMES + 2; rounds++) {
        int64_t n;
        if (o->held_pos == o->held_len) {
            int64_t q = o->backend->queued_frames(o->state, now_ms);
            size_t room;
            nxaudio_error_t err;
            if (q < 0) return (nxaudio_error_t)q;
            if ((uint64_t)q >= o->cap) break;
            room = o->cap - (size_t)q;
            if (room > PUMP_FRAMES) room = PUMP_FRAMES;
            err = nxaudio_mixer_render(mixer, o->buf, room);
            if (err != NXAUDIO_SUCCESS) return err;
            o->held_pos = 0;
            o->held_len = (uint32_t)room;
        }
        n = nxaudio_output_write(o, o->buf + (size_t)o->held_pos * o->ch, o->held_len - o->held_pos, now_ms);
        if (n < 0) return (nxaudio_error_t)n;
        o->held_pos += (uint32_t)n;
        if (o->held_pos < o->held_len) break;       /* the device is full */
    }
    return NXAUDIO_SUCCESS;
}
