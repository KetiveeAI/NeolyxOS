/*
 * Host test for the NXVideo timed player (nxvideo/src/core/player.c).
 *
 * Time is simulated: the test passes its own millisecond clock to
 * nxvideo_player_update(), so every result is exact and repeatable.
 *
 *   - create / open / info / errors (missing file, no decoder, bad args)
 *   - the first picture while stopped, play to the end at 10 ms steps,
 *     every picture shown once, the state and progress callbacks
 *   - late pictures skipped after a stall, exact seeks while paused,
 *     stop, play after the end, loop, rate 2, the external audio clock
 *   - AVI gaps (empty chunks: the picture stays)
 *   - an audio sink that plays in simulated real time: all the sound
 *     arrives once, in order, at the right level; volume, mute, S16;
 *     the sink is the clock; seek with sound; a sink that fails
 *   - callbacks that call back into the player
 *   - damaged files: truncated and byte-flipped, opened and played
 *
 * Fixtures: tests/host/data/nxvideo (make_avi_fixtures.sh,
 * make_mp4_fixtures.sh, make_player_fixtures.sh). Run from the repo root.
 *
 * Built by scripts/run_host_tests.sh with every .c file under nxvideo/src.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <math.h>
#include "nxvideo/nxvideo.h"

static int g_checks, g_failed;
#define CHECK(cond) do {                                                      \
        g_checks++;                                                           \
        if (!(cond)) { g_failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

#define DATA_DIR "tests/host/data/nxvideo/"

static uint8_t *read_file(const char *name, size_t *size) {
    char path[256];
    FILE *f;
    long n;
    uint8_t *buf;
    snprintf(path, sizeof path, DATA_DIR "%s", name);
    f = fopen(path, "rb");
    *size = 0;
    if (!f) { printf("  cannot open %s\n", path); return NULL; }
    if (fseek(f, 0, SEEK_END) != 0 || (n = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    buf = (uint8_t *)malloc((size_t)n + 1);
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); buf = NULL; }
    fclose(f);
    if (buf) *size = (size_t)n;
    return buf;
}

static uint32_t g_rng = 0x2468ace1u;
static uint32_t rnd(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

/* ---- callback recorder ---- */

typedef struct {
    int frames;
    int64_t last_pts;
    int64_t pts[64];
    int states[16];
    int nstates;
    int errors;
    int progress;
    double last_progress;
    int monotonic;              /* every presented pts > the one before */
} rec_t;

static void rec_reset(rec_t *r) {
    memset(r, 0, sizeof *r);
    r->last_pts = -1;
    r->monotonic = 1;
}

static void on_frame(void *ud, const nxvideo_frame_info_t *f) {
    rec_t *r = (rec_t *)ud;
    if (f->pts_us <= r->last_pts) r->monotonic = 0;
    if (r->frames < 64) r->pts[r->frames] = f->pts_us;
    r->frames++;
    r->last_pts = f->pts_us;
}
static void on_state(void *ud, nxvideo_state_t s) {
    rec_t *r = (rec_t *)ud;
    if (r->nstates < 16) r->states[r->nstates] = (int)s;
    r->nstates++;
}
static void on_error(void *ud, nxvideo_error_t e, const char *msg) {
    rec_t *r = (rec_t *)ud;
    (void)e;
    if (!msg) r->errors += 1000;
    r->errors++;
}
static void on_progress(void *ud, double cur, double total) {
    rec_t *r = (rec_t *)ud;
    if (cur < 0 || cur > total + 1e-9) r->errors += 1000;
    r->progress++;
    r->last_progress = cur;
}

static void hook(nxvideo_player_t p, rec_t *r) {
    rec_reset(r);
    nxvideo_player_on_frame(p, on_frame, r);
    nxvideo_player_on_state(p, on_state, r);
    nxvideo_player_on_error(p, on_error, r);
    nxvideo_player_on_progress(p, on_progress, r);
}

/* Update every step ms from *now until the state leaves PLAYING or
 * limit_ms passes. Returns the number of updates. */
static int run(nxvideo_player_t p, uint64_t *now, int step, int limit_ms) {
    int n = 0;
    for (int t = 0; t <= limit_ms; t += step) {
        nxvideo_error_t e = nxvideo_player_update(p, *now);
        n++;
        if (e != NXVIDEO_SUCCESS || nxvideo_player_state(p) != NXVIDEO_STATE_PLAYING) break;
        *now += (uint64_t)step;
    }
    return n;
}

