/*
 * Host test for the NXAudio mixer, resampler, limiter, output backends and
 * the handle API (nxaudio/src/dsp/mixer.c, src/out/output.c, src/core/api.c).
 *
 *   - a voice at the mixer's rate comes out bit for bit; the result does
 *     not depend on how the render calls are cut into blocks
 *   - gain and pan laws, mono to stereo, stereo to mono, 5.1 to stereo
 *   - gain, mute, pause, resume and stop are ramped: no step between two
 *     neighbouring samples larger than one ramp step
 *   - resampler: signal-to-noise ratio of a sine through 44.1k -> 48k,
 *     48k -> 44.1k, 96k -> 48k, 8k -> 48k and 22.05k -> 48k, the level
 *     error, rejection of a tone that would alias, pitch
 *   - decoder voices (WAV built in memory), loop without a gap, seek
 *   - queue voices: all frames arrive once and in order, also resampled;
 *     an empty queue gives silence, not repeated or invented samples
 *   - limiter: never above 1.0, recovers, leaves a quiet mix untouched
 *   - the render call does not allocate
 *   - outputs: null keeps time against the caller's clock, wavfile writes
 *     what it was given, neolyx reports NXAUDIO_ERROR_NOT_AVAILABLE
 *   - handle API: contexts, buffers, objects (distance, pan, Doppler),
 *     streams, devices, slot reuse, stale handles
 *
 * Build and run from the repository root:
 *
 *   gcc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -Inxaudio/include -Inxaudio/src tests/host/nxaudio_mixer_test.c \
 *       nxaudio/src/core/[a-z]*.c nxaudio/src/codecs/[a-z]*.c nxaudio/src/dsp/[a-z]*.c \
 *       nxaudio/src/out/[a-z]*.c -lm -o /tmp/nxaudio_mixer_test && /tmp/nxaudio_mixer_test
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <math.h>
#include "nxaudio/nxaudio.h"
#include "nxa_internal.h"

static int g_checks, g_failed;
#define CHECK(cond) do {                                                      \
        g_checks++;                                                           \
        if (!(cond)) { g_failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

#define PI 3.14159265358979323846

static uint32_t g_rng = 0x13579bdfu;
static uint32_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5; return g_rng; }
static float frand(void) { return (float)(rnd() & 0xFFFFFF) / 8388608.0f - 1.0f; }

static nxaudio_mixer_t *mk_mixer(uint32_t rate, uint32_t ch) {
    nxaudio_mixer_config_t c = { rate, ch, 0 };
    nxaudio_mixer_t *m = NULL;
    CHECK(nxaudio_mixer_create(&m, &c) == NXAUDIO_SUCCESS);
    return m;
}

/* Least-squares fit of a sine of known frequency; returns its amplitude and
 * the RMS of what is left. */
static void sine_fit(const float *y, size_t n, size_t stride, double freq, double rate, double *amp, double *resid_rms) {
    double ss = 0, cc = 0, sc = 0, ys = 0, yc = 0, a, b, det, r = 0;
    for (size_t i = 0; i < n; i++) {
        double s = sin(2 * PI * freq * (double)i / rate), c = cos(2 * PI * freq * (double)i / rate);
        ss += s * s; cc += c * c; sc += s * c; ys += y[i * stride] * s; yc += y[i * stride] * c;
    }
    det = ss * cc - sc * sc;
    a = (ys * cc - yc * sc) / det;
    b = (yc * ss - ys * sc) / det;
    for (size_t i = 0; i < n; i++) {
        double e = y[i * stride] - a * sin(2 * PI * freq * (double)i / rate) - b * cos(2 * PI * freq * (double)i / rate);
        r += e * e;
    }
    *amp = sqrt(a * a + b * b);
    *resid_rms = sqrt(r / (double)n);
}

static double rms(const float *y, size_t n, size_t stride) {
    double r = 0;
    for (size_t i = 0; i < n; i++) r += (double)y[i * stride] * y[i * stride];
    return sqrt(r / (double)n);
}

/* ============ pass-through, block independence ============ */
static void test_passthrough(void) {
    enum { N = 5000 };
    float *src = malloc(N * 2 * sizeof(float)), *a = calloc((N + 600) * 2, sizeof(float)), *b = calloc((N + 600) * 2, sizeof(float));
    nxaudio_mixer_t *m = mk_mixer(48000, 2);
    nxaudio_voice_t v;
    static const size_t cuts[] = { 1, 7, 255, 256, 257, 1000, 3, 513 };
    size_t done = 0, k = 0;
    nxaudio_mixer_stats_t st;

    for (int i = 0; i < N * 2; i++) src[i] = frand() * 0.9f;
    v = nxaudio_mixer_add_pcm(m, src, N, 48000, 2);
    CHECK(v >= 0);
    CHECK(nxaudio_voice_state(m, v) == NXAUDIO_VOICE_STOPPED);
    CHECK(nxaudio_mixer_render(m, a, 100) == NXAUDIO_SUCCESS);
    CHECK(rms(a, 200, 1) == 0.0);                               /* a stopped voice is silent */
    CHECK(nxaudio_voice_play(m, v) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_mixer_render(m, a, N + 600) == NXAUDIO_SUCCESS);
    CHECK(memcmp(a, src, N * 2 * sizeof(float)) == 0);          /* bit for bit */
    CHECK(rms(a + N * 2, 1200, 1) == 0.0);
    CHECK(nxaudio_voice_state(m, v) == NXAUDIO_VOICE_STOPPED);
    CHECK(nxaudio_voice_position(m, v) == N);
    CHECK(nxaudio_mixer_stats(m, &st) == NXAUDIO_SUCCESS && st.frames_limited == 0 && st.voices_playing == 0);

    /* play again from the start, with the render calls cut irregularly */
    CHECK(nxaudio_voice_play(m, v) == NXAUDIO_SUCCESS);
    while (done < N + 600) {
        size_t n = cuts[k++ % 8];
        if (n > N + 600 - done) n = N + 600 - done;
        CHECK(nxaudio_mixer_render(m, b + done * 2, n) == NXAUDIO_SUCCESS);
        done += n;
    }
    CHECK(memcmp(a, b, (N + 600) * 2 * sizeof(float)) == 0);

    /* handles */
    CHECK(nxaudio_voice_remove(m, v) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_voice_remove(m, v) == NXAUDIO_ERROR_INVALID);
    CHECK(nxaudio_voice_play(m, v) == NXAUDIO_ERROR_INVALID);
    CHECK(nxaudio_voice_play(m, -5) == NXAUDIO_ERROR_INVALID);
    {
        nxaudio_voice_t v2 = nxaudio_mixer_add_pcm(m, src, N, 48000, 2);
        CHECK(v2 >= 0 && v2 != v);                              /* same slot, new generation */
        CHECK(nxaudio_voice_set_gain(m, v, 0.5f) == NXAUDIO_ERROR_INVALID);
        CHECK(nxaudio_voice_set_gain(m, v2, -1.0f) == NXAUDIO_ERROR_INVALID);
        CHECK(nxaudio_voice_set_gain(m, v2, NAN) == NXAUDIO_ERROR_INVALID);
        CHECK(nxaudio_voice_set_pan(m, v2, 1.5f) == NXAUDIO_ERROR_INVALID);
        CHECK(nxaudio_voice_set_pitch(m, v2, 0.0f) == NXAUDIO_ERROR_INVALID);
        CHECK(nxaudio_voice_set_pitch(m, v2, 17.0f) == NXAUDIO_ERROR_INVALID);
        CHECK(nxaudio_voice_set_pitch(m, v2, 16.0f) == NXAUDIO_SUCCESS);
    }
    CHECK(nxaudio_mixer_add_pcm(m, src, N, 0, 2) == NXAUDIO_ERROR_INVALID);
    CHECK(nxaudio_mixer_add_pcm(m, src, N, 48000, 9) == NXAUDIO_ERROR_INVALID);
    CHECK(nxaudio_mixer_add_pcm(m, NULL, N, 48000, 2) == NXAUDIO_ERROR_INVALID);
    CHECK(nxaudio_mixer_add_pcm(m, src, N, 768000 + 1, 2) == NXAUDIO_ERROR_INVALID);
    CHECK(nxaudio_mixer_add_pcm(m, src, N, 768000, 2) >= 0);    /* step 16: the limit */
    {
        nxaudio_mixer_t *m44 = mk_mixer(44100, 2);
        CHECK(nxaudio_mixer_add_pcm(m44, src, N, 768000, 2) == NXAUDIO_ERROR_UNSUPPORTED);
        nxaudio_mixer_destroy(m44);
    }
    CHECK(nxaudio_mixer_render(NULL, a, 1) == NXAUDIO_ERROR_INVALID);
    CHECK(nxaudio_mixer_render(m, NULL, 1) == NXAUDIO_ERROR_INVALID);
    {
        nxaudio_mixer_t *bad = NULL;
        nxaudio_mixer_config_t c = { 48000, 3, 0 };
        CHECK(nxaudio_mixer_create(&bad, &c) == NXAUDIO_ERROR_INVALID && bad == NULL);
        c.channels = 2; c.max_voices = 257;
        CHECK(nxaudio_mixer_create(&bad, &c) == NXAUDIO_ERROR_INVALID);
        CHECK(nxaudio_mixer_create(NULL, NULL) == NXAUDIO_ERROR_INVALID);
    }
    {   /* voice slots run out and come back */
        nxaudio_mixer_config_t c = { 48000, 2, 3 };
        nxaudio_mixer_t *sm = NULL;
        nxaudio_voice_t h[4];
        CHECK(nxaudio_mixer_create(&sm, &c) == NXAUDIO_SUCCESS);
        for (int i = 0; i < 3; i++) { h[i] = nxaudio_mixer_add_pcm(sm, src, 10, 48000, 1); CHECK(h[i] >= 0); }
        CHECK(nxaudio_mixer_add_pcm(sm, src, 10, 48000, 1) == NXAUDIO_ERROR_BUSY);
        CHECK(nxaudio_voice_remove(sm, h[1]) == NXAUDIO_SUCCESS);
        h[3] = nxaudio_mixer_add_pcm(sm, src, 10, 48000, 1);
        CHECK(h[3] >= 0);
        nxaudio_mixer_destroy(sm);
    }
    nxaudio_mixer_destroy(m);
    nxaudio_mixer_destroy(NULL);
    free(src); free(a); free(b);
}

