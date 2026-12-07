/*
 * NXVideo - the timed player (nxvideo.h)
 *
 * No threads and no clock of its own: the app calls
 * nxvideo_player_update(player, now_ms) from its loop and the player does
 * one bounded slice of work there:
 *
 *   1. work out the media clock (system time scaled by the rate, the audio
 *      sink when one plays, or the app's external audio clock),
 *   2. feed the audio sink up to about AUDIO_AHEAD_MS of sound,
 *   3. decode the pictures that are due, skip packets that are already late
 *      (intra-only codecs: every packet decodes on its own), and present the
 *      newest due picture once,
 *   4. notice the end (stop, or loop back to the start).
 *
 * Each update decodes at most UPDATE_DECODES packets, so a slow machine
 * drops pictures instead of freezing the app.
 *
 * Callbacks run inside player calls. They may read the player and call
 * play / pause / seek / set_*; they may not open, close, destroy or update
 * the same player (those calls return NXVIDEO_ERROR_STATE there).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxv_internal.h"

#include <stdlib.h>
#include <string.h>

#define UPDATE_DECODES      8       /* video packets decoded per update, at most */
#define UPDATE_PACKETS      1024    /* video packets read (decoded or skipped) per update */
#define AUDIO_AHEAD_MS      250     /* keep this much sound queued in the sink */
#define AUDIO_STEPS         64      /* audio loop iterations per update */
#define AUDIO_SKIPS         512     /* audio packets skipped (before a seek point) per update */
#define AUDIO_MAX_SAMPLES   (4u * 1024 * 1024)  /* floats held from one decoded audio packet */
#define SINK_CHUNK          1024    /* frames per sink write */
#define SINK_MAX_QUEUED_MS  60000   /* larger queued_ms() answers are treated as this */
#define PROGRESS_STEP_US    250000
#define MAX_TIME_US         ((int64_t)1000000 * 3600 * 24 * 365)   /* one year */

struct nxvideo_player {
    nxvideo_player_config_t cfg;        /* volume, loop, muted, rate (never 0) */
    nxvideo_state_t     state;
    int                 is_open;
    int                 in_cb;          /* > 0 while a callback runs */
    int                 in_update;

    /* source */
    nxvideo_demuxer_t   dmx;
    int                 vidx, aidx;     /* stream numbers, -1 when absent or not played */
    const nxvideo_stream_t *vs, *as;
    nxvideo_decoder_t   vdec, adec;
    int                 v_intra;        /* the video codec's packets decode on their own */
    int64_t             duration_us;
    int64_t             v_frame_us;     /* nominal picture duration, for frames that carry none */
    nxvideo_media_info_t info;

    /* video */
    nxvideo_packet_t    vpkt;
    int                 vpkt_held;      /* vpkt was read and not yet taken by the decoder */
    int                 v_eof;          /* the demuxer has no more video; drain was sent */
    int                 v_done;         /* the decoder returned EOF after the drain */
    nxvideo_frame_info_t cur, next;
    int                 have_cur, have_next, cur_shown;
    int64_t             v_end_us;       /* end of the last picture decoded */
    int64_t             seek_target_us; /* pictures ending at or before it are not shown; -1: none */
    int                 budget_dec, budget_pkt;

    /* clock */
    int64_t             clock_us;       /* media time at the last update */
    int64_t             base_media_us;  /* media time at base_now_ms */
    uint64_t            base_now_ms;
    int                 anchor_pending; /* set base_now_ms at the next update */
    int                 ext_on, ext_pending;
    int64_t             ext_us;
    uint64_t            ext_ms;
    int64_t             av_offset_us;
    double              last_av_ms;

    /* audio */
    nxvideo_audio_sink_t sink;
    int                 have_sink;
    int                 audio_failed;   /* the sink refused: video runs on the system clock */
    int                 a_eof, a_done;
    nxvideo_packet_t    apkt;
    float              *apend;          /* decoded audio not yet taken by the sink */
    size_t              apend_cap;      /* floats */
    int32_t             apend_frames, apos, ach, arate;
    int64_t             apend_pts_us;   /* time of apend frame 0 */
    int64_t             audio_min_us;   /* sound before this is thrown away (seek, resync) */
    int64_t             audio_end_us;   /* end of the sound the sink has taken */
    int                 audio_started;  /* the sink has taken sound since the last resync */
    int                 sink_paused;
    int                 audio_was_active;
    union {
        float           f[SINK_CHUNK * NXVIDEO_MAX_CHANNELS];
        int16_t         s[SINK_CHUNK * NXVIDEO_MAX_CHANNELS];
    } scratch;

    /* callbacks */
    nxvideo_frame_cb    on_frame;    void *on_frame_ud;
    nxvideo_state_cb    on_state;    void *on_state_ud;
    nxvideo_error_cb    on_error;    void *on_error_ud;
    nxvideo_progress_cb on_progress; void *on_progress_ud;
    int64_t             last_progress_us;

    nxvideo_player_stats_t stats;
    char                err[160];
};

/* ===========================================================================
 * Small helpers
 * =========================================================================*/

static void set_error(nxvideo_player_t p, const char *a, const char *b) {
    p->err[0] = '\0';
    nxv_append_str(p->err, sizeof p->err, a);
    if (b) nxv_append_str(p->err, sizeof p->err, b);
}

/* Record an error and tell the app. The player goes on. */
static void report(nxvideo_player_t p, nxvideo_error_t e, const char *a, const char *b) {
    set_error(p, a, b);
    if (p->on_error) {
        p->in_cb++;
        p->on_error(p->on_error_ud, e, p->err);
        p->in_cb--;
    }
}