static int64_t cur_pts(nxvideo_player_t p) {
    nxvideo_frame_info_t f;
    if (nxvideo_player_current_frame(p, &f) != NXVIDEO_SUCCESS) return -1;
    int64_t pts = f.pts_us;
    nxvideo_frame_free(&f);
    return pts;
}

/* ===================================================================== basics */

static void test_api_basics(void) {
    nxvideo_player_config_t bad = {0};
    bad.volume = 1.5f;
    CHECK(nxvideo_player_create(&bad) == NULL);
    bad.volume = 0.5f; bad.playback_rate = 8.0f;
    CHECK(nxvideo_player_create(&bad) == NULL);
    bad.playback_rate = NAN;
    CHECK(nxvideo_player_create(&bad) == NULL);

    nxvideo_player_t p = nxvideo_player_create(NULL);
    CHECK(p != NULL);
    if (!p) return;
    CHECK(nxvideo_player_state(p) == NXVIDEO_STATE_STOPPED);
    CHECK(nxvideo_player_update(p, 0) == NXVIDEO_ERROR_STATE);
    CHECK(nxvideo_player_play(p) == NXVIDEO_ERROR_STATE);
    CHECK(nxvideo_player_seek(p, 1.0) == NXVIDEO_ERROR_STATE);
    CHECK(nxvideo_player_position(p) == 0.0);
    nxvideo_media_info_t mi;
    CHECK(nxvideo_player_info(p, &mi) == NXVIDEO_ERROR_STATE);
    nxvideo_frame_info_t f;
    CHECK(nxvideo_player_current_frame(p, &f) == NXVIDEO_ERROR_STATE);

    CHECK(nxvideo_player_open(p, DATA_DIR "does_not_exist.avi") == NXVIDEO_ERROR_IO);
    CHECK(strlen(nxvideo_player_last_error(p)) > 0);
    CHECK(nxvideo_player_open(p, NULL) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_player_open(p, "") == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_player_open_memory(p, NULL, 10) == NXVIDEO_ERROR_INVALID);
    static const uint8_t junk[64] = {1, 2, 3};
    CHECK(nxvideo_player_open_memory(p, junk, sizeof junk) == NXVIDEO_ERROR_FORMAT);
    CHECK(nxvideo_player_open_reader(p, NULL) == NXVIDEO_ERROR_INVALID);

    if (nxvideo_has_h264()) {
        /* built with the H.264 decoder (NXVIDEO_HAVE_H264): the file opens.
         * Decoding it is covered by nxvideo_h264_test. */
        CHECK(nxvideo_player_open(p, DATA_DIR "avi_h264.avi") == NXVIDEO_SUCCESS);
        CHECK(nxvideo_player_state(p) == NXVIDEO_STATE_STOPPED);
        nxvideo_player_close(p);
    } else {
        /* built without it: refused, and the message names the codec */
        CHECK(nxvideo_player_open(p, DATA_DIR "avi_h264.avi") == NXVIDEO_ERROR_UNSUPPORTED);
        CHECK(strstr(nxvideo_player_last_error(p), "H.264") != NULL ||
              strstr(nxvideo_player_last_error(p), "h264") != NULL ||
              strstr(nxvideo_player_last_error(p), "H264") != NULL);
        CHECK(nxvideo_player_state(p) == NXVIDEO_STATE_STOPPED);
    }

    CHECK(nxvideo_player_set_volume(p, -0.1f) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_player_set_volume(p, NAN) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_player_set_rate(p, 0.1f) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_player_set_av_offset(p, 6000) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_player_set_audio_clock(p, NAN) == NXVIDEO_ERROR_INVALID);
    nxvideo_audio_sink_t s = {0};
    CHECK(nxvideo_player_set_audio_sink(p, &s) == NXVIDEO_ERROR_INVALID);   /* no write / queued_ms */

    CHECK(nxvideo_player_update(NULL, 0) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_player_state(NULL) == NXVIDEO_STATE_ERROR);
    nxvideo_player_destroy(NULL);
    nxvideo_player_destroy(p);
}

/* ===================================================================== video timing */