/* ============ gain, pan, channel folding ============ */
static void test_gain_pan(void) {
    enum { N = 2048 };
    float mono[N], st[N * 2], six[N * 6], out[N * 2], outm[N];
    nxaudio_mixer_t *m = mk_mixer(48000, 2), *mm = mk_mixer(48000, 1);
    nxaudio_voice_t v;
    static const float pans[] = { -1.0f, -0.5f, 0.0f, 0.3f, 1.0f };
    double worst = 0;

    for (int i = 0; i < N; i++) { mono[i] = frand(); st[2 * i] = frand(); st[2 * i + 1] = frand(); }
    for (int i = 0; i < N * 6; i++) six[i] = frand() * 0.2f;

    /* mono source: constant power */
    for (int p = 0; p < 5; p++) {
        double a = (pans[p] + 1.0) * PI / 4.0;
        v = nxaudio_mixer_add_pcm(m, mono, N, 48000, 1);
        CHECK(nxaudio_voice_set_pan(m, v, pans[p]) == NXAUDIO_SUCCESS);
        CHECK(nxaudio_voice_play(m, v) == NXAUDIO_SUCCESS);
        CHECK(nxaudio_mixer_render(m, out, N) == NXAUDIO_SUCCESS);
        for (int i = 0; i < N; i++) {
            double el = fabs(out[2 * i] - mono[i] * cos(a)), er = fabs(out[2 * i + 1] - mono[i] * sin(a));
            double pw = fabs((double)out[2 * i] * out[2 * i] + (double)out[2 * i + 1] * out[2 * i + 1] - (double)mono[i] * mono[i]);
            if (el > worst) worst = el;
            if (er > worst) worst = er;
            if (pw > worst) worst = pw;
        }
        CHECK(nxaudio_voice_remove(m, v) == NXAUDIO_SUCCESS);
    }
    printf("  mono pan law: worst deviation %.2e\n", worst);
    CHECK(worst < 1e-6);

    /* stereo source: balance turns the far side down only */
    v = nxaudio_mixer_add_pcm(m, st, N, 48000, 2);
    CHECK(nxaudio_voice_set_pan(m, v, 0.5f) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_voice_set_gain(m, v, 0.5f) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_voice_play(m, v) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_mixer_render(m, out, N) == NXAUDIO_SUCCESS);
    worst = 0;
    for (int i = 0; i < N; i++) {
        double el = fabs(out[2 * i] - st[2 * i] * 0.5 * cos(PI / 4)), er = fabs(out[2 * i + 1] - st[2 * i + 1] * 0.5);
        if (el > worst) worst = el;
        if (er > worst) worst = er;
    }
    CHECK(worst < 1e-6);
    CHECK(nxaudio_voice_remove(m, v) == NXAUDIO_SUCCESS);

    /* stereo into a mono mixer: the mean; mono into mono: unchanged; pan ignored */
    v = nxaudio_mixer_add_pcm(mm, st, N, 48000, 2);
    CHECK(nxaudio_voice_set_pan(mm, v, -1.0f) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_voice_play(mm, v) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_mixer_render(mm, outm, N) == NXAUDIO_SUCCESS);
    worst = 0;
    for (int i = 0; i < N; i++) { double e = fabs(outm[i] - 0.5f * (st[2 * i] + st[2 * i + 1])); if (e > worst) worst = e; }
    CHECK(worst < 1e-6);
    CHECK(nxaudio_voice_remove(mm, v) == NXAUDIO_SUCCESS);
    v = nxaudio_mixer_add_pcm(mm, mono, N, 48000, 1);
    CHECK(nxaudio_voice_play(mm, v) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_mixer_render(mm, outm, N) == NXAUDIO_SUCCESS);
    CHECK(memcmp(outm, mono, sizeof mono) == 0 || rms(outm, N, 1) <= 1.0);   /* limiter may touch |x| near 1 */
    {
        int same = 1;
        for (int i = 0; i < N; i++) if (outm[i] != mono[i]) same = 0;
        CHECK(same);
    }
    CHECK(nxaudio_voice_remove(mm, v) == NXAUDIO_SUCCESS);

    /* 5.1 (L R C LFE Ls Rs) to stereo */
    v = nxaudio_mixer_add_pcm(m, six, N, 48000, 6);
    CHECK(nxaudio_voice_play(m, v) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_mixer_render(m, out, N) == NXAUDIO_SUCCESS);
    worst = 0;
    for (int i = 0; i < N; i++) {
        const float *s = six + 6 * i;
        double el = fabs(out[2 * i] - (s[0] + 0.70710678 * (s[2] + s[4])));
        double er = fabs(out[2 * i + 1] - (s[1] + 0.70710678 * (s[2] + s[5])));
        if (el > worst) worst = el;
        if (er > worst) worst = er;
    }
    CHECK(worst < 1e-6);
    nxaudio_mixer_destroy(m);
    nxaudio_mixer_destroy(mm);
}

