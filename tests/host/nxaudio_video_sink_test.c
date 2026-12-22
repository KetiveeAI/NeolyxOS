/*
 * Host test for the NXAudio sink of the NXVideo player
 * (nxaudio/src/sink/video_sink.c): a video file with sound is played by the
 * NXVideo player, its sound goes through an NXAudio mixer (8 kHz mono to
 * 48 kHz stereo) into an NXAudio output, on a simulated millisecond clock.
 *
 *   - wavfile output: the file holds the film's sound once, complete, with
 *     no gap, equal to an independent resampling of the samples the player
 *     wrote; the sound starts within 30 ms
 *   - the player's clock is the sound: at every step its position agrees
 *     with what the output has played, and every picture is shown when the
 *     sound has reached its time
 *   - null output: pause holds sound and picture and loses nothing; seek;
 *     playing without an output attached; bad arguments
 *
 * Fixture: tests/host/data/nxvideo/avi_mjpeg_pcm.avi (1 s, 10 pictures,
 * 8 kHz mono PCM). Build and run from the repository root:
 *
 *   gcc -std=c11 -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -Inxaudio/include -Inxaudio/src -Inxvideo/include -Inxvideo/src tests/host/nxaudio_video_sink_test.c \
 *       nxaudio/src/core/[a-z]*.c nxaudio/src/codecs/[a-z]*.c nxaudio/src/dsp/[a-z]*.c nxaudio/src/out/[a-z]*.c \
 *       nxaudio/src/sink/[a-z]*.c nxvideo/src/core/[a-z]*.c nxvideo/src/formats/[a-z]*.c nxvideo/src/codecs/[a-z]*.c \
 *       nxvideo/src/convert/[a-z]*.c -lm -o /tmp/nxaudio_video_sink_test && /tmp/nxaudio_video_sink_test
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
#include "nxaudio/nxaudio_video_sink.h"
#include "nxa_internal.h"

#define FILM "tests/host/data/nxvideo/avi_mjpeg_pcm.avi"
#define WAV  "/tmp/nxaudio_video_sink_test.wav"
#define STEP_MS 5

static int g_checks, g_failed;
#define CHECK(cond) do {                                                      \
        g_checks++;                                                           \
        if (!(cond)) { g_failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

/* The sink the player sees: NXAudio's, with a copy of what was written. */
typedef struct {
    nxvideo_audio_sink_t inner;
    float pcm[16000];
    int   n, rate, channels;
} tee_t;

static int tee_write(void *user, const void *pcm, int frames, int rate, int channels) {
    tee_t *t = (tee_t *)user;
    const int took = t->inner.write(t->inner.user, pcm, frames, rate, channels);
    t->rate = rate;
    t->channels = channels;
    for (int i = 0; i < took && t->n < 16000; i++) t->pcm[t->n++] = ((const float *)pcm)[i * channels];
    return took;
}
static int tee_queued(void *user) { tee_t *t = (tee_t *)user; return t->inner.queued_ms(t->inner.user); }
static void tee_flush(void *user) { tee_t *t = (tee_t *)user; t->inner.flush(t->inner.user); }
static void tee_pause(void *user, int paused) { tee_t *t = (tee_t *)user; t->inner.pause(t->inner.user, paused); }

typedef struct {
    nxaudio_mixer_t      *mixer;
    nxaudio_output_t     *out;
    nxaudio_video_sink_t *vs;
    nxvideo_player_t      player;
    tee_t                 tee;
    uint64_t              now;
    /* pictures: when each was shown, on the wall clock and on the sound */
    int    frames;
    int    shown_step[64];
    double worst_clock_ms;
    /* the film's last sample in the output, as the test sees it */
    uint64_t last_pos, mark;
    /* per step: frames that have left the output, the player's position */
    int      steps;
    uint64_t played[4096];
    double   position_ms[4096];
    int      playing[4096];
} rig_t;

