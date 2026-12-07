/*
 * NXVideo - the generic demuxer
 *
 * Every container module (src/formats) turns its file into one sample
 * index per track at open time (nxv_track_t in nxv_internal.h). Reading,
 * interleaving and seeking are done here, the same way for every
 * container, from that index alone.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "../nxv_internal.h"

/* How much of the file the probes see */
#define NXV_PROBE_SIZE  (64u * 1024)

static const nxv_format_t *const g_formats[] = {
    &nxv_format_avi,
    &nxv_format_mp4,
};

/* ---- time helpers ---- */

static int64_t sat_add(int64_t a, int64_t b) {
    if (b > 0 && a > INT64_MAX - b) return INT64_MAX;
    if (b < 0 && a < INT64_MIN - b) return INT64_MIN;
    return a + b;
}

static int64_t sample_dts_us(const nxv_track_t *t, const nxv_sample_t *s) {
    return nxv_ticks_to_us(t, s->dts);
}

static int64_t sample_pts_us(const nxv_track_t *t, const nxv_sample_t *s) {
    return nxv_ticks_to_us(t, sat_add(s->dts, s->cts));
}

static int64_t sample_dur_us(const nxv_track_t *t, const nxv_sample_t *s) {
    int64_t a = nxv_ticks_to_us(t, s->dts);
    int64_t b = nxv_ticks_to_us(t, sat_add(s->dts, (int64_t)s->duration));
    return b > a ? b - a : 0;
}

static uint64_t gcd_u64(uint64_t a, uint64_t b) {
    while (b) { uint64_t r = a % b; a = b; b = r; }
    return a;
}

/* ---- open / close ---- */

static void free_tracks(struct nxvideo_demuxer *d) {
    for (int i = 0; i < NXVIDEO_MAX_STREAMS; i++) {
        nxv_track_t *t = &d->tracks[i];
        free(t->samples);
        free(t->extradata);
        memset(t, 0, sizeof *t);
    }
    d->ntracks = 0;
}

/* Fill the stream fields a container may have left open, from the index:
 * sample_count, start_us, duration_us and (video) frame_rate. */
static nxvideo_error_t finish_track(nxv_track_t *t, int index) {
    int64_t start = INT64_MAX, end = INT64_MIN;
    uint32_t common_dur = 0;
    int constant = 1;

    if (t->ts_num == 0 || t->ts_den == 0) return NXVIDEO_ERROR_FORMAT;
    if (t->count > 0 && !t->samples) return NXVIDEO_ERROR_FORMAT;
    t->st.index = index;
    t->cursor = 0;
    if (t->st.sample_count == 0) t->st.sample_count = t->count;

    for (uint32_t i = 0; i < t->count; i++) {
        const nxv_sample_t *s = &t->samples[i];
        int64_t pts = sample_pts_us(t, s);
        int64_t e = sat_add(pts, sample_dur_us(t, s));
        if (pts < start) start = pts;
        if (e > end) end = e;
        if (i == 0) common_dur = s->duration;
        else if (s->duration != common_dur) constant = 0;
    }
    if (t->count == 0) { start = 0; end = 0; }
    if (t->st.start_us == 0) t->st.start_us = start;
    if (t->st.duration_us <= 0 && end > start) t->st.duration_us = end - start;
    if (t->st.duration_us < 0) t->st.duration_us = 0;

    if (t->st.type == NXVIDEO_MEDIA_VIDEO && (t->st.frame_rate.num <= 0 || t->st.frame_rate.den <= 0)) {
        t->st.frame_rate.num = 0;
        t->st.frame_rate.den = 1;
        if (t->count > 0 && constant && common_dur > 0) {
            /* rate = ts_den / (ts_num * duration) */
            uint64_t num = t->ts_den, den = (uint64_t)t->ts_num * common_dur;
            uint64_t g = gcd_u64(num, den);
            if (g) { num /= g; den /= g; }
            if (num > 0 && num <= INT32_MAX && den > 0 && den <= INT32_MAX) {
                t->st.frame_rate.num = (int32_t)num;
                t->st.frame_rate.den = (int32_t)den;
            }
        }
        if (t->st.frame_rate.num == 0 && t->count > 0 && t->st.duration_us > 0) {
            /* average, to 1/1000 of a frame per second */
            uint64_t num = nxv_muldiv(t->count, 1000000000u, (uint64_t)t->st.duration_us);
            if (num > 0 && num <= INT32_MAX) {
                uint64_t g = gcd_u64(num, 1000);
                t->st.frame_rate.num = (int32_t)(num / g);
                t->st.frame_rate.den = (int32_t)(1000 / g);
            }
        }
    }
    return NXVIDEO_SUCCESS;
}