static void set_state(nxvideo_player_t p, nxvideo_state_t s) {
    if (p->state == s) return;
    p->state = s;
    if (p->on_state) {
        p->in_cb++;
        p->on_state(p->on_state_ud, s);
        p->in_cb--;
    }
}

static int64_t clamp_time(int64_t t, int64_t max) {
    if (t < 0) return 0;
    if (max > 0 && t > max) return max;
    return t;
}

static int64_t frame_end_us(const nxvideo_player_t p, const nxvideo_frame_info_t *f) {
    int64_t d = f->duration_us > 0 ? f->duration_us : p->v_frame_us;
    return f->pts_us + d;
}

/* Frames per second -> microseconds per frame; 1/25 s when unknown. */
static int64_t nominal_frame_us(const nxvideo_stream_t *s) {
    if (s && s->frame_rate.num > 0 && s->frame_rate.den > 0) {
        int64_t us = (int64_t)nxv_muldiv(1000000u, (uint64_t)s->frame_rate.den, (uint64_t)s->frame_rate.num);
        if (us > 0 && us <= 10000000) return us;
    }
    return 40000;
}

static int audio_active(const nxvideo_player_t p) {
    return p->is_open && p->adec && p->have_sink && !p->audio_failed &&
           p->cfg.playback_rate == 1.0f && p->state == NXVIDEO_STATE_PLAYING;
}

static int sink_queued_ms(nxvideo_player_t p) {
    if (!p->sink.queued_ms) return 0;
    int q = p->sink.queued_ms(p->sink.user);
    if (q < 0) return 0;
    if (q > SINK_MAX_QUEUED_MS) return SINK_MAX_QUEUED_MS;
    return q;
}

/* Forget decoded sound that the sink has not taken. */
static void audio_reset(nxvideo_player_t p, int64_t min_us) {
    p->apend_frames = 0;
    p->apos = 0;
    p->audio_min_us = min_us;
    p->audio_started = 0;
}

static void sink_flush(nxvideo_player_t p) {
    if (p->have_sink && p->sink.flush) p->sink.flush(p->sink.user);
}

static void sink_pause(nxvideo_player_t p, int paused) {
    if (!p->have_sink || p->sink_paused == paused) return;
    p->sink_paused = paused;
    if (p->sink.pause) p->sink.pause(p->sink.user, paused);
}

/* Restart the clock from clock_us at the next update. */
static void reanchor(nxvideo_player_t p) {
    p->base_media_us = p->clock_us;
    p->anchor_pending = 1;
}

/* ===========================================================================
 * Create / destroy / open / close
 * =========================================================================*/

static int config_ok(const nxvideo_player_config_t *c) {
    if (!(c->volume >= 0.0f && c->volume <= 1.0f)) return 0;
    if (c->playback_rate != 0.0f && !(c->playback_rate >= 0.25f && c->playback_rate <= 4.0f)) return 0;
    return 1;
}

nxvideo_player_t nxvideo_player_create(const nxvideo_player_config_t *config) {
    if (config && !config_ok(config)) return NULL;
    nxvideo_player_t p = (nxvideo_player_t)calloc(1, sizeof *p);
    if (!p) return NULL;
    if (config) {
        p->cfg = *config;
    } else {
        p->cfg.volume = 1.0f;
    }
    if (p->cfg.playback_rate == 0.0f) p->cfg.playback_rate = 1.0f;
    p->cfg.loop = p->cfg.loop ? 1 : 0;
    p->cfg.muted = p->cfg.muted ? 1 : 0;
    p->state = NXVIDEO_STATE_STOPPED;
    p->vidx = p->aidx = -1;
    p->seek_target_us = -1;
    nxvideo_packet_init(&p->vpkt);
    nxvideo_packet_init(&p->apkt);
    return p;
}

static void close_media(nxvideo_player_t p) {
    if (p->is_open) {
        sink_flush(p);
        sink_pause(p, 0);
    }
    nxvideo_frame_free(&p->cur);
    nxvideo_frame_free(&p->next);
    if (p->vdec) nxvideo_decoder_destroy(p->vdec);
    if (p->adec) nxvideo_decoder_destroy(p->adec);
    if (p->dmx) nxvideo_demuxer_close(p->dmx);
    nxvideo_packet_free(&p->vpkt);
    nxvideo_packet_free(&p->apkt);
    free(p->apend);

    /* keep: config, callbacks, sink, last error */
    p->dmx = NULL; p->vdec = p->adec = NULL; p->vs = p->as = NULL;
    p->vidx = p->aidx = -1;
    p->is_open = 0;
    p->v_intra = 0;
    p->duration_us = 0;
    p->v_frame_us = 40000;
    memset(&p->info, 0, sizeof p->info);
    p->vpkt_held = p->v_eof = p->v_done = 0;
    p->have_cur = p->have_next = p->cur_shown = 0;
    p->v_end_us = 0;
    p->seek_target_us = -1;
    p->clock_us = p->base_media_us = 0;
    p->anchor_pending = 1;
    p->ext_on = p->ext_pending = 0;
    p->last_av_ms = 0;
    p->audio_failed = 0;
    p->a_eof = p->a_done = 0;
    p->apend = NULL; p->apend_cap = 0;
    p->ach = p->arate = 0;
    audio_reset(p, 0);
    p->audio_end_us = 0;
    p->audio_was_active = 0;
    p->last_progress_us = -PROGRESS_STEP_US;
    memset(&p->stats, 0, sizeof p->stats);
    p->state = NXVIDEO_STATE_STOPPED;
}