/* Milliseconds of the film's sound that have left the output: what the
 * voice has played, minus the part of it that is still in the output's
 * queue (frames written after the film's last sample do not count). */
static double heard_ms(const rig_t *r) {
    const nxaudio_voice_t v = nxaudio_video_sink_voice(r->vs);
    double ms;
    if (v < 0 || !r->tee.rate) return 0.0;
    ms = (double)nxaudio_voice_position(r->mixer, v) * 1000.0 / r->tee.rate;
    if (r->out) {
        const uint64_t queued = nxaudio_output_queued_frames(r->out, r->now);
        const uint64_t after = nxaudio_output_frames_written(r->out) - r->mark;
        if (queued > after) ms -= (double)(queued - after) * 1000.0 / nxaudio_output_sample_rate(r->out);
    }
    return ms > 0 ? ms : 0;
}

static void on_frame(void *user, const nxvideo_frame_info_t *frame) {
    rig_t *r = (rig_t *)user;
    (void)frame;
    if (r->frames < 64) r->shown_step[r->frames] = r->steps;
    r->frames++;
}

static void rig_open(rig_t *r, const nxaudio_backend_t *backend, const char *path) {
    nxaudio_mixer_config_t mc = { 48000, 2, 8 };
    nxaudio_output_config_t oc = { 48000, 2, 100, path };
    nxvideo_audio_sink_t sink;
    memset(r, 0, sizeof *r);
    r->now = 500000;
    CHECK(nxaudio_mixer_create(&r->mixer, &mc) == NXAUDIO_SUCCESS);
    if (backend) CHECK(nxaudio_output_open(&r->out, backend, &oc, r->now) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_video_sink_create(&r->vs, r->mixer, r->out, 0) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_video_sink_get(r->vs, &r->tee.inner) == NXAUDIO_SUCCESS);
    CHECK(r->tee.inner.format == NXVIDEO_SINK_F32);
    sink = r->tee.inner;
    sink.user = &r->tee;
    sink.write = tee_write;
    sink.queued_ms = tee_queued;
    sink.flush = tee_flush;
    sink.pause = tee_pause;
    r->player = nxvideo_player_create(NULL);
    CHECK(r->player != NULL);
    CHECK(nxvideo_player_open(r->player, FILM) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_set_audio_sink(r->player, &sink) == NXVIDEO_SUCCESS);
    nxvideo_player_on_frame(r->player, on_frame, r);
}

/* One turn of the app's loop. */
static void rig_step(rig_t *r) {
    static float scratch[480 * 2];
    r->now += STEP_MS;
    CHECK(nxvideo_player_update(r->player, r->now) == NXVIDEO_SUCCESS);
    if (r->out) CHECK(nxaudio_output_pump(r->out, r->mixer, r->now) == NXAUDIO_SUCCESS);
    else CHECK(nxaudio_mixer_render(r->mixer, scratch, 48 * STEP_MS) == NXAUDIO_SUCCESS);
    {
        const nxaudio_voice_t v = nxaudio_video_sink_voice(r->vs);
        if (v >= 0 && r->out && nxaudio_voice_position(r->mixer, v) != r->last_pos) {
            r->last_pos = nxaudio_voice_position(r->mixer, v);
            r->mark = nxaudio_output_frames_written(r->out);
        }
    }
    if (r->steps < 4096) {
        r->played[r->steps] = r->out ? nxaudio_output_frames_written(r->out) - nxaudio_output_queued_frames(r->out, r->now) : 0;
        r->position_ms[r->steps] = nxvideo_player_position(r->player) * 1000.0;
        r->playing[r->steps] = nxvideo_player_state(r->player) == NXVIDEO_STATE_PLAYING;
        r->steps++;
    }
    if (nxvideo_player_state(r->player) == NXVIDEO_STATE_PLAYING && heard_ms(r) > 20.0) {
        const double d = fabs(nxvideo_player_position(r->player) * 1000.0 - heard_ms(r));
        if (d > r->worst_clock_ms) r->worst_clock_ms = d;
    }
}

