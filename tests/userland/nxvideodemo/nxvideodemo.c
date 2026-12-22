/*
 * nxvideodemo - NXVideo in a window on NeolyxOS
 *
 * Plays the two clips built into the program, one after the other, through
 * the timed player, scaled into a 320x240 window with libnxwindow:
 *   clip.avi       160x120 Motion JPEG, 15 fps, 3 s, with 8 kHz PCM sound
 *                  that is not played (there is no audio output for apps yet)
 *   clip_h264.mp4  320x180 H.264 High profile with B-frames, 24 fps, 3 s
 * The app's loop drives the player with the system clock
 * (nxvideo_platform_time_ms -> nxsys_time).
 *
 * Serial log:
 *   "[NXVIDEODEMO] info ..."      what the demuxer found
 *   "[NXVIDEODEMO] played ..."    pictures shown / dropped, decode time
 *   "[NXVIDEODEMO] RESULT: PASS"  when both clips played to the end with every
 *                                 picture shown or skipped as late, no decode
 *                                 error, the picture drawn inside its box and
 *                                 the letterbox bars left alone
 *   ("RESULT: FAIL (...)" and exit 1 otherwise)
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "nxwindow.h"
#include "nxvideo/nxvideo.h"
#include "clip_data.h"          /* generated from clip.avi: clip_avi[], clip_avi_len */
#include "clip_h264_data.h"     /* generated from clip_h264.mp4: clip_h264_mp4[], clip_h264_mp4_len */

#define WIN_W        320
#define WIN_H        240
#define MAX_RUN_MS   30000
#define BG           0xFF141820u    /* XRGB: the letterbox colour */

typedef struct {
    int new_picture;            /* the player presented a picture not drawn yet */
} app_t;

static void on_frame(void *ud, const nxvideo_frame_info_t *f) {
    (void)f;
    ((app_t *)ud)->new_picture = 1;
}

static void on_error(void *ud, nxvideo_error_t e, const char *msg) {
    (void)ud;
    printf("[NXVIDEODEMO] player error %d: %s\n", (int)e, msg ? msg : "?");
}

static int fail(const char *why) {
    printf("[NXVIDEODEMO] RESULT: FAIL (%s)\n", why);
    return 1;
}

/* Draw the current picture letterboxed into the window buffer. Returns the
 * decode-and-scale time in ms, or -1 on failure. */
static long draw(nxvideo_player_t p, const nxw_frame_t *f, int32_t *bx, int32_t *by, int32_t *bw, int32_t *bh) {
    nxvideo_frame_info_t pic;
    if (nxvideo_player_current_frame(p, &pic) != NXVIDEO_SUCCESS) return -1;
    int32_t W = (int32_t)f->width, H = (int32_t)f->height;
    nxvideo_fit_rect(pic.width, pic.height, W, H, bx, by, bw, bh);
    uint64_t t0 = nxvideo_platform_time_ms();
    for (int32_t y = 0; y < H; y++) {
        uint32_t *row = f->pixels + (size_t)y * (f->stride / 4u);
        for (int32_t x = 0; x < W; x++)
            if (y < *by || y >= *by + *bh || x < *bx || x >= *bx + *bw) row[x] = BG;
    }
    uint8_t *dst = (uint8_t *)f->pixels + (size_t)*by * f->stride + (size_t)*bx * 4u;
    nxvideo_error_t e = nxvideo_frame_to_bgra(&pic, dst, *bw, *bh, (int32_t)f->stride, NXVIDEO_SCALE_BILINEAR);
    nxvideo_frame_free(&pic);
    if (e != NXVIDEO_SUCCESS) {
        printf("[NXVIDEODEMO] convert failed: %s\n", nxvideo_error_string(e));
        return -1;
    }
    return (long)(nxvideo_platform_time_ms() - t0);
}