void nxvideo_player_destroy(nxvideo_player_t p) {
    if (!p) return;
    if (p->in_cb || p->in_update) {
        /* Freeing the player under its own call would crash that call. */
        set_error(p, "destroy refused: called from a player callback", NULL);
        return;
    }
    close_media(p);
    free(p);
}

nxvideo_error_t nxvideo_player_close(nxvideo_player_t p) {
    if (!p) return NXVIDEO_ERROR_INVALID;
    if (p->in_cb || p->in_update) return NXVIDEO_ERROR_STATE;
    close_media(p);
    return NXVIDEO_SUCCESS;
}

static void fill_info(nxvideo_player_t p) {
    nxvideo_media_info_t *mi = &p->info;
    memset(mi, 0, sizeof *mi);
    mi->duration = (double)p->duration_us / 1e6;
    mi->size_bytes = nxvideo_demuxer_size(p->dmx);
    nxv_copy_name(mi->container, sizeof mi->container, nxvideo_demuxer_container(p->dmx));
    if (p->vs) {
        const nxvideo_stream_t *s = p->vs;
        mi->has_video = 1;
        mi->video.codec = s->codec;
        mi->video.width = s->width;
        mi->video.height = s->height;
        if (s->frame_rate.num > 0 && s->frame_rate.den > 0)
            mi->video.fps = (double)s->frame_rate.num / (double)s->frame_rate.den;
        mi->video.duration = (double)s->duration_us / 1e6;
        mi->video.bitrate = s->bitrate;
        mi->video.bit_depth = 8;
        /* Raw video says what it decodes to; for compressed video this is a
         * guess until the first picture is decoded (then it is exact). */
        mi->video.pixel_format = s->codec == NXVIDEO_CODEC_RAWVIDEO ? s->raw_format : NXVIDEO_PIXEL_YUV420P;
        nxv_copy_name(mi->video.codec_name, sizeof mi->video.codec_name, s->codec_name);
        mi->video.decodable = p->vdec != NULL;
    }
    if (p->as) {
        const nxvideo_stream_t *s = p->as;
        mi->has_audio = 1;
        mi->audio.sample_rate = s->sample_rate;
        mi->audio.channels = s->channels;
        mi->audio.bitrate = s->bitrate;
        mi->audio.duration = (double)s->duration_us / 1e6;
        nxv_copy_name(mi->audio.codec_name, sizeof mi->audio.codec_name, s->codec_name);
        mi->audio.decodable = p->adec != NULL;
    }
}

/* Open the demuxer and decoders. On failure nothing is left open and the
 * reader still belongs to the caller. */
static nxvideo_error_t open_reader_internal(nxvideo_player_t p, const nxvideo_reader_t *reader) {
    close_media(p);
    p->err[0] = '\0';

    nxvideo_error_t e = nxvideo_demuxer_open(reader, &p->dmx);
    if (e != NXVIDEO_SUCCESS) {
        p->dmx = NULL;
        set_error(p, "cannot read the file: ", nxvideo_error_string(e));
        return e;
    }

    int vi = nxvideo_demuxer_find_stream(p->dmx, NXVIDEO_MEDIA_VIDEO);
    int ai = nxvideo_demuxer_find_stream(p->dmx, NXVIDEO_MEDIA_AUDIO);
    const nxvideo_stream_t *vs = vi >= 0 ? nxvideo_demuxer_stream(p->dmx, vi) : NULL;
    const nxvideo_stream_t *as = ai >= 0 ? nxvideo_demuxer_stream(p->dmx, ai) : NULL;

    if (vs) {
        e = nxvideo_decoder_open(vs, &p->vdec);
        if (e != NXVIDEO_SUCCESS) {
            p->vdec = NULL;
            set_error(p, e == NXVIDEO_ERROR_UNSUPPORTED ? "no decoder for the video codec " :
                                                          "cannot start the video decoder for ",
                      vs->codec_name);
            /* The reader goes back to the caller: the demuxer must not close it. */
            goto fail_keep_reader;
        }
        const nxvideo_codec_desc_t *d = nxvideo_decoder_codec(p->vdec);
        p->v_intra = d ? d->intra_only : 0;
        p->vs = vs;
        p->vidx = vi;
        p->v_frame_us = nominal_frame_us(vs);
    }

    const char *audio_problem = NULL;
    nxvideo_error_t audio_err = NXVIDEO_SUCCESS;
    if (as) {
        p->as = as;
        e = nxvideo_decoder_open(as, &p->adec);
        if (e == NXVIDEO_SUCCESS) {
            p->aidx = ai;
        } else {
            p->adec = NULL;
            audio_problem = e == NXVIDEO_ERROR_UNSUPPORTED ? "no decoder for the audio codec " :
                                                             "cannot start the audio decoder for ";
            audio_err = e;
            if (!vs) {
                set_error(p, audio_problem, as->codec_name);
                goto fail_keep_reader;
            }
        }
    }
    if (!vs && !as) {
        e = NXVIDEO_ERROR_UNSUPPORTED;
        set_error(p, "the file has no video or audio track", NULL);
        goto fail_keep_reader;
    }

    p->duration_us = nxvideo_demuxer_duration(p->dmx);
    if (p->duration_us < 0) p->duration_us = 0;
    p->is_open = 1;
    p->state = NXVIDEO_STATE_STOPPED;
    p->clock_us = 0;
    reanchor(p);
    fill_info(p);
    if (audio_problem) report(p, audio_err, audio_problem, as->codec_name);
    return NXVIDEO_SUCCESS;

fail_keep_reader:
    {
        /* nxvideo_demuxer_close() would close the caller's reader. Detach it
         * by clearing the demuxer's copy first (see struct nxvideo_demuxer). */
        char saved[sizeof p->err];
        memcpy(saved, p->err, sizeof saved);
        if (p->vdec) { nxvideo_decoder_destroy(p->vdec); p->vdec = NULL; }
        if (p->adec) { nxvideo_decoder_destroy(p->adec); p->adec = NULL; }
        p->dmx->io.r.close = NULL;
        nxvideo_demuxer_close(p->dmx);
        p->dmx = NULL;
        close_media(p);
        memcpy(p->err, saved, sizeof saved);
        return e == NXVIDEO_SUCCESS ? NXVIDEO_ERROR_UNSUPPORTED : e;
    }
}