static void rig_close(rig_t *r) {
    CHECK(nxvideo_player_set_audio_sink(r->player, NULL) == NXVIDEO_SUCCESS);
    nxvideo_player_destroy(r->player);
    nxaudio_video_sink_destroy(r->vs);
    nxaudio_output_close(r->out);
    nxaudio_mixer_destroy(r->mixer);
}

/* ============ film to WAV ============ */
static void test_wavfile(void) {
    static rig_t r;
    nxaudio_pcm_t wav;
    nxvideo_player_stats_t st;
    uint64_t t0, played_before = 0;
    int steps = 0;

    if (!nxaudio_backend_wavfile()) return;
    rig_open(&r, nxaudio_backend_wavfile(), WAV);
    CHECK(nxaudio_video_sink_voice(r.vs) < 0);                  /* no sound written yet */
    rig_step(&r);
    CHECK(r.tee.n == 0);                                        /* stopped: nothing is written */
    CHECK(nxvideo_player_play(r.player) == NXVIDEO_SUCCESS);
    t0 = r.now;
    played_before = nxaudio_output_frames_written(r.out);       /* silence written before play */
    while (nxvideo_player_state(r.player) != NXVIDEO_STATE_ENDED && steps < 2000) { rig_step(&r); steps++; }
    CHECK(nxvideo_player_state(r.player) == NXVIDEO_STATE_ENDED);
    printf("  film played in %llu ms of simulated time, %d pictures, clock within %.1f ms of the sound\n",
           (unsigned long long)(r.now - t0), r.frames, r.worst_clock_ms);
    CHECK(r.now - t0 >= 1000 && r.now - t0 <= 1250);            /* 1 s of film plus the output latency */
    CHECK(r.worst_clock_ms <= 12.0);
    CHECK(r.tee.n == 8000 && r.tee.rate == 8000 && r.tee.channels == 1);
    CHECK(nxaudio_video_sink_frames_written(r.vs) == 8000);
    CHECK(nxvideo_player_stats(r.player, &st) == NXVIDEO_SUCCESS && st.audio_frames == 8000);
    CHECK(nxaudio_voice_position(r.mixer, nxaudio_video_sink_voice(r.vs)) == 8000);   /* all of it was played */

    CHECK(r.frames == 10 || r.frames == 11);                    /* 10, plus the first one shown again at play */
    for (int i = 0; i < 60; i++) rig_step(&r);                  /* let the output queue run out */
    rig_close(&r);

    /* the file: 48 kHz stereo; the sound once, whole, equal to a direct resampling */
    CHECK(nxaudio_load_file(WAV, &wav) == NXAUDIO_SUCCESS);
    if (wav.samples) {
        nxaudio_mixer_config_t mc = { 48000, 2, 2 };
        nxaudio_mixer_t *m = NULL;
        static float want[52000 * 2];
        size_t i0 = 0, e0 = 0, i1, e1, n;
        double worst = 0, peak_in = 0, peak_out = 0;
        nxaudio_voice_t v;

        CHECK(wav.sample_rate == 48000 && wav.channels == 2);
        CHECK(nxaudio_mixer_create(&m, &mc) == NXAUDIO_SUCCESS);
        v = nxaudio_mixer_add_pcm(m, r.tee.pcm, 8000, 8000, 1);
        CHECK(v >= 0 && nxaudio_voice_play(m, v) == NXAUDIO_SUCCESS);
        CHECK(nxaudio_mixer_render(m, want, 52000) == NXAUDIO_SUCCESS);
        nxaudio_mixer_destroy(m);

        while (i0 < wav.frames && fabsf(wav.samples[2 * i0]) < 1.0f / 32768.0f) i0++;
        while (e0 < 52000 && fabsf(want[2 * e0]) < 1.0f / 32768.0f) e0++;
        i1 = (size_t)wav.frames; e1 = 52000;
        while (i1 > i0 && fabsf(wav.samples[2 * (i1 - 1)]) < 1.0f / 32768.0f) i1--;
        while (e1 > e0 && fabsf(want[2 * (e1 - 1)]) < 1.0f / 32768.0f) e1--;
        printf("  wav: %llu frames, sound from %.1f ms to %.1f ms (expected length %.1f ms)\n",
               (unsigned long long)wav.frames, (double)i0 / 48.0, (double)i1 / 48.0, (double)(e1 - e0) / 48.0);
        CHECK(i0 >= played_before && (double)(i0 - played_before) / 48.0 < 30.0);   /* starts at once */
        CHECK(i1 - i0 + 24 >= e1 - e0 && i1 - i0 <= e1 - e0 + 24);  /* the same length (0.5 ms): no gap, nothing twice */
        /* line the two up on the first sample that is clearly not silence */
        n = e1 - e0 < i1 - i0 ? e1 - e0 : i1 - i0;
        {
            double best = 1e9;
            for (int shift = -3; shift <= 3; shift++) {
                double w = 0;
                for (size_t i = 8; i + 8 < n; i++) {
                    const double d = fabs((double)wav.samples[2 * (size_t)((long)(i0 + i) + shift)] - want[2 * (e0 + i)]);
                    if (d > w) w = d;
                }
                if (w < best) best = w;
            }
            worst = best;
        }
        for (size_t i = 0; i < 8000; i++) if (fabs(r.tee.pcm[i]) > peak_in) peak_in = fabs(r.tee.pcm[i]);
        for (size_t i = i0; i < i1; i++) {
            if (fabs(wav.samples[2 * i]) > peak_out) peak_out = fabs(wav.samples[2 * i]);
            if (wav.samples[2 * i] != wav.samples[2 * i + 1]) worst = 1.0;       /* mono in the middle: both sides equal */
        }
        /* The clock, checked against the file alone: film sample k is at
         * output frame i0 + 6 k, and output frame f was heard once the
         * output had played f frames. At every step while playing, the
         * player's position must be the film time that had been heard; and
         * picture k (at k * 100 ms) must come up when that time is reached. */
        {
            double worst_clock = 0;
            int ok = 1;
            const int first = r.frames - 10;
            for (int k = 0; k < r.steps; k++) {
                double film = ((double)r.played[k] - (double)i0) / 48.0;
                if (film < 0) film = 0;
                if (film > 1000.0) film = 1000.0;
                if (r.playing[k] && film > 20.0 && fabs(r.position_ms[k] - film) > worst_clock)
                    worst_clock = fabs(r.position_ms[k] - film);
            }
            for (int k = 1; k < 10 && first >= 0; k++) {
                const int step = r.shown_step[first + k];
                const double film = ((double)r.played[step] - (double)i0) / 48.0;      /* heard after that step's pump */
                if (film < k * 100.0 - 12.0 || film > k * 100.0 + STEP_MS + 12.0) {
                    ok = 0;
                    printf("  picture %d shown when %.1f ms of sound had been heard\n", k, film);
                }
            }
            printf("  player position against the sound in the file: within %.1f ms; pictures on time: %s\n",
                   worst_clock, ok ? "yes" : "no");
            CHECK(worst_clock <= 12.0);
            CHECK(ok);
        }
        printf("  wav against a direct resampling of the player's samples: largest difference %.2e; peak %.3f in, %.3f out\n",
               worst, peak_in, peak_out);
        CHECK(worst < 4.0e-5);                                  /* 16-bit rounding is 1.5e-5 */
        CHECK(peak_in > 0.05 && fabs(peak_out - peak_in * 0.70710678) < 0.02);   /* centre pan: -3 dB per side */
        nxaudio_pcm_free(&wav);
    }
    remove(WAV);
}