static void test_play_video(void) {
    size_t size;
    uint8_t *data = read_file("avi_mjpeg_pcm.avi", &size);
    CHECK(data != NULL);
    if (!data) return;
    nxvideo_player_t p = nxvideo_player_create(NULL);
    rec_t r;
    hook(p, &r);
    CHECK(nxvideo_player_open_memory(p, data, size) == NXVIDEO_SUCCESS);

    nxvideo_media_info_t mi;
    CHECK(nxvideo_player_info(p, &mi) == NXVIDEO_SUCCESS);
    CHECK(mi.has_video && mi.has_audio);
    CHECK(mi.video.width == 64 && mi.video.height == 48);
    CHECK(fabs(mi.video.fps - 10.0) < 1e-9);
    CHECK(mi.video.decodable && mi.audio.decodable);
    CHECK(mi.audio.sample_rate == 8000 && mi.audio.channels == 1);
    CHECK(fabs(mi.duration - 1.0) < 0.01);
    CHECK(strcmp(mi.container, "avi") == 0);
    CHECK(mi.size_bytes == (int64_t)size);
    CHECK(fabs(nxvideo_player_duration(p) - 1.0) < 0.01);

    /* stopped: the first picture is shown, the clock does not move */
    uint64_t now = 5000;
    CHECK(nxvideo_player_current_frame(p, &(nxvideo_frame_info_t){0}) == NXVIDEO_ERROR_AGAIN);
    CHECK(nxvideo_player_update(p, now) == NXVIDEO_SUCCESS);
    CHECK(r.frames == 1 && r.pts[0] == 0);
    CHECK(cur_pts(p) == 0);
    now += 500;
    CHECK(nxvideo_player_update(p, now) == NXVIDEO_SUCCESS);
    CHECK(r.frames == 1);
    CHECK(nxvideo_player_position(p) == 0.0);

    /* play at 10 ms steps: every picture once, in order, nothing dropped */
    CHECK(nxvideo_player_play(p) == NXVIDEO_SUCCESS);
    CHECK(r.nstates == 1 && r.states[0] == NXVIDEO_STATE_PLAYING);
    run(p, &now, 10, 3000);
    CHECK(nxvideo_player_state(p) == NXVIDEO_STATE_ENDED);
    CHECK(r.frames == 10);
    CHECK(r.monotonic);
    for (int i = 0; i < 10 && i < r.frames; i++) CHECK(r.pts[i] == (int64_t)i * 100000);
    nxvideo_player_stats_t st;
    CHECK(nxvideo_player_stats(p, &st) == NXVIDEO_SUCCESS);
    CHECK(st.frames_presented == 10);
    CHECK(st.frames_dropped == 0);
    CHECK(st.decode_errors == 0);
    CHECK(st.audio_frames == 0);        /* no sink */
    CHECK(r.nstates == 2 && r.states[1] == NXVIDEO_STATE_ENDED);
    CHECK(r.progress >= 3);
    CHECK(r.errors == 0);
    CHECK(fabs(nxvideo_player_position(p) - 1.0) < 0.02);
    CHECK(fabs(nxvideo_player_av_offset(p)) <= 10.0);
    CHECK(cur_pts(p) == 900000);

    /* play after the end starts again */
    CHECK(nxvideo_player_play(p) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_position(p) == 0.0);
    CHECK(nxvideo_player_update(p, now) == NXVIDEO_SUCCESS);
    CHECK(cur_pts(p) == 0);

    /* a stall: the late pictures are skipped, the due one is shown */
    now += 550;
    CHECK(nxvideo_player_update(p, now) == NXVIDEO_SUCCESS);
    CHECK(cur_pts(p) == 500000);
    CHECK(nxvideo_player_stats(p, &st) == NXVIDEO_SUCCESS);
    CHECK(st.frames_dropped == 4);      /* 100 .. 400 ms */

    /* pause: the clock stops */
    CHECK(nxvideo_player_pause(p) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_state(p) == NXVIDEO_STATE_PAUSED);
    double pos = nxvideo_player_position(p);
    now += 1000;
    CHECK(nxvideo_player_update(p, now) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_position(p) == pos);

    /* exact seeks while paused */
    CHECK(nxvideo_player_seek(p, 0.35) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_update(p, now) == NXVIDEO_SUCCESS);
    CHECK(cur_pts(p) == 300000);
    CHECK(fabs(nxvideo_player_position(p) - 0.35) < 1e-6);
    CHECK(nxvideo_player_seek(p, 0.95) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_update(p, now) == NXVIDEO_SUCCESS);
    CHECK(cur_pts(p) == 900000);
    CHECK(nxvideo_player_seek(p, 0.0) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_update(p, now) == NXVIDEO_SUCCESS);
    CHECK(cur_pts(p) == 0);
    CHECK(nxvideo_player_seek(p, 99.0) == NXVIDEO_SUCCESS);     /* clamped to the end */
    CHECK(nxvideo_player_position(p) <= 1.0 + 1e-9);
    CHECK(nxvideo_player_seek(p, -1.0) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_player_seek(p, NAN) == NXVIDEO_ERROR_INVALID);

    /* seek while playing, then stop */
    CHECK(nxvideo_player_play(p) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_seek(p, 0.62) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_update(p, now) == NXVIDEO_SUCCESS);
    CHECK(cur_pts(p) == 600000);
    now += 100;
    CHECK(nxvideo_player_update(p, now) == NXVIDEO_SUCCESS);
    CHECK(cur_pts(p) == 700000);
    CHECK(nxvideo_player_stop(p) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_state(p) == NXVIDEO_STATE_STOPPED);
    CHECK(nxvideo_player_update(p, now) == NXVIDEO_SUCCESS);
    CHECK(cur_pts(p) == 0);
    CHECK(nxvideo_player_position(p) == 0.0);

    /* the frame the app holds stays valid after the player moves on */
    nxvideo_frame_info_t held;
    CHECK(nxvideo_player_current_frame(p, &held) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_play(p) == NXVIDEO_SUCCESS);
    run(p, &now, 10, 3000);
    CHECK(held.width == 64 && held.pts_us == 0 && held.data[0] != NULL);
    nxvideo_frame_free(&held);

    /* rate 2: the second takes 500 ms */
    CHECK(nxvideo_player_set_rate(p, 2.0f) == NXVIDEO_SUCCESS);
    rec_reset(&r);
    CHECK(nxvideo_player_play(p) == NXVIDEO_SUCCESS);
    uint64_t t0 = now;
    run(p, &now, 10, 3000);
    CHECK(nxvideo_player_state(p) == NXVIDEO_STATE_ENDED);
    CHECK(now - t0 >= 490 && now - t0 <= 520);
    CHECK(r.frames == 10);
    CHECK(nxvideo_player_set_rate(p, 1.0f) == NXVIDEO_SUCCESS);

    /* loop: keeps playing past the end */
    CHECK(nxvideo_player_set_loop(p, 1) == NXVIDEO_SUCCESS);
    rec_reset(&r);
    CHECK(nxvideo_player_play(p) == NXVIDEO_SUCCESS);
    for (int i = 0; i < 250; i++) { CHECK(nxvideo_player_update(p, now) == NXVIDEO_SUCCESS); now += 10; }
    CHECK(nxvideo_player_state(p) == NXVIDEO_STATE_PLAYING);
    CHECK(r.frames >= 24 && r.frames <= 26);
    CHECK(nxvideo_player_set_loop(p, 0) == NXVIDEO_SUCCESS);

    /* external clock: the app says where its sound is */
    CHECK(nxvideo_player_seek(p, 0.0) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_set_audio_clock(p, 0.43) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_update(p, now) == NXVIDEO_SUCCESS);
    CHECK(cur_pts(p) == 400000);
    now += 100;
    CHECK(nxvideo_player_update(p, now) == NXVIDEO_SUCCESS);
    CHECK(cur_pts(p) == 500000);
    CHECK(nxvideo_player_set_audio_clock(p, -1) == NXVIDEO_SUCCESS);

    /* av offset: pictures 200 ms later */
    CHECK(nxvideo_player_set_av_offset(p, 200) == NXVIDEO_SUCCESS);
    now += 100;
    CHECK(nxvideo_player_update(p, now) == NXVIDEO_SUCCESS);
    CHECK(cur_pts(p) == 500000);       /* clock ~0.63 - 0.2 */
    CHECK(nxvideo_player_set_av_offset(p, 0) == NXVIDEO_SUCCESS);

    CHECK(nxvideo_player_close(p) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_update(p, now) == NXVIDEO_ERROR_STATE);
    CHECK(nxvideo_player_position(p) == 0.0);
    nxvideo_player_destroy(p);
    free(data);
}