nxvideo_error_t nxvideo_player_open_reader(nxvideo_player_t p, const nxvideo_reader_t *reader) {
    if (!p || !reader || !reader->read) return NXVIDEO_ERROR_INVALID;
    if (p->in_cb || p->in_update) return NXVIDEO_ERROR_STATE;
    return open_reader_internal(p, reader);
}

nxvideo_error_t nxvideo_player_open_memory(nxvideo_player_t p, const void *data, size_t size) {
    if (!p || !data || size == 0) return NXVIDEO_ERROR_INVALID;
    if (p->in_cb || p->in_update) return NXVIDEO_ERROR_STATE;
    nxvideo_reader_t r;
    nxvideo_error_t e = nxvideo_reader_open_memory(&r, data, size);
    if (e != NXVIDEO_SUCCESS) return e;
    e = open_reader_internal(p, &r);
    if (e != NXVIDEO_SUCCESS) nxvideo_reader_close(&r);
    return e;
}

nxvideo_error_t nxvideo_player_open(nxvideo_player_t p, const char *path) {
    if (!p || !path || !path[0]) return NXVIDEO_ERROR_INVALID;
    if (p->in_cb || p->in_update) return NXVIDEO_ERROR_STATE;
    nxvideo_reader_t r;
    nxvideo_error_t e = nxvideo_reader_open_file(&r, path);
    if (e != NXVIDEO_SUCCESS) {
        set_error(p, "cannot open ", path);
        return e;
    }
    e = open_reader_internal(p, &r);
    if (e != NXVIDEO_SUCCESS) nxvideo_reader_close(&r);
    return e;
}

nxvideo_error_t nxvideo_player_info(nxvideo_player_t p, nxvideo_media_info_t *info) {
    if (!p || !info) return NXVIDEO_ERROR_INVALID;
    if (!p->is_open) return NXVIDEO_ERROR_STATE;
    *info = p->info;
    return NXVIDEO_SUCCESS;
}

/* ===========================================================================
 * Transport
 * =========================================================================*/

/* Move every stream to time_us (already clamped). The picture on screen
 * stays until the one at time_us is decoded. */
static nxvideo_error_t do_seek(nxvideo_player_t p, int64_t time_us) {
    int64_t actual = 0;
    nxvideo_error_t e = nxvideo_demuxer_seek(p->dmx, time_us, &actual);
    if (e != NXVIDEO_SUCCESS) {
        report(p, e, "seek failed: ", nxvideo_error_string(e));
        return e;
    }
    if (p->vdec) nxvideo_decoder_flush(p->vdec);
    if (p->adec) nxvideo_decoder_flush(p->adec);
    nxvideo_frame_free(&p->next);
    p->have_next = 0;
    p->vpkt_held = 0;
    p->v_eof = p->v_done = 0;
    p->v_end_us = 0;
    p->seek_target_us = time_us;
    p->a_eof = p->a_done = 0;
    sink_flush(p);
    audio_reset(p, time_us);
    p->audio_end_us = time_us;
    p->clock_us = time_us;
    p->ext_on = 0;
    p->last_progress_us = -PROGRESS_STEP_US;
    /* the current picture belongs to the old position: the next due one replaces it */
    p->cur_shown = 1;
    reanchor(p);
    return NXVIDEO_SUCCESS;
}

nxvideo_error_t nxvideo_player_play(nxvideo_player_t p) {
    if (!p) return NXVIDEO_ERROR_INVALID;
    if (!p->is_open || p->state == NXVIDEO_STATE_ERROR) return NXVIDEO_ERROR_STATE;
    if (p->state == NXVIDEO_STATE_PLAYING) return NXVIDEO_SUCCESS;
    if (p->state == NXVIDEO_STATE_ENDED) {
        nxvideo_error_t e = do_seek(p, 0);
        if (e != NXVIDEO_SUCCESS) return e;
    }
    reanchor(p);
    set_state(p, NXVIDEO_STATE_PLAYING);
    return NXVIDEO_SUCCESS;
}

nxvideo_error_t nxvideo_player_pause(nxvideo_player_t p) {
    if (!p) return NXVIDEO_ERROR_INVALID;
    if (!p->is_open || p->state == NXVIDEO_STATE_ERROR) return NXVIDEO_ERROR_STATE;
    if (p->state != NXVIDEO_STATE_PLAYING) return NXVIDEO_SUCCESS;
    reanchor(p);
    sink_pause(p, 1);
    set_state(p, NXVIDEO_STATE_PAUSED);
    return NXVIDEO_SUCCESS;
}