/* ============ pause, seek, no output ============ */
static void test_null_and_controls(void) {
    static rig_t r;
    nxaudio_voice_t v;
    uint64_t pos_a, pos_b;
    double clock_a;
    int steps = 0;

    rig_open(&r, nxaudio_backend_null(), NULL);
    CHECK(nxvideo_player_play(r.player) == NXVIDEO_SUCCESS);
    for (int i = 0; i < 60; i++) rig_step(&r);                  /* 300 ms */
    v = nxaudio_video_sink_voice(r.vs);
    CHECK(v >= 0);
    CHECK(nxvideo_player_pause(r.player) == NXVIDEO_SUCCESS);
    for (int i = 0; i < 4; i++) rig_step(&r);                   /* the fade-out block */
    pos_a = nxaudio_voice_position(r.mixer, v);
    clock_a = nxvideo_player_position(r.player);
    for (int i = 0; i < 80; i++) rig_step(&r);                  /* 400 ms paused */
    pos_b = nxaudio_voice_position(r.mixer, v);
    CHECK(pos_b == pos_a);                                      /* the sound stands still */
    CHECK(nxvideo_player_position(r.player) == clock_a);        /* and so does the picture */
    CHECK(pos_a > 2400 && pos_a < 4000);                        /* 300 ms played plus 100 ms in the output queue */
    CHECK(nxvideo_player_play(r.player) == NXVIDEO_SUCCESS);
    while (nxvideo_player_state(r.player) != NXVIDEO_STATE_ENDED && steps < 2000) { rig_step(&r); steps++; }
    CHECK(nxvideo_player_state(r.player) == NXVIDEO_STATE_ENDED);
    CHECK(r.tee.n == 8000);
    CHECK(nxaudio_voice_position(r.mixer, v) == 8000);          /* nothing was lost by the pause */
    CHECK(r.worst_clock_ms <= 12.0);

    /* seek back while it has ended, play again from 0.6 s */
    CHECK(nxvideo_player_seek(r.player, 0.6) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_play(r.player) == NXVIDEO_SUCCESS);
    steps = 0;
    while (nxvideo_player_state(r.player) != NXVIDEO_STATE_ENDED && steps < 2000) { rig_step(&r); steps++; }
    CHECK(nxvideo_player_state(r.player) == NXVIDEO_STATE_ENDED);
    printf("  after a seek to 0.6 s: ended after %d ms\n", steps * STEP_MS);
    CHECK(steps >= 80 && steps <= 130);                         /* 0.4 s of film plus the output latency */
    CHECK(nxaudio_video_sink_frames_written(r.vs) == 8000 + 3200);
    CHECK(nxaudio_voice_position(r.mixer, v) == 8000 + 3200);

    /* gain and pan reach the voice */
    CHECK(nxaudio_video_sink_set_gain(r.vs, 0.25f) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_video_sink_set_pan(r.vs, -1.0f) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_video_sink_set_gain(r.vs, -1.0f) == NXAUDIO_ERROR_INVALID);
    CHECK(nxaudio_video_sink_set_pan(r.vs, 2.0f) == NXAUDIO_ERROR_INVALID);
    rig_close(&r);

    /* no output object: the mixer is rendered by the app */
    rig_open(&r, NULL, NULL);
    CHECK(nxaudio_video_sink_set_gain(r.vs, 0.5f) == NXAUDIO_SUCCESS);   /* before the voice exists */
    CHECK(nxvideo_player_play(r.player) == NXVIDEO_SUCCESS);
    steps = 0;
    while (nxvideo_player_state(r.player) != NXVIDEO_STATE_ENDED && steps < 2000) { rig_step(&r); steps++; }
    CHECK(nxvideo_player_state(r.player) == NXVIDEO_STATE_ENDED);
    CHECK(steps >= 195 && steps <= 215);
    CHECK(r.tee.n == 8000 && r.worst_clock_ms <= 12.0);
    rig_close(&r);

    /* arguments */
    {
        nxaudio_video_sink_t *vs = (nxaudio_video_sink_t *)1;
        nxvideo_audio_sink_t sink;
        nxaudio_mixer_config_t mc = { 44100, 2, 1 };
        nxaudio_mixer_t *m = NULL;
        float pcm[64] = { 0 };
        CHECK(nxaudio_video_sink_create(&vs, NULL, NULL, 0) == NXAUDIO_ERROR_INVALID && vs == NULL);
        CHECK(nxaudio_video_sink_create(NULL, NULL, NULL, 0) == NXAUDIO_ERROR_INVALID);
        CHECK(nxaudio_mixer_create(&m, &mc) == NXAUDIO_SUCCESS);
        CHECK(nxaudio_video_sink_create(&vs, m, NULL, 100) == NXAUDIO_ERROR_INVALID);
        CHECK(nxaudio_video_sink_create(&vs, m, NULL, 6000) == NXAUDIO_ERROR_INVALID);
        CHECK(nxaudio_video_sink_create(&vs, m, NULL, 300) == NXAUDIO_SUCCESS);
        CHECK(nxaudio_video_sink_get(vs, NULL) == NXAUDIO_ERROR_INVALID);
        CHECK(nxaudio_video_sink_get(NULL, &sink) == NXAUDIO_ERROR_INVALID);
        CHECK(nxaudio_video_sink_get(vs, &sink) == NXAUDIO_SUCCESS);
        CHECK(sink.queued_ms(sink.user) == 0);
        CHECK(sink.write(sink.user, NULL, 4, 8000, 1) == -1);
        CHECK(sink.write(sink.user, pcm, 4, 0, 1) == -1);
        CHECK(sink.write(sink.user, pcm, 4, 8000, 9) == -1);
        CHECK(sink.write(sink.user, pcm, 0, 8000, 1) == 0);
        sink.pause(sink.user, 1);                               /* before a voice exists */
        sink.flush(sink.user);
        CHECK(sink.write(sink.user, pcm, 32, 8000, 2) == 32);
        CHECK(nxaudio_voice_state(m, nxaudio_video_sink_voice(vs)) != NXAUDIO_VOICE_PLAYING);   /* made paused */
        CHECK(sink.queued_ms(sink.user) == 4);
        CHECK(sink.write(sink.user, pcm, 32, 16000, 1) == 32);  /* the format changed: a new voice */
        CHECK(sink.queued_ms(sink.user) == 2);
        CHECK(sink.write(sink.user, pcm, 64, 16000, 1) == 64);
        {   /* the only voice slot is taken by something else: write fails, nothing leaks */
            nxaudio_video_sink_t *vs2 = NULL;
            nxvideo_audio_sink_t s2;
            CHECK(nxaudio_video_sink_create(&vs2, m, NULL, 0) == NXAUDIO_SUCCESS);
            CHECK(nxaudio_video_sink_get(vs2, &s2) == NXAUDIO_SUCCESS);
            CHECK(s2.write(s2.user, pcm, 8, 8000, 1) == -1);
            CHECK(nxaudio_video_sink_voice(vs2) < 0);
            nxaudio_video_sink_destroy(vs2);
        }
        nxaudio_video_sink_destroy(vs);
        nxaudio_video_sink_destroy(NULL);
        CHECK(nxaudio_video_sink_voice(NULL) < 0 && nxaudio_video_sink_frames_written(NULL) == 0);
        nxaudio_mixer_destroy(m);
    }
}

int main(void) {
    nxa_alloc_stats_t st;
    test_wavfile();
    test_null_and_controls();
    nxa_alloc_get_stats(&st);
    CHECK(st.live_blocks == 0 && st.live_bytes == 0);
    printf("nxaudio_video_sink_test: %d checks, %d failed -> %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    printf("RESULT: %s\n", g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