static void test_gaps_and_formats(void) {
    nxvideo_player_t p = nxvideo_player_create(NULL);
    rec_t r;
    hook(p, &r);
    uint64_t now = 0;

    /* AVI with empty chunks: 4 pictures, each stays 200 ms */
    CHECK(nxvideo_player_open(p, DATA_DIR "player_gap.avi") == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_play(p) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_update(p, now) == NXVIDEO_SUCCESS);
    now += 150;
    CHECK(nxvideo_player_update(p, now) == NXVIDEO_SUCCESS);
    CHECK(cur_pts(p) == 0);             /* the gap: the picture stays */
    run(p, &now, 10, 3000);
    CHECK(nxvideo_player_state(p) == NXVIDEO_STATE_ENDED);
    CHECK(r.frames == 4);
    CHECK(r.frames >= 4 && r.pts[1] == 200000 && r.pts[2] == 400000 && r.pts[3] == 600000);
    nxvideo_player_stats_t st;
    nxvideo_player_stats(p, &st);
    CHECK(st.frames_dropped == 0);

    /* raw video */
    rec_reset(&r);
    CHECK(nxvideo_player_open(p, DATA_DIR "avi_raw_bgra.avi") == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_play(p) == NXVIDEO_SUCCESS);
    run(p, &now, 10, 3000);
    CHECK(nxvideo_player_state(p) == NXVIDEO_STATE_ENDED);
    CHECK(r.frames == 3);

    /* MP4 / QuickTime: Motion JPEG + PCM */
    rec_reset(&r);
    CHECK(nxvideo_player_open(p, DATA_DIR "mp4_mjpeg_pcm.mov") == NXVIDEO_SUCCESS);
    nxvideo_media_info_t mi;
    CHECK(nxvideo_player_info(p, &mi) == NXVIDEO_SUCCESS);
    CHECK(strcmp(mi.container, "mp4") == 0 && mi.has_audio && mi.has_video);
    CHECK(nxvideo_player_play(p) == NXVIDEO_SUCCESS);
    run(p, &now, 10, 3000);
    CHECK(nxvideo_player_state(p) == NXVIDEO_STATE_ENDED);
    CHECK(r.frames == 10);
    CHECK(r.monotonic);

    nxvideo_player_destroy(p);
}