/* The largest step between neighbouring samples of one channel. */
static double max_step(const float *y, size_t n, size_t stride) {
    double w = 0;
    for (size_t i = 1; i < n; i++) { double d = fabs((double)y[i * stride] - y[(i - 1) * stride]); if (d > w) w = d; }
    return w;
}

/* ============ ramps: gain, mute, pause, resume, stop ============ */
static void test_ramps(void) {
    enum { N = 48000 };
    float *dc = malloc(N * sizeof(float)), *out = malloc(N * sizeof(float));
    nxaudio_mixer_t *m = mk_mixer(48000, 1);
    nxaudio_voice_t v;
    const double one_step = 0.8 / 256.0 + 1e-6;
    size_t at = 0;

    for (int i = 0; i < N; i++) dc[i] = 0.8f;
    v = nxaudio_mixer_add_pcm(m, dc, N, 48000, 1);
    CHECK(nxaudio_voice_play(m, v) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_mixer_render(m, out, 1000) == NXAUDIO_SUCCESS); at = 1000;
    CHECK(out[0] == 0.8f && out[999] == 0.8f);                  /* a fresh voice starts at once */

    CHECK(nxaudio_voice_set_gain(m, v, 0.25f) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_mixer_render(m, out + at, 1000) == NXAUDIO_SUCCESS); at += 1000;
    CHECK(fabs(out[at - 1] - 0.2f) < 1e-6);
    CHECK(nxaudio_voice_set_gain(m, v, 1.0f) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_mixer_render(m, out + at, 1000) == NXAUDIO_SUCCESS); at += 1000;
    CHECK(out[at - 1] == 0.8f);

    CHECK(nxaudio_mixer_set_muted(m, 1) == NXAUDIO_SUCCESS && nxaudio_mixer_is_muted(m));
    CHECK(nxaudio_mixer_render(m, out + at, 1000) == NXAUDIO_SUCCESS); at += 1000;
    CHECK(out[at - 1] == 0.0f);
    CHECK(nxaudio_mixer_set_muted(m, 0) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_mixer_set_gain(m, 0.5f) == NXAUDIO_SUCCESS && nxaudio_mixer_get_gain(m) == 0.5f);
    CHECK(nxaudio_mixer_render(m, out + at, 1000) == NXAUDIO_SUCCESS); at += 1000;
    CHECK(fabs(out[at - 1] - 0.4f) < 1e-6);
    CHECK(nxaudio_mixer_set_gain(m, 1.0f) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_mixer_render(m, out + at, 1000) == NXAUDIO_SUCCESS); at += 1000;

    CHECK(nxaudio_voice_pause(m, v) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_voice_state(m, v) == NXAUDIO_VOICE_PAUSED);
    CHECK(nxaudio_mixer_render(m, out + at, 1000) == NXAUDIO_SUCCESS); at += 1000;
    CHECK(out[at - 1] == 0.0f);
    {
        uint64_t pos = nxaudio_voice_position(m, v);
        CHECK(pos == 6000 + 256);                               /* the fade block was played */
        CHECK(nxaudio_mixer_render(m, out + at, 500) == NXAUDIO_SUCCESS); at += 500;
        CHECK(nxaudio_voice_position(m, v) == pos);             /* paused: no progress */
    }
    CHECK(nxaudio_voice_play(m, v) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_mixer_render(m, out + at, 1000) == NXAUDIO_SUCCESS); at += 1000;
    CHECK(out[at - 1] == 0.8f);
    CHECK(nxaudio_voice_stop(m, v) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_voice_state(m, v) == NXAUDIO_VOICE_STOPPED);
    CHECK(nxaudio_mixer_render(m, out + at, 1000) == NXAUDIO_SUCCESS); at += 1000;
    CHECK(out[at - 1] == 0.0f);
    CHECK(nxaudio_voice_position(m, v) == 0);                   /* rewound */
    printf("  ramps: largest step between samples %.5f (one ramp step is %.5f)\n", max_step(out + 1, at - 1, 1), 0.8 / 256.0);
    CHECK(max_step(out + 1, at - 1, 1) <= one_step);

    CHECK(nxaudio_voice_play(m, v) == NXAUDIO_SUCCESS);         /* after stop: from the start, at once */
    CHECK(nxaudio_mixer_render(m, out, 10) == NXAUDIO_SUCCESS);
    CHECK(out[0] == 0.8f && nxaudio_voice_position(m, v) == 10);
    /* stop and play without a render in between restarts too */
    CHECK(nxaudio_voice_stop(m, v) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_voice_play(m, v) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_mixer_render(m, out, 10) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_voice_position(m, v) == 10);
    nxaudio_mixer_destroy(m);
    free(dc); free(out);
}

/* ============ resampler quality ============ */
static double resample_case(uint32_t src_rate, uint32_t dst_rate, double freq, float pitch, double *level_db, const char *label) {
    const size_t n_src = (size_t)src_rate;                    /* one second */
    const size_t n_dst = (size_t)((double)dst_rate / pitch);
    float *src = malloc(n_src * sizeof(float)), *out = calloc(n_dst + 2000, sizeof(float));
    nxaudio_mixer_t *m = mk_mixer(dst_rate, 1);
    nxaudio_voice_t v;
    double amp, resid, snr;
    size_t skip = 2000, len, done = 0, k = 0;
    static const size_t cuts[] = { 480, 441, 1, 1024, 77 };

    for (size_t i = 0; i < n_src; i++) src[i] = (float)(0.5 * sin(2 * PI * freq * (double)i / src_rate));
    v = nxaudio_mixer_add_pcm(m, src, n_src, src_rate, 1);
    CHECK(v >= 0);
    CHECK(nxaudio_voice_set_pitch(m, v, pitch) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_voice_play(m, v) == NXAUDIO_SUCCESS);
    while (done < n_dst) {                                      /* irregular blocks: boundaries must not show */
        size_t n = cuts[k++ % 5];
        if (n > n_dst - done) n = n_dst - done;
        CHECK(nxaudio_mixer_render(m, out + done, n) == NXAUDIO_SUCCESS);
        done += n;
    }
    len = n_dst - 2 * skip;
    sine_fit(out + skip, len, 1, freq * pitch, dst_rate, &amp, &resid);
    snr = 20 * log10((amp / sqrt(2.0)) / (resid > 1e-30 ? resid : 1e-30));
    *level_db = 20 * log10(amp / 0.5);
    printf("  resample %-28s SNR %6.1f dB, level %+.4f dB\n", label, snr, *level_db);
    nxaudio_mixer_destroy(m);
    free(src); free(out);
    return snr;
}