nxvideo_error_t nxvideo_player_stop(nxvideo_player_t p) {
    if (!p) return NXVIDEO_ERROR_INVALID;
    if (!p->is_open || p->state == NXVIDEO_STATE_ERROR) return NXVIDEO_ERROR_STATE;
    sink_pause(p, 1);
    nxvideo_error_t e = do_seek(p, 0);
    if (e != NXVIDEO_SUCCESS) return e;
    set_state(p, NXVIDEO_STATE_STOPPED);
    return NXVIDEO_SUCCESS;
}

nxvideo_error_t nxvideo_player_seek(nxvideo_player_t p, double seconds) {
    if (!p) return NXVIDEO_ERROR_INVALID;
    if (!(seconds >= 0.0) || !(seconds <= (double)MAX_TIME_US / 1e6)) return NXVIDEO_ERROR_INVALID;
    if (!p->is_open || p->state == NXVIDEO_STATE_ERROR) return NXVIDEO_ERROR_STATE;
    nxvideo_error_t e = do_seek(p, clamp_time((int64_t)(seconds * 1e6), p->duration_us));
    if (e != NXVIDEO_SUCCESS) return e;
    if (p->state == NXVIDEO_STATE_ENDED) set_state(p, NXVIDEO_STATE_PAUSED);
    return NXVIDEO_SUCCESS;
}

double nxvideo_player_position(nxvideo_player_t p) {
    if (!p || !p->is_open) return 0.0;
    return (double)clamp_time(p->clock_us, p->duration_us) / 1e6;
}

double nxvideo_player_duration(nxvideo_player_t p) {
    if (!p || !p->is_open) return 0.0;
    return (double)p->duration_us / 1e6;
}

nxvideo_state_t nxvideo_player_state(nxvideo_player_t p) {
    return p ? p->state : NXVIDEO_STATE_ERROR;
}

nxvideo_error_t nxvideo_player_set_volume(nxvideo_player_t p, float volume) {
    if (!p || !(volume >= 0.0f && volume <= 1.0f)) return NXVIDEO_ERROR_INVALID;
    p->cfg.volume = volume;
    return NXVIDEO_SUCCESS;
}

nxvideo_error_t nxvideo_player_set_muted(nxvideo_player_t p, int muted) {
    if (!p) return NXVIDEO_ERROR_INVALID;
    p->cfg.muted = muted ? 1 : 0;
    return NXVIDEO_SUCCESS;
}

nxvideo_error_t nxvideo_player_set_rate(nxvideo_player_t p, float rate) {
    if (!p || !(rate >= 0.25f && rate <= 4.0f)) return NXVIDEO_ERROR_INVALID;
    if (rate == p->cfg.playback_rate) return NXVIDEO_SUCCESS;
    reanchor(p);
    if (p->cfg.playback_rate == 1.0f && p->audio_was_active) {
        sink_flush(p);              /* sound stops: no time stretching */
        p->audio_was_active = 0;
    }
    p->cfg.playback_rate = rate;
    return NXVIDEO_SUCCESS;
}

nxvideo_error_t nxvideo_player_set_loop(nxvideo_player_t p, int loop) {
    if (!p) return NXVIDEO_ERROR_INVALID;
    p->cfg.loop = loop ? 1 : 0;
    return NXVIDEO_SUCCESS;
}

nxvideo_error_t nxvideo_player_set_audio_sink(nxvideo_player_t p, const nxvideo_audio_sink_t *sink) {
    if (!p) return NXVIDEO_ERROR_INVALID;
    if (sink && (!sink->write || !sink->queued_ms ||
                 (sink->format != NXVIDEO_SINK_F32 && sink->format != NXVIDEO_SINK_S16)))
        return NXVIDEO_ERROR_INVALID;
    if (p->have_sink) {
        sink_flush(p);
        sink_pause(p, 0);
    }
    if (sink) {
        p->sink = *sink;
        p->have_sink = 1;
    } else {
        memset(&p->sink, 0, sizeof p->sink);
        p->have_sink = 0;
    }
    p->sink_paused = 0;
    p->audio_failed = 0;
    p->audio_was_active = 0;    /* the next update resynchronises the sound */
    reanchor(p);
    return NXVIDEO_SUCCESS;
}

void nxvideo_player_on_frame(nxvideo_player_t p, nxvideo_frame_cb cb, void *ud) {
    if (p) { p->on_frame = cb; p->on_frame_ud = ud; }
}
void nxvideo_player_on_state(nxvideo_player_t p, nxvideo_state_cb cb, void *ud) {
    if (p) { p->on_state = cb; p->on_state_ud = ud; }
}
void nxvideo_player_on_error(nxvideo_player_t p, nxvideo_error_cb cb, void *ud) {
    if (p) { p->on_error = cb; p->on_error_ud = ud; }
}
void nxvideo_player_on_progress(nxvideo_player_t p, nxvideo_progress_cb cb, void *ud) {
    if (p) { p->on_progress = cb; p->on_progress_ud = ud; }
}

const char *nxvideo_player_last_error(nxvideo_player_t p) {
    return p ? p->err : "invalid player";
}

nxvideo_error_t nxvideo_player_stats(nxvideo_player_t p, nxvideo_player_stats_t *stats) {
    if (!p || !stats) return NXVIDEO_ERROR_INVALID;
    *stats = p->stats;
    return NXVIDEO_SUCCESS;
}

nxvideo_error_t nxvideo_player_set_audio_clock(nxvideo_player_t p, double audio_time) {
    if (!p || audio_time != audio_time) return NXVIDEO_ERROR_INVALID;
    if (audio_time < 0.0) {
        if (p->ext_on) reanchor(p);
        p->ext_on = 0;
        return NXVIDEO_SUCCESS;
    }
    if (audio_time > (double)MAX_TIME_US / 1e6) return NXVIDEO_ERROR_INVALID;
    p->ext_on = 1;
    p->ext_pending = 1;
    p->ext_us = (int64_t)(audio_time * 1e6);
    return NXVIDEO_SUCCESS;
}