/* ===================================================================== audio */

/* A sink that "plays" in simulated real time: it holds what was written
 * and consumes sample_rate frames per second of the test clock. */
typedef struct {
    nxvideo_sink_format_t fmt;
    uint64_t *now;
    uint64_t last_ms;
    double queued;          /* frames */
    int rate, channels;
    int paused;
    int64_t total;          /* frames taken */
    int flushes;
    int fail;               /* write returns -1 */
    int limit;              /* take at most this many per write (0: all) */
    float peak;             /* largest |sample| (as -1..1) */
    float first[16000];     /* the first frames taken (channel 0) */
    int nfirst;
} tsink_t;

static void ts_advance(tsink_t *s) {
    uint64_t n = *s->now;
    if (n > s->last_ms && !s->paused && s->rate > 0) {
        s->queued -= (double)(n - s->last_ms) * s->rate / 1000.0;
        if (s->queued < 0) s->queued = 0;
    }
    s->last_ms = n;
}

static int ts_write(void *u, const void *pcm, int frames, int rate, int ch) {
    tsink_t *s = (tsink_t *)u;
    ts_advance(s);
    if (s->fail) return -1;
    if (frames <= 0 || rate <= 0 || ch <= 0 || !pcm) return -1;
    if (s->limit && frames > s->limit) frames = s->limit;
    s->rate = rate;
    s->channels = ch;
    for (int i = 0; i < frames; i++) {
        float v = s->fmt == NXVIDEO_SINK_F32 ? ((const float *)pcm)[i * ch]
                                             : ((const int16_t *)pcm)[i * ch] / 32768.0f;
        if (fabsf(v) > s->peak) s->peak = fabsf(v);
        if (s->nfirst < 16000) s->first[s->nfirst++] = v;
    }
    s->queued += frames;
    s->total += frames;
    return frames;
}
static int ts_queued(void *u) {
    tsink_t *s = (tsink_t *)u;
    ts_advance(s);
    return s->rate ? (int)(s->queued * 1000.0 / s->rate) : 0;
}
static void ts_flush(void *u) { tsink_t *s = (tsink_t *)u; s->queued = 0; s->flushes++; }
static void ts_pause(void *u, int paused) { tsink_t *s = (tsink_t *)u; ts_advance(s); s->paused = paused; }

static nxvideo_audio_sink_t make_sink(tsink_t *s, nxvideo_sink_format_t fmt, uint64_t *now) {
    memset(s, 0, sizeof *s);
    s->fmt = fmt;
    s->now = now;
    s->last_ms = *now;
    nxvideo_audio_sink_t k;
    k.user = s;
    k.format = fmt;
    k.write = ts_write;
    k.queued_ms = ts_queued;
    k.flush = ts_flush;
    k.pause = ts_pause;
    return k;
}