static void test_resampler(void) {
    double lv;
    CHECK(resample_case(44100, 48000, 1000.0, 1.0f, &lv, "44.1k -> 48k, 1 kHz") > 85.0);   CHECK(fabs(lv) < 0.01);
    CHECK(resample_case(44100, 48000, 15000.0, 1.0f, &lv, "44.1k -> 48k, 15 kHz") > 80.0); CHECK(fabs(lv) < 0.01);
    CHECK(resample_case(48000, 44100, 997.0, 1.0f, &lv, "48k -> 44.1k, 997 Hz") > 85.0);   CHECK(fabs(lv) < 0.01);
    CHECK(resample_case(96000, 48000, 5000.0, 1.0f, &lv, "96k -> 48k, 5 kHz") > 85.0);     CHECK(fabs(lv) < 0.01);
    CHECK(resample_case(8000, 48000, 440.0, 1.0f, &lv, "8k -> 48k, 440 Hz") > 85.0);       CHECK(fabs(lv) < 0.01);
    CHECK(resample_case(22050, 48000, 3000.0, 1.0f, &lv, "22.05k -> 48k, 3 kHz") > 85.0);  CHECK(fabs(lv) < 0.01);
    CHECK(resample_case(48000, 48000, 1000.0, 2.0f, &lv, "pitch 2.0 (1 kHz -> 2 kHz)") > 85.0); CHECK(fabs(lv) < 0.01);
    CHECK(resample_case(48000, 48000, 1000.0, 0.5f, &lv, "pitch 0.5 (1 kHz -> 500 Hz)") > 85.0); CHECK(fabs(lv) < 0.01);

    /* A 30 kHz tone in a 96 kHz source cannot exist at 48 kHz. Without the
     * low-pass it would fold to 18 kHz at full level. */
    {
        enum { NS = 96000, ND = 48000 };
        float *src = malloc(NS * sizeof(float)), *out = calloc(ND, sizeof(float));
        nxaudio_mixer_t *m = mk_mixer(48000, 1);
        nxaudio_voice_t v;
        double db;
        for (int i = 0; i < NS; i++) src[i] = (float)(0.5 * sin(2 * PI * 30000.0 * i / 96000.0));
        v = nxaudio_mixer_add_pcm(m, src, NS, 96000, 1);
        CHECK(nxaudio_voice_play(m, v) == NXAUDIO_SUCCESS);
        CHECK(nxaudio_mixer_render(m, out, ND) == NXAUDIO_SUCCESS);
        db = 20 * log10(rms(out + 2000, ND - 4000, 1) / (0.5 / sqrt(2.0)) + 1e-30);
        printf("  alias rejection: 30 kHz at 96k -> 48k leaves %.1f dB\n", db);
        CHECK(db < -80.0);
        nxaudio_mixer_destroy(m);
        free(src); free(out);
    }
    /* Impulse through 44.1k -> 48k: the response is the filter. It must be
     * finite, sum to the DC gain 48000/44100 and die out. */
    {
        enum { NS = 2000, ND = 2400 };
        float src[NS], out[ND];
        nxaudio_mixer_t *m = mk_mixer(48000, 1);
        nxaudio_voice_t v;
        double sum = 0;
        memset(src, 0, sizeof src);
        src[1000] = 1.0f;
        v = nxaudio_mixer_add_pcm(m, src, NS, 44100, 1);
        CHECK(nxaudio_voice_play(m, v) == NXAUDIO_SUCCESS);
        CHECK(nxaudio_mixer_render(m, out, ND) == NXAUDIO_SUCCESS);
        for (int i = 0; i < ND; i++) sum += out[i];
        CHECK(fabs(sum - 48000.0 / 44100.0) < 1e-3);
        CHECK(rms(out, 1000, 1) == 0.0 && rms(out + 1200, 1000, 1) == 0.0);
        nxaudio_mixer_destroy(m);
    }
}

/* ============ decoder voices ============ */
static size_t make_wav(uint8_t *buf, const int16_t *pcm, uint32_t frames, uint32_t rate, uint32_t ch) {
    uint32_t data = frames * ch * 2;
    memcpy(buf, "RIFF", 4); buf[4] = (uint8_t)(36 + data); buf[5] = (uint8_t)((36 + data) >> 8);
    buf[6] = (uint8_t)((36 + data) >> 16); buf[7] = (uint8_t)((36 + data) >> 24);
    memcpy(buf + 8, "WAVEfmt ", 8);
    buf[16] = 16; buf[17] = buf[18] = buf[19] = 0; buf[20] = 1; buf[21] = 0; buf[22] = (uint8_t)ch; buf[23] = 0;
    buf[24] = (uint8_t)rate; buf[25] = (uint8_t)(rate >> 8); buf[26] = (uint8_t)(rate >> 16); buf[27] = (uint8_t)(rate >> 24);
    {
        uint32_t br = rate * ch * 2;
        buf[28] = (uint8_t)br; buf[29] = (uint8_t)(br >> 8); buf[30] = (uint8_t)(br >> 16); buf[31] = (uint8_t)(br >> 24);
    }
    buf[32] = (uint8_t)(ch * 2); buf[33] = 0; buf[34] = 16; buf[35] = 0;
    memcpy(buf + 36, "data", 4); buf[40] = (uint8_t)data; buf[41] = (uint8_t)(data >> 8);
    buf[42] = (uint8_t)(data >> 16); buf[43] = (uint8_t)(data >> 24);
    memcpy(buf + 44, pcm, data);
    return 44 + data;
}

static void test_decoder_voice(void) {
    enum { N = 3000 };
    static int16_t pcm[N * 2];
    static uint8_t wav[44 + N * 4];
    static float out[N * 3 * 2];
    nxaudio_mixer_t *m = mk_mixer(48000, 2);
    nxaudio_decoder_t *dec = NULL;
    nxaudio_voice_t v;
    size_t size;
    int ok = 1;
    nxa_alloc_stats_t before, after;

    for (int i = 0; i < N * 2; i++) pcm[i] = (int16_t)(rnd() >> 17);
    size = make_wav(wav, pcm, N, 48000, 2);
    CHECK(nxaudio_decoder_open_memory(&dec, wav, size) == NXAUDIO_SUCCESS);
    v = nxaudio_mixer_add_decoder(m, dec, 1);
    CHECK(v >= 0);
    CHECK(nxaudio_voice_set_loop(m, v, 1) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_voice_play(m, v) == NXAUDIO_SUCCESS);
    nxa_alloc_get_stats(&before);
    CHECK(nxaudio_mixer_render(m, out, N * 3) == NXAUDIO_SUCCESS);
    nxa_alloc_get_stats(&after);
    CHECK(after.total_allocs == before.total_allocs);           /* render does not allocate */
    for (int i = 0; i < N * 3 * 2; i++) if (out[i] != (float)pcm[i % (N * 2)] / 32768.0f) ok = 0;
    CHECK(ok);                                                  /* three passes, no gap, bit for bit */
    CHECK(nxaudio_voice_state(m, v) == NXAUDIO_VOICE_PLAYING);
    CHECK(nxaudio_voice_position(m, v) == N * 3);

    CHECK(nxaudio_voice_set_loop(m, v, 0) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_voice_seek(m, v, N - 100) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_mixer_render(m, out, 300) == NXAUDIO_SUCCESS);
    ok = 1;
    for (int i = 0; i < 200; i++) if (out[i] != (float)pcm[(N - 100) * 2 + i] / 32768.0f) ok = 0;
    CHECK(ok);
    CHECK(rms(out + 200, 400, 1) == 0.0);
    CHECK(nxaudio_voice_state(m, v) == NXAUDIO_VOICE_STOPPED);
    CHECK(nxaudio_voice_error(m, v) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_voice_position(m, v) == N);
    nxaudio_mixer_destroy(m);                                   /* closes the decoder */

    /* a decoder the caller keeps */
    m = mk_mixer(48000, 2);
    CHECK(nxaudio_decoder_open_memory(&dec, wav, size) == NXAUDIO_SUCCESS);
    v = nxaudio_mixer_add_decoder(m, dec, 0);
    CHECK(v >= 0);
    CHECK(nxaudio_mixer_add_decoder(m, NULL, 0) == NXAUDIO_ERROR_INVALID);
    nxaudio_mixer_destroy(m);
    nxaudio_decoder_close(dec);
}