double nxvideo_player_av_offset(nxvideo_player_t p) {
    return p ? p->last_av_ms : 0.0;
}

nxvideo_error_t nxvideo_player_set_av_offset(nxvideo_player_t p, double offset_ms) {
    if (!p || !(offset_ms >= -5000.0 && offset_ms <= 5000.0)) return NXVIDEO_ERROR_INVALID;
    p->av_offset_us = (int64_t)(offset_ms * 1000.0);
    return NXVIDEO_SUCCESS;
}

nxvideo_error_t nxvideo_player_current_frame(nxvideo_player_t p, nxvideo_frame_info_t *frame) {
    if (!p || !frame) return NXVIDEO_ERROR_INVALID;
    memset(frame, 0, sizeof *frame);
    if (!p->is_open) return NXVIDEO_ERROR_STATE;
    if (!p->have_cur) return NXVIDEO_ERROR_AGAIN;
    return nxvideo_frame_ref(frame, &p->cur);
}

/* ===========================================================================
 * Update: clock
 * =========================================================================*/

static void update_clock(nxvideo_player_t p, uint64_t now) {
    if (p->anchor_pending || now < p->base_now_ms) {
        /* first update after a change, or the app's clock went backwards */
        p->base_media_us = p->clock_us;
        p->base_now_ms = now;
        p->anchor_pending = 0;
    }
    if (p->state != NXVIDEO_STATE_PLAYING) return;

    int64_t c;
    if (p->ext_on) {
        if (p->ext_pending || now < p->ext_ms) { p->ext_ms = now; p->ext_pending = 0; }
        c = p->ext_us + (int64_t)(now - p->ext_ms) * 1000;
    } else {
        uint64_t dt = now - p->base_now_ms;
        if (dt > (uint64_t)(MAX_TIME_US / 1000)) dt = (uint64_t)(MAX_TIME_US / 1000);
        c = p->base_media_us + (int64_t)((double)dt * 1000.0 * (double)p->cfg.playback_rate);
        int audio_left = !(p->a_done && p->apos >= p->apend_frames);
        if (audio_active(p) && p->audio_started && audio_left) {
            /* the sink is the clock: what it took minus what is still queued */
            int64_t a = p->audio_end_us - (int64_t)sink_queued_ms(p) * 1000;
            c = a > p->clock_us ? a : p->clock_us;      /* never backwards */
        }
    }
    p->clock_us = clamp_time(c, MAX_TIME_US);
    if (!p->ext_on) { p->base_media_us = p->clock_us; p->base_now_ms = now; }
}

/* ===========================================================================
 * Update: video
 * =========================================================================*/

/* Make p->next the next picture to show. SUCCESS, AGAIN (this update's
 * budget is spent or the decoder's buffers are all out), EOF, or a fatal
 * demuxer error. */
static nxvideo_error_t fetch_frame(nxvideo_player_t p, int64_t vclock) {
    int send_again = 0;
    for (;;) {
        nxvideo_frame_info_t f;
        nxvideo_error_t r = nxvideo_decoder_receive(p->vdec, &f);
        if (r == NXVIDEO_SUCCESS) {
            int64_t end = frame_end_us(p, &f);
            if (end > p->v_end_us) p->v_end_us = end;
            if (p->seek_target_us >= 0 && end <= p->seek_target_us) {
                nxvideo_frame_free(&f);      /* before the seek point: never shown */
                continue;
            }
            p->seek_target_us = -1;
            p->next = f;
            p->have_next = 1;
            if (p->info.video.pixel_format != f.format) p->info.video.pixel_format = f.format;
            return NXVIDEO_SUCCESS;
        }
        if (r == NXVIDEO_ERROR_EOF) { p->v_done = 1; return NXVIDEO_ERROR_EOF; }
        if (r != NXVIDEO_ERROR_AGAIN) {
            p->stats.decode_errors++;
            report(p, r, "video decoding failed: ", nxvideo_error_string(r));
        }
        if (p->v_eof) { p->v_done = 1; return NXVIDEO_ERROR_EOF; }

        if (!p->vpkt_held) {
            if (p->budget_pkt <= 0) return NXVIDEO_ERROR_AGAIN;
            p->budget_pkt--;
            r = nxvideo_demuxer_read_stream(p->dmx, p->vidx, &p->vpkt);
            if (r == NXVIDEO_ERROR_EOF) {
                p->v_eof = 1;
                nxvideo_decoder_drain(p->vdec);
                continue;
            }
            if (r != NXVIDEO_SUCCESS) return r;
            if (p->vpkt.size == 0) continue;     /* AVI "same picture again": nothing to decode */
            int64_t pend = p->vpkt.pts_us + p->vpkt.duration_us;
            if (p->v_intra && p->vpkt.duration_us > 0) {
                if (p->seek_target_us >= 0 && pend <= p->seek_target_us) continue;
                if (p->state == NXVIDEO_STATE_PLAYING && pend <= vclock) {
                    p->stats.frames_dropped++;   /* late: skipped without decoding */
                    if (pend > p->v_end_us) p->v_end_us = pend;
                    continue;
                }
            }
            p->vpkt_held = 1;
        }
        if (p->budget_dec <= 0) return NXVIDEO_ERROR_AGAIN;
        p->budget_dec--;
        r = nxvideo_decoder_send_packet(p->vdec, &p->vpkt);
        if (r == NXVIDEO_SUCCESS) {
            p->vpkt_held = 0;
            send_again = 0;
        } else if (r == NXVIDEO_ERROR_AGAIN || r == NXVIDEO_ERROR_LIMIT) {
            /* output first (or the app holds every buffer): retry next update */
            if (send_again++) return NXVIDEO_ERROR_AGAIN;
        } else {
            p->vpkt_held = 0;
            p->stats.decode_errors++;
            report(p, r, "damaged video packet: ", nxvideo_error_string(r));
        }
    }
}