/* One built-in clip and what a complete playback of it looks like. */
typedef struct {
    const char          *name;
    const unsigned char *data;
    unsigned             len;
    int32_t              width, height;
    unsigned             frames;        /* pictures in the clip */
    unsigned             min_ms;        /* a real-time playback takes at least this */
} clip_t;

/* Play one clip to its end in the window. Returns 0, or 1 after printing
 * the RESULT: FAIL line. */
static int play_clip(const clip_t *clip, nxw_window_t *win) {
    app_t app;
    nxw_event_t ev;
    int busy = 0, quit = 0, r, drawn = 0, checked = 0;
    long draw_ms_total = 0, draw_ms_max = 0;
    int32_t bx = 0, by = 0, bw = 0, bh = 0;

    memset(&app, 0, sizeof app);
    printf("[NXVIDEODEMO] clip %s, %u bytes\n", clip->name, clip->len);

    nxvideo_player_t p = nxvideo_player_create(NULL);
    if (!p) return fail("player_create");
    nxvideo_player_on_frame(p, on_frame, &app);
    nxvideo_player_on_error(p, on_error, &app);
    nxvideo_error_t e = nxvideo_player_open_memory(p, clip->data, clip->len);
    if (e != NXVIDEO_SUCCESS) {
        printf("[NXVIDEODEMO] open: %s\n", nxvideo_player_last_error(p));
        return fail("open");
    }
    nxvideo_media_info_t mi;
    if (nxvideo_player_info(p, &mi) != NXVIDEO_SUCCESS) return fail("info");
    printf("[NXVIDEODEMO] info: %s, video %s %dx%d %d.%02d fps, audio %s %d Hz %d ch (%s), %d ms\n",
           mi.container, mi.video.codec_name, (int)mi.video.width, (int)mi.video.height,
           (int)mi.video.fps, (int)(mi.video.fps * 100) % 100,
           mi.has_audio ? mi.audio.codec_name : "-", (int)mi.audio.sample_rate, (int)mi.audio.channels,
           mi.audio.decodable ? "decodable, no output yet" : "not decodable", (int)(mi.duration * 1000));
    if (!mi.has_video || mi.video.width != clip->width || mi.video.height != clip->height)
        return fail("unexpected clip");

    uint64_t start = nxvideo_platform_time_ms();
    if (nxvideo_player_play(p) != NXVIDEO_SUCCESS) return fail("play");

    while (!quit) {
        uint64_t now = nxvideo_platform_time_ms();
        if (now - start > MAX_RUN_MS) { printf("[NXVIDEODEMO] timed out\n"); break; }

        while ((r = nxw_poll_event(&ev)) > 0) {
            if (ev.type == NXW_EV_CLOSE || ev.type == NXW_EV_DISCONNECTED) quit = 1;
            else if (ev.type == NXW_EV_FRAME) busy = 0;
            else if (ev.type == NXW_EV_CONFIGURE) app.new_picture = 1;
        }
        if (quit) break;

        e = nxvideo_player_update(p, now);
        if (e != NXVIDEO_SUCCESS) {
            printf("[NXVIDEODEMO] update: %s\n", nxvideo_player_last_error(p));
            return fail("update");
        }
        if (nxvideo_player_state(p) == NXVIDEO_STATE_ENDED) break;

        if (!app.new_picture || busy) {
            /* nothing to draw, or the last commit is not on screen yet */
            if (nxw_wait_event(&ev, 5) > 0) {
                if (ev.type == NXW_EV_FRAME) busy = 0;
                else if (ev.type == NXW_EV_CLOSE || ev.type == NXW_EV_DISCONNECTED) quit = 1;
                else if (ev.type == NXW_EV_CONFIGURE) app.new_picture = 1;
            }
            continue;
        }

        nxw_frame_t f;
        r = nxw_frame_begin(win, &f);
        if (r == -NXW_EBUSY) { busy = 1; continue; }
        if (r != 0) { printf("[NXVIDEODEMO] frame_begin %d\n", r); return fail("frame_begin"); }
        long ms = draw(p, &f, &bx, &by, &bw, &bh);
        if (ms < 0) return fail("draw");
        draw_ms_total += ms;
        if (ms > draw_ms_max) draw_ms_max = ms;
        app.new_picture = 0;

        if (!checked && drawn == 10) {
            /* the bars keep the background; the picture is not one flat colour */
            uint32_t bar = f.pixels[0];
            const uint32_t *mid = f.pixels + (size_t)(by + bh / 2) * (f.stride / 4u);
            uint32_t distinct = 0, prev = mid[bx];
            for (int32_t x = bx; x < bx + bw; x++) { if (mid[x] != prev) distinct++; prev = mid[x]; }
            printf("[NXVIDEODEMO] picture at %d,%d %dx%d; corner %08x; %u colour changes across the middle row\n",
                   (int)bx, (int)by, (int)bw, (int)bh, (unsigned)bar, (unsigned)distinct);
            if ((bw < WIN_W && bar != BG) || distinct < 8) return fail("picture check");
            checked = 1;
        }
        r = nxw_frame_commit(win, NULL, 0);
        if (r != 0) { printf("[NXVIDEODEMO] frame_commit %d\n", r); return fail("frame_commit"); }
        busy = 1;
        drawn++;
    }

    uint64_t took = nxvideo_platform_time_ms() - start;
    nxvideo_player_stats_t st;
    nxvideo_player_stats(p, &st);
    printf("[NXVIDEODEMO] played in %u ms: %u pictures shown, %u dropped, %u decode errors; "
           "%d drawn, scale+draw avg %ld ms max %ld ms\n",
           (unsigned)took, (unsigned)st.frames_presented, (unsigned)st.frames_dropped,
           (unsigned)st.decode_errors, drawn, drawn ? draw_ms_total / drawn : 0, draw_ms_max);

    int ended = nxvideo_player_state(p) == NXVIDEO_STATE_ENDED;
    nxvideo_player_destroy(p);

    if (!ended) return fail("did not reach the end");
    if (st.decode_errors != 0) return fail("decode errors");
    if (st.frames_presented + st.frames_dropped != clip->frames) return fail("pictures lost");
    if (st.frames_presented < clip->frames / 3) return fail("too few pictures shown");
    if (!checked) return fail("picture never checked");
    if (took < clip->min_ms) return fail("played faster than real time");
    return 0;
}