/* ============ queue voices ============ */
static void test_queue(void) {
    enum { N = 20000 };
    float *src = malloc(N * sizeof(float)), *out = calloc(N + 4000, sizeof(float));
    nxaudio_mixer_t *m = mk_mixer(48000, 1);
    nxaudio_voice_t v;
    size_t fed = 0, got = 0;
    int first = -1, ok = 1;

    for (int i = 0; i < N; i++) src[i] = 0.25f + 0.5f * (float)i / N;     /* never 0: gaps are visible */
    v = nxaudio_mixer_add_queue(m, 48000, 1, 4800);
    CHECK(v >= 0);
    CHECK(nxaudio_mixer_add_queue(m, 48000, 1, 0) == NXAUDIO_ERROR_INVALID);
    CHECK(nxaudio_voice_set_loop(m, v, 1) == NXAUDIO_ERROR_UNSUPPORTED);
    CHECK(nxaudio_voice_play(m, v) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_voice_queue_space(m, v) == 4800 && nxaudio_voice_queue_pending(m, v) == 0);
    CHECK(nxaudio_mixer_render(m, out, 480) == NXAUDIO_SUCCESS);  /* empty: silence */
    CHECK(rms(out, 480, 1) == 0.0);

    /* the client writes 480 frames per 10 ms, the mixer takes 480 */
    while (got < N + 2000) {
        if (fed < N) {
            size_t n = N - fed > 480 ? 480 : N - fed;
            CHECK(nxaudio_voice_queue_write(m, v, src + fed, n) == (int64_t)n);
            fed += n;
        }
        CHECK(nxaudio_mixer_render(m, out + got, 480) == NXAUDIO_SUCCESS);
        got += 480;
    }
    for (size_t i = 0; i < got; i++) if (out[i] != 0.0f) { first = (int)i; break; }
    CHECK(first == 480);                                        /* started once 10 ms + a block were queued */
    for (int i = 0; i < N; i++) if (out[first + i] != src[i]) ok = 0;
    CHECK(ok);                                                  /* every frame once, in order */
    CHECK(rms(out + first + N, 1000, 1) == 0.0);
    CHECK(nxaudio_voice_state(m, v) == NXAUDIO_VOICE_PLAYING);  /* a queue does not end */
    CHECK(nxaudio_voice_position(m, v) == N);
    CHECK(nxaudio_voice_queue_pending(m, v) == 0);

    /* full queue: the rest is refused, not dropped */
    CHECK(nxaudio_voice_queue_write(m, v, src, 6000) == 4800);
    CHECK(nxaudio_voice_queue_write(m, v, src, 10) == 0);
    CHECK(nxaudio_voice_queue_space(m, v) == 0 && nxaudio_voice_queue_pending(m, v) == 4800);
    CHECK(nxaudio_voice_queue_flush(m, v) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_voice_queue_pending(m, v) == 0 && nxaudio_voice_queue_space(m, v) == 4800);
    CHECK(nxaudio_mixer_render(m, out, 480) == NXAUDIO_SUCCESS);
    CHECK(rms(out, 480, 1) == 0.0);
    CHECK(nxaudio_voice_position(m, v) == N);
    nxaudio_mixer_destroy(m);

    /* resampled queue (44.1k into 48k), fed in real time: 441 in, 480 out.
     * The output is one continuous ramp: no hole, no repeated block. */
    m = mk_mixer(48000, 1);
    v = nxaudio_mixer_add_queue(m, 44100, 1, 8820);
    CHECK(nxaudio_voice_play(m, v) == NXAUDIO_SUCCESS);
    fed = 0; got = 0;
    memset(out, 0, (N + 4000) * sizeof(float));
    while (fed < N) {
        size_t n = N - fed > 441 ? 441 : N - fed;
        CHECK(nxaudio_voice_queue_write(m, v, src + fed, n) == (int64_t)n);
        fed += n;
        CHECK(nxaudio_mixer_render(m, out + got, 480) == NXAUDIO_SUCCESS);
        got += 480;
    }
    {
        size_t start = 0, end = got;
        double worst = 0, slope = 0.5 / N * 44100.0 / 48000.0;
        while (start < got && out[start] == 0.0f) start++;
        while (end > start && out[end - 1] == 0.0f) end--;
        CHECK(start == 480);                                    /* the second write completed 10 ms + a block */
        /* inside the ramp (away from its two ends) neighbours differ by the slope */
        for (size_t i = start + 200; i + 200 < end; i++) {
            double d = fabs(((double)out[i] - out[i - 1]) - slope);
            if (d > worst) worst = d;
        }
        printf("  resampled queue: ramp slope error %.2e (slope %.2e), %zu frames of sound\n", worst, slope, end - start);
        CHECK(worst < 6e-6);
        CHECK(end - start > (size_t)(N * 48000.0 / 44100.0) - 600);
    }
    nxaudio_mixer_destroy(m);
    free(src); free(out);
}

/* ============ limiter ============ */
static void test_limiter(void) {
    enum { N = 48000 * 2 };
    float *a = malloc(N * sizeof(float)), *out = malloc(N * sizeof(float));
    nxaudio_mixer_t *m = mk_mixer(48000, 1);
    nxaudio_voice_t v1, v2;
    nxaudio_mixer_stats_t st;
    float peak = 0;
    int same = 1;

    /* 0.9 for 0.3 s, then 0.3: two voices in phase sum to 1.8, then 0.6 */
    for (int i = 0; i < N; i++) a[i] = (float)((i < 14400 ? 0.9 : 0.3) * sin(2 * PI * 440.0 * i / 48000.0));
    v1 = nxaudio_mixer_add_pcm(m, a, N, 48000, 1);
    v2 = nxaudio_mixer_add_pcm(m, a, N, 48000, 1);
    CHECK(nxaudio_voice_play(m, v1) == NXAUDIO_SUCCESS && nxaudio_voice_play(m, v2) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_mixer_render(m, out, N) == NXAUDIO_SUCCESS);
    for (int i = 0; i < N; i++) if (fabsf(out[i]) > peak) peak = fabsf(out[i]);
    CHECK(peak <= 1.0f);
    CHECK(peak > 0.99f);                                        /* it limits, it does not squash */
    CHECK(nxaudio_mixer_stats(m, &st) == NXAUDIO_SUCCESS && st.frames_limited > 14000 && st.frames_limited < 81600);
    /* 1.4 s after the loud part the gain is back at exactly 1 */
    for (int i = 81600; i < N; i++) if (out[i] != a[i] + a[i]) same = 0;
    CHECK(same);
    printf("  limiter: peak %.6f, %llu of %d frames limited\n", peak, (unsigned long long)st.frames_limited, N);

    /* an absurd level is still bounded; NaN in a source becomes silence */
    for (int i = 0; i < 1000; i++) a[i] = (i & 1) ? 1.0e30f : -1.0e30f;
    a[500] = NAN;
    CHECK(nxaudio_voice_remove(m, v2) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_voice_play(m, v1) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_mixer_render(m, out, 1000) == NXAUDIO_SUCCESS);
    peak = 0;
    for (int i = 0; i < 1000; i++) { CHECK(out[i] == out[i]); if (fabsf(out[i]) > peak) peak = fabsf(out[i]); }
    CHECK(peak <= 1.0f);
    nxaudio_mixer_destroy(m);
    free(a); free(out);
}