nxvideo_error_t nxvideo_demuxer_open(const nxvideo_reader_t *reader, nxvideo_demuxer_t *out) {
    struct nxvideo_demuxer *d;
    const nxv_format_t *best = NULL;
    uint8_t *head;
    int64_t got;
    int best_score = 0;
    nxvideo_error_t err;

    if (out) *out = NULL;
    if (!reader || !out || !reader->read || !reader->seek) return NXVIDEO_ERROR_INVALID;

    d = (struct nxvideo_demuxer *)calloc(1, sizeof *d);
    if (!d) return NXVIDEO_ERROR_NO_MEMORY;
    d->io.r = *reader;
    d->io.size = reader->size ? reader->size(reader->user) : -1;
    if (d->io.size < -1) d->io.size = -1;
    d->io.pos = 0;
    d->io.pos_valid = 0;

    head = (uint8_t *)malloc(NXV_PROBE_SIZE);
    if (!head) { free(d); return NXVIDEO_ERROR_NO_MEMORY; }
    got = nxv_io_read_some(&d->io, 0, head, NXV_PROBE_SIZE);
    if (got < 0) { free(head); free(d); return (nxvideo_error_t)got; }
    for (size_t i = 0; i < sizeof g_formats / sizeof g_formats[0]; i++) {
        const nxv_format_t *f = g_formats[i];
        int score;
        if (!f || !f->probe) continue;
        score = f->probe(head, (size_t)got);
        if (score > 100) score = 100;
        if (score > best_score) { best_score = score; best = f; }
    }
    free(head);
    if (!best || !best->open) { free(d); return NXVIDEO_ERROR_FORMAT; }

    d->container = best->name;
    err = best->open(d);
    if (err == NXVIDEO_SUCCESS && (d->ntracks <= 0 || d->ntracks > NXVIDEO_MAX_STREAMS))
        err = NXVIDEO_ERROR_FORMAT;
    for (int i = 0; err == NXVIDEO_SUCCESS && i < d->ntracks; i++)
        err = finish_track(&d->tracks[i], i);
    if (err != NXVIDEO_SUCCESS) {
        /* the reader stays open and belongs to the caller again */
        free_tracks(d);
        free(d);
        return err;
    }
    if (!d->container) d->container = best->name;

    d->duration_us = 0;
    for (int i = 0; i < d->ntracks; i++)
        if (d->tracks[i].st.duration_us > d->duration_us) d->duration_us = d->tracks[i].st.duration_us;
    *out = d;
    return NXVIDEO_SUCCESS;
}

void nxvideo_demuxer_close(nxvideo_demuxer_t d) {
    if (!d) return;
    free_tracks(d);
    nxvideo_reader_close(&d->io.r);
    free(d);
}

/* ---- queries ---- */

const char *nxvideo_demuxer_container(nxvideo_demuxer_t d) {
    return (d && d->container) ? d->container : "";
}

int nxvideo_demuxer_stream_count(nxvideo_demuxer_t d) {
    return d ? d->ntracks : 0;
}

const nxvideo_stream_t *nxvideo_demuxer_stream(nxvideo_demuxer_t d, int index) {
    if (!d || index < 0 || index >= d->ntracks) return NULL;
    return &d->tracks[index].st;
}

int64_t nxvideo_demuxer_duration(nxvideo_demuxer_t d) {
    return d ? d->duration_us : 0;
}

int64_t nxvideo_demuxer_size(nxvideo_demuxer_t d) {
    return d ? d->io.size : -1;
}

int nxvideo_demuxer_find_stream(nxvideo_demuxer_t d, nxvideo_media_type_t type) {
    if (!d) return -1;
    for (int i = 0; i < d->ntracks; i++)
        if (d->tracks[i].st.type == type) return i;
    return -1;
}

/* ---- reading ---- */

nxvideo_error_t nxvideo_demuxer_read_stream(nxvideo_demuxer_t d, int stream_index, nxvideo_packet_t *pkt) {
    nxv_track_t *t;
    const nxv_sample_t *s;
    nxvideo_error_t err;

    if (!d || !pkt) return NXVIDEO_ERROR_INVALID;
    if (stream_index < 0 || stream_index >= d->ntracks) return NXVIDEO_ERROR_INVALID;
    t = &d->tracks[stream_index];
    if (t->cursor >= t->count) return NXVIDEO_ERROR_EOF;

    /* The sample is used up even when reading it fails, so a damaged
     * sample cannot stop a caller that keeps reading. */
    s = &t->samples[t->cursor++];
    if (s->size > NXVIDEO_MAX_PACKET_SIZE) return NXVIDEO_ERROR_LIMIT;
    if (d->io.size >= 0 && (s->offset > (uint64_t)d->io.size ||
                            s->size > (uint64_t)d->io.size - s->offset))
        return NXVIDEO_ERROR_IO;    /* the file was cut short */
    err = nxv_packet_reserve(pkt, s->size);
    if (err != NXVIDEO_SUCCESS) return err;
    err = nxv_io_read_at(&d->io, s->offset, pkt->data, s->size);
    if (err != NXVIDEO_SUCCESS) { pkt->size = 0; return err; }

    pkt->stream_index = stream_index;
    pkt->keyframe = (s->flags & NXV_SAMPLE_KEY) ? 1 : 0;
    pkt->dts_us = sample_dts_us(t, s);
    pkt->pts_us = sample_pts_us(t, s);
    pkt->duration_us = sample_dur_us(t, s);
    pkt->pos = s->offset > (uint64_t)INT64_MAX ? -1 : (int64_t)s->offset;
    return NXVIDEO_SUCCESS;
}