static void test_audio(void) {
    static tsink_t ts;
    uint64_t now = 100000;
    nxvideo_player_t p = nxvideo_player_create(NULL);
    rec_t r;
    hook(p, &r);
    CHECK(nxvideo_player_open(p, DATA_DIR "avi_mjpeg_pcm.avi") == NXVIDEO_SUCCESS);
    nxvideo_audio_sink_t k = make_sink(&ts, NXVIDEO_SINK_F32, &now);
    CHECK(nxvideo_player_set_audio_sink(p, &k) == NXVIDEO_SUCCESS);

    /* stopped: no sound is written */
    CHECK(nxvideo_player_update(p, now) == NXVIDEO_SUCCESS);
    CHECK(ts.total == 0);

    CHECK(nxvideo_player_play(p) == NXVIDEO_SUCCESS);
    int updates = run(p, &now, 10, 5000);
    CHECK(nxvideo_player_state(p) == NXVIDEO_STATE_ENDED);
    CHECK(ts.total == 8000);            /* 1 s at 8 kHz, every frame once */
    CHECK(ts.rate == 8000 && ts.channels == 1);
    CHECK(ts.queued < 1.0);              /* ended only after the sink played it all */
    CHECK(updates >= 95 && updates <= 110);
    CHECK(r.frames == 10);
    nxvideo_player_stats_t st;
    nxvideo_player_stats(p, &st);
    CHECK(st.audio_frames == 8000);
    CHECK(st.frames_dropped == 0);
    /* a 440 Hz sine from ffmpeg's sine source (amplitude 1/8) */
    CHECK(ts.peak > 0.1f && ts.peak < 0.15f);
    {
        int crossings = 0;
        for (int i = 1; i < ts.nfirst && i < 8000; i++)
            if ((ts.first[i - 1] < 0) != (ts.first[i] < 0)) crossings++;
        CHECK(crossings >= 870 && crossings <= 890);    /* 2 per period, 440 periods */
    }

    /* the sink is the clock: a sink that stops consuming holds the picture */
    CHECK(nxvideo_player_seek(p, 0.0) == NXVIDEO_SUCCESS);
    k = make_sink(&ts, NXVIDEO_SINK_F32, &now);
    CHECK(nxvideo_player_set_audio_sink(p, &k) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_play(p) == NXVIDEO_SUCCESS);
    for (int i = 0; i < 30; i++) { nxvideo_player_update(p, now); now += 10; }
    ts.paused = 1;                      /* the device stalls */
    int64_t before = cur_pts(p);
    for (int i = 0; i < 50; i++) { nxvideo_player_update(p, now); now += 10; }
    CHECK(cur_pts(p) == before);
    CHECK(nxvideo_player_state(p) == NXVIDEO_STATE_PLAYING);
    ts.paused = 0;
    ts.last_ms = now;
    run(p, &now, 10, 5000);
    CHECK(nxvideo_player_state(p) == NXVIDEO_STATE_ENDED);
    CHECK(ts.total == 8000);

    /* seek with sound: only the rest of the sound is written */
    k = make_sink(&ts, NXVIDEO_SINK_S16, &now);
    CHECK(nxvideo_player_set_audio_sink(p, &k) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_set_volume(p, 0.5f) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_seek(p, 0.5) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_play(p) == NXVIDEO_SUCCESS);
    run(p, &now, 10, 5000);
    CHECK(nxvideo_player_state(p) == NXVIDEO_STATE_ENDED);
    CHECK(ts.total >= 3990 && ts.total <= 4010);
    CHECK(ts.peak > 0.05f && ts.peak < 0.075f);         /* half volume */

    /* pause keeps the queue and goes on where it was */
    k = make_sink(&ts, NXVIDEO_SINK_F32, &now);
    CHECK(nxvideo_player_set_audio_sink(p, &k) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_play(p) == NXVIDEO_SUCCESS);   /* from the start */
    for (int i = 0; i < 40; i++) { nxvideo_player_update(p, now); now += 10; }
    CHECK(nxvideo_player_pause(p) == NXVIDEO_SUCCESS);
    nxvideo_player_update(p, now);
    CHECK(ts.paused == 1);
    now += 2000;
    nxvideo_player_update(p, now);
    CHECK(nxvideo_player_play(p) == NXVIDEO_SUCCESS);
    run(p, &now, 10, 5000);
    CHECK(nxvideo_player_state(p) == NXVIDEO_STATE_ENDED);
    CHECK(ts.total == 8000);            /* nothing lost, nothing twice */

    /* muted: silence of the right length */
    k = make_sink(&ts, NXVIDEO_SINK_F32, &now);
    CHECK(nxvideo_player_set_audio_sink(p, &k) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_set_muted(p, 1) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_play(p) == NXVIDEO_SUCCESS);
    run(p, &now, 10, 5000);
    CHECK(ts.total == 8000 && ts.peak == 0.0f);
    CHECK(nxvideo_player_set_muted(p, 0) == NXVIDEO_SUCCESS);

    /* a sink that takes little at a time */
    k = make_sink(&ts, NXVIDEO_SINK_F32, &now);
    ts.limit = 37;
    CHECK(nxvideo_player_set_audio_sink(p, &k) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_play(p) == NXVIDEO_SUCCESS);
    run(p, &now, 10, 5000);
    CHECK(nxvideo_player_state(p) == NXVIDEO_STATE_ENDED);
    CHECK(ts.total == 8000);

    /* a sink that fails: reported once, the video plays on */
    k = make_sink(&ts, NXVIDEO_SINK_F32, &now);
    ts.fail = 1;
    CHECK(nxvideo_player_set_audio_sink(p, &k) == NXVIDEO_SUCCESS);
    rec_reset(&r);
    CHECK(nxvideo_player_play(p) == NXVIDEO_SUCCESS);
    run(p, &now, 10, 5000);
    CHECK(nxvideo_player_state(p) == NXVIDEO_STATE_ENDED);
    CHECK(r.errors == 1);
    CHECK(r.frames == 10);

    /* rate 2: no sound, the system clock drives the video */
    k = make_sink(&ts, NXVIDEO_SINK_F32, &now);
    CHECK(nxvideo_player_set_audio_sink(p, &k) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_set_rate(p, 2.0f) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_play(p) == NXVIDEO_SUCCESS);
    uint64_t t0 = now;
    run(p, &now, 10, 5000);
    CHECK(ts.total == 0);
    CHECK(now - t0 >= 490 && now - t0 <= 520);
    CHECK(nxvideo_player_set_rate(p, 1.0f) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_set_audio_sink(p, NULL) == NXVIDEO_SUCCESS);
    nxvideo_player_destroy(p);

    /* audio only (u8 stereo, 11025 Hz, 0.2 s) */
    p = nxvideo_player_create(NULL);
    hook(p, &r);
    CHECK(nxvideo_player_open(p, DATA_DIR "avi_pcm_u8.avi") == NXVIDEO_SUCCESS);
    nxvideo_media_info_t mi;
    CHECK(nxvideo_player_info(p, &mi) == NXVIDEO_SUCCESS);
    CHECK(!mi.has_video && mi.has_audio);
    k = make_sink(&ts, NXVIDEO_SINK_F32, &now);
    CHECK(nxvideo_player_set_audio_sink(p, &k) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_play(p) == NXVIDEO_SUCCESS);
    run(p, &now, 10, 5000);
    CHECK(nxvideo_player_state(p) == NXVIDEO_STATE_ENDED);
    CHECK(ts.total == 2205 && ts.channels == 2 && ts.rate == 11025);
    CHECK(r.frames == 0);
    nxvideo_frame_info_t f;
    CHECK(nxvideo_player_current_frame(p, &f) == NXVIDEO_ERROR_AGAIN);
    /* audio only without a sink still ends, on the system clock */
    CHECK(nxvideo_player_set_audio_sink(p, NULL) == NXVIDEO_SUCCESS);
    t0 = now;
    CHECK(nxvideo_player_play(p) == NXVIDEO_SUCCESS);
    run(p, &now, 10, 5000);
    CHECK(nxvideo_player_state(p) == NXVIDEO_STATE_ENDED);
    CHECK(now - t0 >= 190 && now - t0 <= 220);
    nxvideo_player_destroy(p);
}