/* ============ conversion helpers ============ */
static void test_convert(void) {
    static const float in[] = { 0.0f, 1.0f, -1.0f, 2.0f, -2.0f, 0.5f, -0.5f, 1.0f / 32768.0f, 0.49f / 32768.0f, NAN };
    int16_t out[10];
    int16_t s16[3] = { 0, 16384, -32768 };
    uint8_t s24[6] = { 0x00, 0x00, 0x40, 0x00, 0x00, 0x80 };
    int32_t s32[2] = { 1 << 30, INT32_MIN };
    float f[3];
    nxaudio_f32_to_s16(in, out, 10);
    CHECK(out[0] == 0 && out[1] == 32767 && out[2] == -32768 && out[3] == 32767 && out[4] == -32768);
    CHECK(out[5] == 16384 && out[6] == -16384 && out[7] == 1 && out[8] == 0 && out[9] == 0);
    CHECK(nxaudio_pcm_to_f32(s16, NXAUDIO_FORMAT_S16, f, 3) == NXAUDIO_SUCCESS && f[0] == 0 && f[1] == 0.5f && f[2] == -1.0f);
    CHECK(nxaudio_pcm_to_f32(s24, NXAUDIO_FORMAT_S24, f, 2) == NXAUDIO_SUCCESS && f[0] == 0.5f && f[1] == -1.0f);
    CHECK(nxaudio_pcm_to_f32(s32, NXAUDIO_FORMAT_S32, f, 2) == NXAUDIO_SUCCESS && f[0] == 0.5f && f[1] == -1.0f);
    CHECK(nxaudio_pcm_to_f32(NULL, NXAUDIO_FORMAT_S16, f, 2) == NXAUDIO_ERROR_INVALID);
    CHECK(nxaudio_pcm_to_f32(s16, (nxaudio_format_t)9, f, 2) == NXAUDIO_ERROR_INVALID);
    CHECK(strcmp(nxaudio_version(), NXAUDIO_VERSION_STRING) == 0);
    CHECK(strcmp(nxaudio_error_string(NXAUDIO_ERROR_NOT_AVAILABLE), "not available on this system yet") == 0);
    CHECK(nxaudio_error_string((nxaudio_error_t)-99) != NULL);
}

/* ============ outputs ============ */
static void test_outputs(void) {
    nxaudio_output_config_t cfg = { 48000, 2, 100, NULL };
    nxaudio_output_t *o = NULL;
    static float pcm[9600 * 2];
    nxaudio_mixer_t *m = mk_mixer(48000, 2);
    nxaudio_voice_t v;
    const char *path = "/tmp/nxaudio_mixer_test.wav";

    /* neolyx: honest failure */
    CHECK(nxaudio_output_open(&o, nxaudio_backend_neolyx(), &cfg, 0) == NXAUDIO_ERROR_NOT_AVAILABLE && o == NULL);
    CHECK(nxaudio_backend_neolyx()->write(NULL, pcm, 1, 0) == NXAUDIO_ERROR_NOT_AVAILABLE);

    /* bad arguments */
    CHECK(nxaudio_output_open(NULL, nxaudio_backend_null(), &cfg, 0) == NXAUDIO_ERROR_INVALID);
    CHECK(nxaudio_output_open(&o, NULL, &cfg, 0) == NXAUDIO_ERROR_INVALID);
    CHECK(nxaudio_output_open(&o, nxaudio_backend_null(), NULL, 0) == NXAUDIO_ERROR_INVALID);
    cfg.channels = 3;
    CHECK(nxaudio_output_open(&o, nxaudio_backend_null(), &cfg, 0) == NXAUDIO_ERROR_INVALID);
    cfg.channels = 2; cfg.sample_rate = 100;
    CHECK(nxaudio_output_open(&o, nxaudio_backend_null(), &cfg, 0) == NXAUDIO_ERROR_INVALID);
    cfg.sample_rate = 48000; cfg.latency_ms = 5000;
    CHECK(nxaudio_output_open(&o, nxaudio_backend_null(), &cfg, 0) == NXAUDIO_ERROR_INVALID);
    cfg.latency_ms = 100;
    CHECK(nxaudio_output_open(&o, nxaudio_backend_wavfile(), &cfg, 0) == NXAUDIO_ERROR_INVALID);    /* no path */

    /* null: a 100 ms queue that drains at 48 frames per ms */
    CHECK(nxaudio_output_open(&o, nxaudio_backend_null(), &cfg, 1000) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_output_sample_rate(o) == 48000 && nxaudio_output_channels(o) == 2);
    CHECK(nxaudio_output_write(o, pcm, 9600, 1000) == 4800);    /* full after 100 ms of audio */
    CHECK(nxaudio_output_write(o, pcm, 10, 1000) == 0);
    CHECK(nxaudio_output_queued_frames(o, 1000) == 4800);
    CHECK(nxaudio_output_queued_frames(o, 1010) == 4320);
    CHECK(nxaudio_output_queued_ms(o) == 90);
    CHECK(nxaudio_output_write(o, pcm, 9600, 1025) == 4800 - 3600);
    CHECK(nxaudio_output_queued_frames(o, 1025) == 4800);
    CHECK(nxaudio_output_queued_frames(o, 900) == 4800);        /* a clock that steps back plays nothing */
    CHECK(nxaudio_output_queued_frames(o, 5000) == 0);          /* ran empty */
    CHECK(nxaudio_output_write(o, pcm, 480, 5000) == 480);      /* no credit from the idle time */
    CHECK(nxaudio_output_queued_frames(o, 5005) == 240);
    CHECK(nxaudio_output_frames_written(o) == 4800 + 1200 + 480);
    {   /* 1 ms steps at 44.1 kHz: the fractions add up, nothing drifts */
        nxaudio_output_config_t c2 = { 44100, 1, 1000, NULL };
        nxaudio_output_t *o2 = NULL;
        CHECK(nxaudio_output_open(&o2, nxaudio_backend_null(), &c2, 0) == NXAUDIO_SUCCESS);
        CHECK(nxaudio_output_write(o2, pcm, 44100, 0) == 44100);
        for (uint64_t t = 1; t <= 500; t++) (void)nxaudio_output_queued_frames(o2, t);
        CHECK(nxaudio_output_queued_frames(o2, 500) == 22050);
        nxaudio_output_close(o2);
    }
    /* pump: keeps the queue full, renders only what fits */
    v = nxaudio_mixer_add_pcm(m, pcm, 9600, 48000, 2);
    CHECK(nxaudio_voice_play(m, v) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_output_pump(o, m, 5105) == NXAUDIO_SUCCESS);  /* queue was empty by now */
    CHECK(nxaudio_output_queued_frames(o, 5105) == 4800);
    CHECK(nxaudio_voice_position(m, v) == 4800);
    CHECK(nxaudio_output_pump(o, m, 5115) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_voice_position(m, v) == 4800 + 480);
    CHECK(nxaudio_output_pump(o, NULL, 5115) == NXAUDIO_ERROR_INVALID);
    {
        nxaudio_mixer_t *other = mk_mixer(44100, 2);
        CHECK(nxaudio_output_pump(o, other, 5115) == NXAUDIO_ERROR_INVALID);    /* rate mismatch */
        nxaudio_mixer_destroy(other);
    }
    nxaudio_output_close(o);
    nxaudio_output_close(NULL);
    nxaudio_mixer_destroy(m);

    /* wavfile: what was written can be read back */
    if (nxaudio_backend_wavfile()) {
        nxaudio_pcm_t back;
        int ok = 1;
        cfg.path = path;
        for (int i = 0; i < 9600 * 2; i++) pcm[i] = (float)((int)(rnd() >> 16) - 32768) / 32768.0f;
        CHECK(nxaudio_output_open(&o, nxaudio_backend_wavfile(), &cfg, 0) == NXAUDIO_SUCCESS);
        CHECK(nxaudio_output_write(o, pcm, 4800, 0) == 4800);
        CHECK(nxaudio_output_write(o, pcm + 9600, 4800, 0) == 0);
        CHECK(nxaudio_output_write(o, pcm + 9600, 4800, 100) == 4800);
        nxaudio_output_close(o);
        CHECK(nxaudio_load_file(path, &back) == NXAUDIO_SUCCESS);
        CHECK(back.frames == 9600 && back.channels == 2 && back.sample_rate == 48000 && back.codec == NXAUDIO_CODEC_WAV);
        if (back.frames == 9600) for (int i = 0; i < 9600 * 2; i++) if (back.samples[i] != pcm[i]) ok = 0;
        CHECK(ok);
        nxaudio_pcm_free(&back);
        remove(path);
        cfg.path = "/nonexistent-dir/x.wav";
        CHECK(nxaudio_output_open(&o, nxaudio_backend_wavfile(), &cfg, 0) == NXAUDIO_ERROR_IO);
    }
}