static nxvideo_error_t update_video(nxvideo_player_t p) {
    int64_t vclock = p->clock_us - p->av_offset_us;
    int promoted = 0;
    for (;;) {
        if (!p->have_next) {
            if (p->v_done) break;
            nxvideo_error_t r = fetch_frame(p, vclock);
            if (r == NXVIDEO_ERROR_AGAIN || r == NXVIDEO_ERROR_EOF) break;
            if (r != NXVIDEO_SUCCESS) return r;
        }
        /* Stopped or paused with nothing on screen: show the first picture. */
        int show_first = !p->have_cur && p->state != NXVIDEO_STATE_PLAYING;
        if (p->next.pts_us > vclock && !show_first) break;
        if (p->have_cur && !p->cur_shown) p->stats.frames_dropped++;
        nxvideo_frame_free(&p->cur);
        p->cur = p->next;
        memset(&p->next, 0, sizeof p->next);
        p->have_next = 0;
        p->have_cur = 1;
        p->cur_shown = 0;
        promoted = 1;
        if (show_first) break;
    }
    if (promoted) {
        p->cur_shown = 1;
        p->stats.frames_presented++;
        p->last_av_ms = (double)(vclock - p->cur.pts_us) / 1000.0;
        if (p->on_frame) {
            p->in_cb++;
            p->on_frame(p->on_frame_ud, &p->cur);
            p->in_cb--;
        }
    }
    return NXVIDEO_SUCCESS;
}

/* ===========================================================================
 * Update: audio
 * =========================================================================*/

/* Copy a decoded audio frame into apend, dropping what lies before
 * audio_min_us. */
static void take_audio(nxvideo_player_t p, const nxvideo_audio_frame_t *af) {
    if (!af->samples || af->frames <= 0 || af->channels <= 0 || af->channels > NXVIDEO_MAX_CHANNELS ||
        af->sample_rate <= 0 || af->sample_rate > NXVIDEO_MAX_SAMPLE_RATE) {
        if (af->frames != 0) {
            p->stats.decode_errors++;
            report(p, NXVIDEO_ERROR_DECODE, "the audio decoder returned a bad frame", NULL);
        }
        return;
    }
    int64_t skip = 0;
    if (af->pts_us < p->audio_min_us)
        skip = (int64_t)nxv_muldiv((uint64_t)(p->audio_min_us - af->pts_us), (uint64_t)af->sample_rate, 1000000u);
    if (skip >= af->frames) return;
    size_t frames = (size_t)(af->frames - skip);
    size_t need = frames * (size_t)af->channels;
    if (need > AUDIO_MAX_SAMPLES) {
        p->stats.decode_errors++;
        report(p, NXVIDEO_ERROR_LIMIT, "an audio packet is too long to play", NULL);
        return;
    }
    if (need > p->apend_cap) {
        float *n = (float *)realloc(p->apend, need * sizeof(float));
        if (!n) {
            p->stats.decode_errors++;
            report(p, NXVIDEO_ERROR_NO_MEMORY, "out of memory for audio", NULL);
            return;
        }
        p->apend = n;
        p->apend_cap = need;
    }
    memcpy(p->apend, af->samples + (size_t)skip * (size_t)af->channels, need * sizeof(float));
    p->apend_frames = (int32_t)frames;
    p->apos = 0;
    p->ach = af->channels;
    p->arate = af->sample_rate;
    p->apend_pts_us = af->pts_us + (int64_t)nxv_muldiv((uint64_t)skip, 1000000u, (uint64_t)af->sample_rate);
}

/* Offer the sink one chunk of apend. Returns frames taken (0: full). */
static int write_chunk(nxvideo_player_t p) {
    int32_t n = p->apend_frames - p->apos;
    if (n > SINK_CHUNK) n = SINK_CHUNK;
    float gain = p->cfg.muted ? 0.0f : p->cfg.volume;
    const float *src = p->apend + (size_t)p->apos * (size_t)p->ach;
    size_t count = (size_t)n * (size_t)p->ach;
    if (p->sink.format == NXVIDEO_SINK_F32) {
        for (size_t i = 0; i < count; i++) {
            float v = src[i] * gain;
            p->scratch.f[i] = v > 1.0f ? 1.0f : (v < -1.0f ? -1.0f : v);
        }
    } else {
        for (size_t i = 0; i < count; i++) {
            float v = src[i] * gain * 32767.0f;
            v = v > 32767.0f ? 32767.0f : (v < -32768.0f ? -32768.0f : v);
            p->scratch.s[i] = (int16_t)v;
        }
    }
    int taken = p->sink.write(p->sink.user, &p->scratch, n, p->arate, p->ach);
    if (taken < 0 || taken > n) {
        p->audio_failed = 1;
        report(p, NXVIDEO_ERROR_IO, "the audio output failed; playing without sound", NULL);
        return 0;
    }
    p->apos += taken;
    p->stats.audio_frames += (uint64_t)taken;
    p->audio_end_us = p->apend_pts_us +
                      (int64_t)nxv_muldiv((uint64_t)p->apos, 1000000u, (uint64_t)p->arate);
    if (taken > 0) p->audio_started = 1;
    return taken;
}