/* ===================================================================== callbacks re-entering */

typedef struct {
    nxvideo_player_t p;
    int calls;
    nxvideo_error_t upd, close_r, open_r;
} reent_t;

static void reent_frame(void *ud, const nxvideo_frame_info_t *f) {
    reent_t *r = (reent_t *)ud;
    (void)f;
    r->calls++;
    nxvideo_player_destroy(r->p);                       /* refused */
    r->upd = nxvideo_player_update(r->p, 0);
    r->close_r = nxvideo_player_close(r->p);
    r->open_r = nxvideo_player_open(r->p, DATA_DIR "player_gap.avi");
    if (r->calls == 3) nxvideo_player_pause(r->p);      /* allowed */
}

static void test_reentry(void) {
    reent_t re;
    memset(&re, 0, sizeof re);
    re.p = nxvideo_player_create(NULL);
    nxvideo_player_on_frame(re.p, reent_frame, &re);
    CHECK(nxvideo_player_open(re.p, DATA_DIR "avi_mjpeg_pcm.avi") == NXVIDEO_SUCCESS);
    CHECK(nxvideo_player_play(re.p) == NXVIDEO_SUCCESS);
    uint64_t now = 0;
    run(re.p, &now, 10, 3000);
    CHECK(re.calls == 3);
    CHECK(re.upd == NXVIDEO_ERROR_STATE && re.close_r == NXVIDEO_ERROR_STATE && re.open_r == NXVIDEO_ERROR_STATE);
    CHECK(nxvideo_player_state(re.p) == NXVIDEO_STATE_PAUSED);
    nxvideo_player_destroy(re.p);
}