int main(void) {
    const clip_t clips[] = {
        { "clip.avi (Motion JPEG)", clip_avi,      clip_avi_len,      160, 120, 45, 2900 },
        { "clip_h264.mp4 (H.264)",  clip_h264_mp4, clip_h264_mp4_len, 320, 180, 72, 2900 },
    };
    nxw_display_info_t info;
    nxw_window_t *win = NULL;
    nxw_window_desc_t wd;
    int r;

    printf("[NXVIDEODEMO] start, NXVideo %s\n", nxvideo_version());
    r = nxw_connect(&info);
    if (r != 0) { printf("[NXVIDEODEMO] nxw_connect %d\n", r); return fail("connect"); }
    memset(&wd, 0, sizeof wd);
    wd.title = "NXVideo demo";
    wd.width = WIN_W; wd.height = WIN_H;
    wd.x = NXW_POS_AUTO; wd.y = NXW_POS_AUTO;
    r = nxw_window_create(&wd, &win);
    if (r != 0) { printf("[NXVIDEODEMO] window create %d\n", r); return fail("window"); }

    for (unsigned i = 0; i < sizeof clips / sizeof clips[0]; i++) {
        if (play_clip(&clips[i], win) != 0) return 1;
    }
    nxw_window_destroy(win);
    nxw_disconnect();
    printf("[NXVIDEODEMO] RESULT: PASS\n");
    return 0;
}