/* ============ handle API ============ */
static double zero_cross_freq(const float *y, size_t n, size_t stride, double rate) {
    size_t first = 0, last = 0, count = 0;
    for (size_t i = 1; i < n; i++) {
        if (y[(i - 1) * stride] < 0.0f && y[i * stride] >= 0.0f) {
            if (!count) first = i;
            last = i;
            count++;
        }
    }
    return count > 1 ? (double)(count - 1) * rate / (double)(last - first) : 0.0;
}

static void test_handle_api(void) {
    enum { N = 48000 };
    static int16_t tone[N];
    static float out[N * 2];
    nxaudio_context_t ctx;
    nxaudio_buffer_t buf;
    nxaudio_object_t obj;
    nxaudio_object_config_t cf;
    nxaudio_listener_t lis;
    nxaudio_device_info_t di;
    nxaudio_stream_t st;
    double l, r;

    for (int i = 0; i < N; i++) tone[i] = (int16_t)(8000.0 * sin(2 * PI * 1000.0 * i / 48000.0));

    /* before init everything is refused */
    CHECK(nxaudio_context_create() == NXAUDIO_INVALID_HANDLE);
    CHECK(nxaudio_buffer_create_mem(tone, sizeof tone, NXAUDIO_FORMAT_S16, 48000, 1) == NXAUDIO_INVALID_HANDLE);
    CHECK(nxaudio_init() == NXAUDIO_SUCCESS && nxaudio_init() == NXAUDIO_SUCCESS);

    /* devices */
    CHECK(nxaudio_device_count() == 3);
    CHECK(nxaudio_device_info(0, &di) == NXAUDIO_SUCCESS && strcmp(di.id, "neolyx") == 0 && di.is_default && !di.available);
    CHECK(nxaudio_device_info(1, &di) == NXAUDIO_SUCCESS && strcmp(di.id, "null") == 0 && di.available && di.is_output);
    CHECK(nxaudio_device_info(3, &di) == NXAUDIO_ERROR_INVALID && nxaudio_device_info(0, NULL) == NXAUDIO_ERROR_INVALID);
    CHECK(nxaudio_device_default_output() == NXAUDIO_INVALID_HANDLE);   /* no working system device */
    CHECK(nxaudio_device_find("null") == 1 && nxaudio_device_find("nope") == NXAUDIO_INVALID_HANDLE);

    ctx = nxaudio_context_create();
    CHECK(ctx > 0);
    CHECK(nxaudio_context_mixer(ctx) != NULL && nxaudio_context_mixer(ctx + 100) == NULL);
    CHECK(nxaudio_context_open_output(ctx, nxaudio_device_find("neolyx"), NULL, 0) == NXAUDIO_ERROR_NOT_AVAILABLE);
    CHECK(nxaudio_context_open_output(ctx, 7, NULL, 0) == NXAUDIO_ERROR_NO_DEVICE);
    CHECK(nxaudio_context_update(ctx, 0) == NXAUDIO_ERROR_STATE);

    buf = nxaudio_buffer_create_mem(tone, sizeof tone, NXAUDIO_FORMAT_S16, 48000, 1);
    CHECK(buf > 0);
    CHECK(fabsf(nxaudio_buffer_duration(buf) - 1.0f) < 1e-6f && nxaudio_buffer_duration(buf + 50) == 0.0f);
    CHECK(nxaudio_buffer_create_mem(tone, 1, NXAUDIO_FORMAT_S16, 48000, 1) == NXAUDIO_INVALID_HANDLE);
    CHECK(nxaudio_buffer_create_mem(tone, sizeof tone, NXAUDIO_FORMAT_S16, 0, 1) == NXAUDIO_INVALID_HANDLE);
    CHECK(nxaudio_buffer_create_mem(NULL, 4, NXAUDIO_FORMAT_S16, 48000, 1) == NXAUDIO_INVALID_HANDLE);
    CHECK(nxaudio_buffer_create("/nonexistent/file.wav") == NXAUDIO_INVALID_HANDLE);
    CHECK(nxaudio_buffer_create_encoded("not audio at all", 16) == NXAUDIO_INVALID_HANDLE);

    /* the Calculator's use: gain, pitch, not spatial, never destroyed */
    memset(&cf, 0, sizeof cf);
    cf.gain = 0.5f; cf.pitch = 1.0f;
    obj = nxaudio_object_create(ctx, buf, &cf);
    CHECK(obj > 0 && !nxaudio_object_is_playing(obj));
    CHECK(nxaudio_object_play(obj) == NXAUDIO_SUCCESS && nxaudio_object_is_playing(obj));
    CHECK(nxaudio_context_render(ctx, out, 4800) == NXAUDIO_SUCCESS);
    {   /* mono, centred: both channels at 0.5 * cos(pi/4) of the tone */
        int ok = 1;
        for (int i = 0; i < 4800; i++) {
            float want = (float)tone[i] / 32768.0f * 0.5f * 0.70710678f;
            if (fabsf(out[2 * i] - want) > 1e-6f || fabsf(out[2 * i + 1] - want) > 1e-6f) ok = 0;
        }
        CHECK(ok);
    }
    CHECK(nxaudio_object_pause(obj) == NXAUDIO_SUCCESS && !nxaudio_object_is_playing(obj));
    CHECK(nxaudio_object_stop(obj) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_context_render(ctx, out, 1024) == NXAUDIO_SUCCESS);
    nxaudio_object_destroy(obj);
    CHECK(nxaudio_object_play(obj) == NXAUDIO_ERROR_INVALID);   /* stale handle */

    /* spatial: to the right and twice the reference distance away */
    memset(&cf, 0, sizeof cf);
    cf.gain = 1.0f; cf.spatial = 1; cf.position.x = 2.0f; cf.min_distance = 1.0f; cf.max_distance = 50.0f; cf.rolloff = 1.0f;
    obj = nxaudio_object_create(ctx, buf, &cf);
    CHECK(obj > 0 && nxaudio_object_play(obj) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_context_render(ctx, out, 4800) == NXAUDIO_SUCCESS);
    l = rms(out + 2000, 2000, 2); r = rms(out + 2001, 2000, 2);
    CHECK(l < 1e-6);                                            /* hard right */
    CHECK(fabs(r - 0.5 * (8000.0 / 32768.0) / sqrt(2.0)) < 1e-3);   /* inverse law: 1 / 2 */
    /* behind and to the left after the listener turns half around (about +y) */
    CHECK(nxaudio_context_get_listener(ctx, &lis) == NXAUDIO_SUCCESS && lis.gain == 1.0f && lis.orientation.w == 1.0f);
    lis.orientation.x = 0; lis.orientation.y = 1; lis.orientation.z = 0; lis.orientation.w = 0;
    CHECK(nxaudio_context_set_listener(ctx, &lis) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_context_render(ctx, out, 4800) == NXAUDIO_SUCCESS);
    l = rms(out + 4000, 2000, 2); r = rms(out + 4001, 2000, 2);
    CHECK(r < 1e-6 && l > 0.05);
    lis.orientation.y = 0; lis.orientation.w = 1;
    CHECK(nxaudio_context_set_listener(ctx, &lis) == NXAUDIO_SUCCESS);
    /* straight ahead at distance 4: centre, level 1/4 */
    CHECK(nxaudio_object_set_position(obj, 0.0f, 0.0f, -4.0f) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_context_render(ctx, out, 4800) == NXAUDIO_SUCCESS);
    l = rms(out + 4000, 2000, 2); r = rms(out + 4001, 2000, 2);
    CHECK(fabs(l - r) < 1e-6 && fabs(l - 0.25 * 0.70710678 * (8000.0 / 32768.0) / sqrt(2.0)) < 1e-3);
    CHECK(nxaudio_object_set_gain(obj, 2.0f) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_object_set_gain(obj, -1.0f) == NXAUDIO_ERROR_INVALID);
    CHECK(nxaudio_object_set_position(obj, NAN, 0, 0) == NXAUDIO_ERROR_INVALID);
    nxaudio_object_destroy(obj);

    /* Doppler: a source coming closer at a tenth of the speed of sound
     * sounds higher by 1 / 0.9 */
    memset(&cf, 0, sizeof cf);
    cf.gain = 1.0f; cf.spatial = 1; cf.position.z = -10.0f; cf.velocity.z = 34.33f; cf.looping = 1;
    obj = nxaudio_object_create(ctx, buf, &cf);
    CHECK(obj > 0 && nxaudio_object_play(obj) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_context_render(ctx, out, 24000) == NXAUDIO_SUCCESS);
    {
        double f = zero_cross_freq(out + 2000, 20000, 2, 48000.0);
        printf("  doppler: 1000 Hz source approaching at 0.1 c is heard at %.1f Hz\n", f);
        CHECK(fabs(f - 1000.0 / 0.9) < 1.0);
    }
    cf.reserved[0] = 1;
    CHECK(nxaudio_object_update(obj, &cf) == NXAUDIO_ERROR_INVALID);
    cf.reserved[0] = 0; cf.spatial = 0;
    CHECK(nxaudio_object_update(obj, &cf) == NXAUDIO_SUCCESS);
    nxaudio_object_destroy(obj);

    /* objects that are created, played and forgotten do not use up the tables */
    {
        static int16_t click[48];
        nxaudio_buffer_t cb;
        int made = 0;
        for (int i = 0; i < 48; i++) click[i] = 1000;
        cb = nxaudio_buffer_create_mem(click, sizeof click, NXAUDIO_FORMAT_S16, 48000, 1);
        CHECK(cb > 0);
        for (int i = 0; i < 1500; i++) {
            nxaudio_object_t o = nxaudio_object_create(ctx, cb, NULL);
            if (o > 0) { made++; CHECK(nxaudio_object_play(o) == NXAUDIO_SUCCESS); }
            if ((i & 15) == 15) CHECK(nxaudio_context_render(ctx, out, 512) == NXAUDIO_SUCCESS);
        }
        CHECK(made == 1500);
        /* a buffer destroyed while objects play it lives until they are gone */
        nxaudio_buffer_destroy(cb);
        CHECK(nxaudio_buffer_duration(cb) == 0.0f);
        CHECK(nxaudio_context_render(ctx, out, 512) == NXAUDIO_SUCCESS);
    }

    /* streams */
    st = nxaudio_stream_create(ctx, 48000, 1, NXAUDIO_FORMAT_S16);
    CHECK(st > 0);
    CHECK(nxaudio_stream_space(st) == 24000 && nxaudio_stream_pending(st) == 0);
    CHECK(nxaudio_context_render(ctx, out, 2048) == NXAUDIO_SUCCESS);    /* flush the clicks above */
    CHECK(nxaudio_stream_write(st, tone, 4800) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_stream_write(st, tone, 24000) == NXAUDIO_ERROR_BUSY); /* all or nothing */
    CHECK(nxaudio_stream_pending(st) == 4800);
    CHECK(nxaudio_context_render(ctx, out, 4800) == NXAUDIO_SUCCESS);
    {
        int ok = 1;
        for (int i = 0; i < 4800; i++) if (fabsf(out[2 * i] - (float)tone[i] / 32768.0f * 0.70710678f) > 1e-6f) ok = 0;
        CHECK(ok);
    }
    CHECK(nxaudio_stream_write(st, NULL, 4) == NXAUDIO_ERROR_INVALID);
    CHECK(nxaudio_stream_create(ctx, 48000, 9, NXAUDIO_FORMAT_S16) == NXAUDIO_INVALID_HANDLE);
    CHECK(nxaudio_stream_create(ctx, 48000, 1, (nxaudio_format_t)7) == NXAUDIO_INVALID_HANDLE);
    nxaudio_stream_destroy(st);
    CHECK(nxaudio_stream_write(st, tone, 4) == NXAUDIO_ERROR_INVALID);

    /* a context with the null device, driven by a clock */
    CHECK(nxaudio_context_open_output(ctx, nxaudio_device_find("null"), NULL, 0) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_context_open_output(ctx, nxaudio_device_find("null"), NULL, 0) == NXAUDIO_ERROR_STATE);
    CHECK(nxaudio_context_render(ctx, out, 16) == NXAUDIO_ERROR_STATE);
    obj = nxaudio_object_create(ctx, buf, NULL);
    CHECK(nxaudio_object_play(obj) == NXAUDIO_SUCCESS);
    for (uint64_t t = 0; t <= 1200; t += 10) CHECK(nxaudio_context_update(ctx, t) == NXAUDIO_SUCCESS);
    CHECK(!nxaudio_object_is_playing(obj));                     /* one second of sound was played in 1.2 s */
    CHECK(nxaudio_context_suspend(ctx) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_object_play(obj) == NXAUDIO_SUCCESS);
    for (uint64_t t = 1210; t <= 3000; t += 10) CHECK(nxaudio_context_update(ctx, t) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_object_is_playing(obj));                      /* suspended: no progress */
    CHECK(nxaudio_context_resume(ctx) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_context_set_gain(ctx, 0.5f) == NXAUDIO_SUCCESS && nxaudio_context_set_gain(ctx, -1.0f) == NXAUDIO_ERROR_INVALID);
    CHECK(nxaudio_context_update(ctx, 3010) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_context_output_queued_ms(ctx) == 100);
    CHECK(nxaudio_context_close_output(ctx) == NXAUDIO_SUCCESS);

    /* bad configs, table limits */
    {
        nxaudio_context_config_t cc;
        nxaudio_context_t extra[NXAUDIO_MAX_CONTEXTS];
        int n = 0;
        memset(&cc, 0, sizeof cc);
        cc.max_objects = 1000;
        CHECK(nxaudio_context_create_ex(&cc) == NXAUDIO_INVALID_HANDLE);
        cc.max_objects = 0; cc.distance_model = (nxaudio_distance_model_t)9;
        CHECK(nxaudio_context_create_ex(&cc) == NXAUDIO_INVALID_HANDLE);
        CHECK(nxaudio_context_create_ex(NULL) == NXAUDIO_INVALID_HANDLE);
        for (int i = 0; i < NXAUDIO_MAX_CONTEXTS; i++) { extra[i] = nxaudio_context_create(); if (extra[i] > 0) n++; }
        CHECK(n == NXAUDIO_MAX_CONTEXTS - 1);
        nxaudio_context_destroy(extra[0]);
        CHECK(nxaudio_context_create() > 0);
    }
    nxaudio_context_destroy(ctx);
    CHECK(nxaudio_object_play(obj) == NXAUDIO_ERROR_INVALID);   /* gone with its context */
    nxaudio_shutdown();
    CHECK(nxaudio_buffer_duration(buf) == 0.0f);
    nxaudio_shutdown();
}

int main(void) {
    nxa_alloc_stats_t st;
    test_passthrough();
    test_gain_pan();
    test_ramps();
    test_resampler();
    test_decoder_voice();
    test_queue();
    test_limiter();
    test_convert();
    test_outputs();
    test_handle_api();
    nxa_alloc_get_stats(&st);
    CHECK(st.live_blocks == 0 && st.live_bytes == 0);           /* everything was freed */
    printf("nxaudio_mixer_test: %d checks, %d failed -> %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    printf("RESULT: %s\n", g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