/* ===================================================================== hostile input */

static void play_damaged(const uint8_t *buf, size_t len, uint64_t *now, int *opened) {
    static tsink_t ts;
    nxvideo_player_t p = nxvideo_player_create(NULL);
    if (!p) { CHECK(p != NULL); return; }
    nxvideo_error_t e = nxvideo_player_open_memory(p, buf, len);
    if (e == NXVIDEO_SUCCESS) {
        (*opened)++;
        nxvideo_audio_sink_t k = make_sink(&ts, (len & 1) ? NXVIDEO_SINK_S16 : NXVIDEO_SINK_F32, now);
        nxvideo_player_set_audio_sink(p, &k);
        nxvideo_player_play(p);
        for (int i = 0; i < 120; i++) {
            if (nxvideo_player_update(p, *now) != NXVIDEO_SUCCESS) break;
            if (nxvideo_player_state(p) != NXVIDEO_STATE_PLAYING) break;
            *now += 25;
            if (i == 20) nxvideo_player_seek(p, 0.3);
        }
        nxvideo_state_t s = nxvideo_player_state(p);
        int ok = s == NXVIDEO_STATE_PLAYING || s == NXVIDEO_STATE_ENDED || s == NXVIDEO_STATE_ERROR;
        if (!ok) CHECK(ok);
        double pos = nxvideo_player_position(p);
        if (!(pos >= 0.0)) CHECK(pos >= 0.0);
    } else {
        int ok = e < 0 && strlen(nxvideo_player_last_error(p)) > 0;
        if (!ok) CHECK(ok);
    }
    nxvideo_player_destroy(p);
}

static void test_hostile(void) {
    static const char *files[] = { "avi_mjpeg_pcm.avi", "mp4_mjpeg_pcm.mov", "player_gap.avi",
                                   "avi_raw_yuv420p.avi", "avi_pcm_u8.avi" };
    uint64_t now = 0;
    for (size_t fi = 0; fi < sizeof files / sizeof files[0]; fi++) {
        size_t size;
        uint8_t *data = read_file(files[fi], &size);
        CHECK(data != NULL);
        if (!data) continue;
        int opened = 0, runs = 0;
        uint8_t *buf = (uint8_t *)malloc(size);
        /* truncated */
        size_t step = size / 60 + 1;
        for (size_t len = 1; len < size; len += step) {
            memcpy(buf, data, len);
            play_damaged(buf, len, &now, &opened);
            runs++;
        }
        /* bytes flipped */
        for (int it = 0; it < 120; it++) {
            memcpy(buf, data, size);
            int flips = 1 + (int)(rnd() % 8);
            for (int k = 0; k < flips; k++) buf[rnd() % size] ^= (uint8_t)(1u << (rnd() % 8));
            play_damaged(buf, size, &now, &opened);
            runs++;
        }
        printf("  %s: %d damaged copies, %d opened and played\n", files[fi], runs, opened);
        CHECK(opened > 0);
        free(buf);
        free(data);
    }
}

int main(void) {
    test_api_basics();
    test_play_video();
    test_gaps_and_formats();
    test_audio();
    test_reentry();
    test_hostile();
    printf("nxvideo_player_test: %d checks, %d failed -> %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    printf("RESULT: %s\n", g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