static nxvideo_error_t update_audio(nxvideo_player_t p) {
    /* Not playing sound now. A pause keeps the queue and the decoded sound
     * (the sink holds it); a rate change or a new sink clears
     * audio_was_active, so the sound is resynchronised when it comes back. */
    if (!audio_active(p)) return NXVIDEO_SUCCESS;
    if (!p->audio_was_active) {
        /* (re)starting: begin the sound where the picture is */
        sink_flush(p);
        audio_reset(p, p->clock_us);
        p->audio_end_us = p->clock_us;
        p->audio_was_active = 1;
    }
    sink_pause(p, 0);

    int skips = AUDIO_SKIPS;
    for (int step = 0; step < AUDIO_STEPS && !p->audio_failed; step++) {
        if (p->apos < p->apend_frames) {
            if (sink_queued_ms(p) >= AUDIO_AHEAD_MS) break;
            if (write_chunk(p) == 0) break;
            continue;
        }
        if (p->a_done) break;
        nxvideo_audio_frame_t af;
        nxvideo_error_t r = nxvideo_decoder_receive_audio(p->adec, &af);
        if (r == NXVIDEO_SUCCESS) { take_audio(p, &af); continue; }
        if (r == NXVIDEO_ERROR_EOF) { p->a_done = 1; break; }
        if (r != NXVIDEO_ERROR_AGAIN) {
            p->stats.decode_errors++;
            report(p, r, "audio decoding failed: ", nxvideo_error_string(r));
        }
        if (p->a_eof) { p->a_done = 1; break; }
        for (;;) {
            r = nxvideo_demuxer_read_stream(p->dmx, p->aidx, &p->apkt);
            if (r != NXVIDEO_SUCCESS) break;
            int64_t end = p->apkt.pts_us + p->apkt.duration_us;
            if (p->apkt.size == 0 || (p->apkt.duration_us > 0 && end <= p->audio_min_us)) {
                if (--skips <= 0) return NXVIDEO_SUCCESS;   /* go on next update */
                continue;
            }
            break;
        }
        if (r == NXVIDEO_ERROR_EOF) {
            p->a_eof = 1;
            nxvideo_decoder_drain(p->adec);
            continue;
        }
        if (r != NXVIDEO_SUCCESS) return r;
        r = nxvideo_decoder_send_packet(p->adec, &p->apkt);
        if (r != NXVIDEO_SUCCESS && r != NXVIDEO_ERROR_AGAIN) {
            p->stats.decode_errors++;
            report(p, r, "damaged audio packet: ", nxvideo_error_string(r));
        }
    }
    return NXVIDEO_SUCCESS;
}

/* ===========================================================================
 * Update
 * =========================================================================*/

static int finished(nxvideo_player_t p) {
    int64_t vclock = p->clock_us - p->av_offset_us;
    if (p->vdec) {
        if (!(p->v_done && !p->have_next)) return 0;
        if (vclock < p->v_end_us) return 0;
    } else if (p->clock_us < p->duration_us && !audio_active(p)) {
        return 0;
    }
    if (audio_active(p)) {
        if (!(p->a_done && p->apos >= p->apend_frames)) return 0;
        if (sink_queued_ms(p) > 0) return 0;
    }
    return 1;
}

nxvideo_error_t nxvideo_player_update(nxvideo_player_t p, uint64_t now_ms) {
    if (!p) return NXVIDEO_ERROR_INVALID;
    if (p->in_cb || p->in_update) return NXVIDEO_ERROR_STATE;
    if (!p->is_open) return NXVIDEO_ERROR_STATE;
    if (p->state == NXVIDEO_STATE_ERROR) return NXVIDEO_ERROR_STATE;
    p->in_update = 1;

    update_clock(p, now_ms);
    if (p->state == NXVIDEO_STATE_ENDED) { p->in_update = 0; return NXVIDEO_SUCCESS; }

    nxvideo_error_t r = update_audio(p);
    if (r == NXVIDEO_SUCCESS && p->vdec) {
        p->budget_dec = UPDATE_DECODES;
        p->budget_pkt = UPDATE_PACKETS;
        r = update_video(p);
    }
    if (r != NXVIDEO_SUCCESS) {
        report(p, r, "reading the file failed: ", nxvideo_error_string(r));
        sink_flush(p);
        set_state(p, NXVIDEO_STATE_ERROR);
        p->in_update = 0;
        return r;
    }

    if (p->state == NXVIDEO_STATE_PLAYING) {
        if (p->on_progress && (p->clock_us - p->last_progress_us >= PROGRESS_STEP_US ||
                               p->clock_us < p->last_progress_us)) {
            p->last_progress_us = p->clock_us;
            p->in_cb++;
            p->on_progress(p->on_progress_ud, nxvideo_player_position(p), nxvideo_player_duration(p));
            p->in_cb--;
        }
        if (p->state == NXVIDEO_STATE_PLAYING && finished(p)) {
            if (p->cfg.loop && do_seek(p, 0) == NXVIDEO_SUCCESS) {
                p->base_now_ms = now_ms;
                p->anchor_pending = 0;
                p->base_media_us = 0;
            } else {
                p->clock_us = clamp_time(p->clock_us, p->duration_us > 0 ? p->duration_us : MAX_TIME_US);
                sink_pause(p, 1);
                set_state(p, NXVIDEO_STATE_ENDED);
            }
        }
    }
    p->in_update = 0;
    return NXVIDEO_SUCCESS;
}