nxvideo_error_t nxvideo_demuxer_read(nxvideo_demuxer_t d, nxvideo_packet_t *pkt) {
    int best = -1;
    int64_t best_dts = 0;
    uint64_t best_off = 0;

    if (!d || !pkt) return NXVIDEO_ERROR_INVALID;
    for (int i = 0; i < d->ntracks; i++) {
        const nxv_track_t *t = &d->tracks[i];
        const nxv_sample_t *s;
        int64_t dts;
        if (t->cursor >= t->count) continue;
        s = &t->samples[t->cursor];
        dts = sample_dts_us(t, s);
        /* equal times: the one stored first in the file */
        if (best < 0 || dts < best_dts || (dts == best_dts && s->offset < best_off)) {
            best = i;
            best_dts = dts;
            best_off = s->offset;
        }
    }
    if (best < 0) return NXVIDEO_ERROR_EOF;
    return nxvideo_demuxer_read_stream(d, best, pkt);
}

/* ---- seeking ---- */

/* The sample of t that plays at time_us: the last one (in decode order)
 * that starts at or before it. count when time_us is after the end of the
 * track, 0 when it is before the start. */
static uint32_t sample_at(const nxv_track_t *t, int64_t time_us) {
    uint32_t found = 0;
    int any = 0;
    for (uint32_t i = 0; i < t->count; i++) {
        if (sample_dts_us(t, &t->samples[i]) <= time_us) { found = i; any = 1; }
    }
    if (!any) return 0;
    if (found == t->count - 1) {
        const nxv_sample_t *s = &t->samples[found];
        if (sat_add(sample_dts_us(t, s), sample_dur_us(t, s)) <= time_us && s->duration > 0)
            return t->count;
    }
    return found;
}

nxvideo_error_t nxvideo_demuxer_seek(nxvideo_demuxer_t d, int64_t time_us, int64_t *actual_us) {
    int ref = -1;
    int64_t target;
    nxv_track_t *rt;
    uint32_t pick = 0;
    int have_le = 0, have_any = 0;
    int64_t le_pts = 0, min_pts = 0;
    uint32_t le_idx = 0, min_idx = 0;

    if (!d) return NXVIDEO_ERROR_INVALID;
    if (d->ntracks <= 0) return NXVIDEO_ERROR_STATE;

    /* The reference stream: the first video stream with samples, else the
     * first stream with samples. */
    for (int i = 0; i < d->ntracks; i++)
        if (d->tracks[i].st.type == NXVIDEO_MEDIA_VIDEO && d->tracks[i].count > 0) { ref = i; break; }
    if (ref < 0)
        for (int i = 0; i < d->ntracks; i++)
            if (d->tracks[i].count > 0) { ref = i; break; }
    if (ref < 0) {
        for (int i = 0; i < d->ntracks; i++) d->tracks[i].cursor = 0;
        if (actual_us) *actual_us = 0;
        return NXVIDEO_SUCCESS;
    }

    rt = &d->tracks[ref];
    for (uint32_t i = 0; i < rt->count; i++) {
        const nxv_sample_t *s = &rt->samples[i];
        int64_t pts;
        if (!(s->flags & NXV_SAMPLE_KEY)) continue;
        pts = sample_pts_us(rt, s);
        if (!have_any || pts < min_pts) { min_pts = pts; min_idx = i; have_any = 1; }
        if (pts <= time_us && (!have_le || pts >= le_pts)) { le_pts = pts; le_idx = i; have_le = 1; }
    }
    if (have_le) pick = le_idx;
    else if (have_any) pick = min_idx;
    else pick = 0;      /* no keyframe at all: start from the beginning */
    rt->cursor = pick;
    target = sample_pts_us(rt, &rt->samples[pick]);

    for (int i = 0; i < d->ntracks; i++) {
        if (i == ref) continue;
        d->tracks[i].cursor = sample_at(&d->tracks[i], target);
    }
    if (actual_us) *actual_us = target;
    return NXVIDEO_SUCCESS;
}
