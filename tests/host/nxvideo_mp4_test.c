/*
 * Host test for the NXVideo MP4 / QuickTime container (nxvideo/src/formats/mp4.c).
 *
 * Drives nxv_format_mp4.probe / .open directly on a hand-built demuxer
 * (the public demuxer API lives in demux.c and is tested separately) and
 * checks the sample index against values read with ffprobe from the
 * fixtures made by tests/host/data/nxvideo/make_mp4_fixtures.sh. Also
 * builds small files by hand for co64, stz2, raw video, QuickTime PCM,
 * edit lists and fragments, and feeds damaged files (cut short, flipped
 * bytes, lying box sizes and counts) that must fail cleanly.
 *
 * Build (from the repo root):
 *   gcc -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined \
 *       -fno-sanitize-recover=all -Inxvideo/include -Inxvideo/src \
 *       tests/host/nxvideo_mp4_test.c nxvideo/src/formats/mp4.c \
 *       nxvideo/src/core/util.c nxvideo/src/core/init.c -lm
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "nxv_internal.h"

static int g_checks, g_failed;
#define CHECK(cond) do {                                                      \
        g_checks++;                                                           \
        if (!(cond)) { g_failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

#define DATA "tests/host/data/nxvideo/"

/* ---- a memory reader (test-local) ---- */

typedef struct {
    const uint8_t *p;
    size_t n, pos;
    int hide_size;
} mem_t;

static int64_t mem_read(void *u, void *buf, size_t size) {
    mem_t *m = (mem_t *)u;
    size_t left = m->pos < m->n ? m->n - m->pos : 0;
    if (size > left) size = left;
    if (size) memcpy(buf, m->p + m->pos, size);
    m->pos += size;
    return (int64_t)size;
}

static int mem_seek(void *u, uint64_t off) {
    ((mem_t *)u)->pos = off > SIZE_MAX ? SIZE_MAX : (size_t)off;
    return 0;
}

static int64_t mem_size(void *u) {
    mem_t *m = (mem_t *)u;
    return m->hide_size ? -1 : (int64_t)m->n;
}

static void free_tracks(struct nxvideo_demuxer *d) {
    for (int i = 0; i < NXVIDEO_MAX_STREAMS; i++) {
        free(d->tracks[i].samples);
        free(d->tracks[i].extradata);
    }
    memset(d, 0, sizeof *d);
}

/* Opens buf as an MP4. The demuxer is left filled for the caller to check
 * and free (free_tracks) whatever the result. */
static nxvideo_error_t open_mem(struct nxvideo_demuxer *d, mem_t *m, const uint8_t *buf, size_t n, int hide_size) {
    memset(d, 0, sizeof *d);
    memset(m, 0, sizeof *m);
    m->p = buf;
    m->n = n;
    m->hide_size = hide_size;
    d->io.r.user = m;
    d->io.r.read = mem_read;
    d->io.r.seek = mem_seek;
    d->io.r.size = mem_size;
    d->io.size = mem_size(m);
    d->io.pos_valid = 0;
    return nxv_format_mp4.open(d);
}

static uint8_t *load(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    uint8_t *buf;
    long len;
    *n = 0;
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0 || (len = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    buf = (uint8_t *)malloc((size_t)len + 1);
    if (buf && fread(buf, 1, (size_t)len, f) != (size_t)len) { free(buf); buf = NULL; }
    fclose(f);
    if (buf) *n = (size_t)len;
    return buf;
}

/* Index invariants that must hold after any successful open of n bytes. */
static int index_sane(const struct nxvideo_demuxer *d, size_t n) {
    if (d->ntracks < 1 || d->ntracks > NXVIDEO_MAX_STREAMS) return 0;
    if (!d->container || strcmp(d->container, "mp4") != 0) return 0;
    for (int i = 0; i < d->ntracks; i++) {
        const nxv_track_t *t = &d->tracks[i];
        if (t->count > t->cap && t->count) return 0;
        if (t->count > NXVIDEO_MAX_INDEX_ENTRIES || t->ts_den == 0) return 0;
        if (t->st.extradata_size > NXVIDEO_MAX_EXTRADATA) return 0;
        if (t->st.extradata_size && t->st.extradata != t->extradata) return 0;
        if (t->st.type != NXVIDEO_MEDIA_VIDEO && t->st.type != NXVIDEO_MEDIA_AUDIO) return 0;
        if (t->st.type == NXVIDEO_MEDIA_VIDEO && nxv_check_dimensions(t->st.width, t->st.height) != 0) return 0;
        if (t->st.channels < 0 || t->st.channels > NXVIDEO_MAX_CHANNELS) return 0;
        if (t->st.codec_name[sizeof t->st.codec_name - 1] != 0) return 0;
        for (uint32_t k = 0; k < t->count; k++) {
            const nxv_sample_t *s = &t->samples[k];
            if (s->offset > n || s->size > n - s->offset) return 0;
            if (s->size > NXVIDEO_MAX_PACKET_SIZE) return 0;
        }
    }
    return 1;
}

/* ---- fixtures ---- */

static void test_mjpeg_pcm_mov(void) {
    size_t n;
    uint8_t *buf = load(DATA "mp4_mjpeg_pcm.mov", &n);
    struct nxvideo_demuxer d;
    mem_t m;
    CHECK(buf != NULL);
    if (!buf) return;
    CHECK(nxv_format_mp4.probe(buf, n) == 100);
    CHECK(open_mem(&d, &m, buf, n, 0) == NXVIDEO_SUCCESS);
    CHECK(index_sane(&d, n));
    CHECK(d.ntracks == 2);
    if (d.ntracks == 2) {
        nxv_track_t *v = &d.tracks[0], *a = &d.tracks[1];
        CHECK(v->st.type == NXVIDEO_MEDIA_VIDEO && v->st.codec == NXVIDEO_CODEC_MJPEG);
        CHECK(v->st.fourcc == NXV_TAG('j', 'p', 'e', 'g'));
        CHECK(v->st.width == 64 && v->st.height == 48);
        CHECK(strcmp(v->st.codec_name, "Motion JPEG") == 0);
        CHECK(v->ts_num == 1 && v->ts_den == 10240);
        CHECK(v->count == 10 && v->st.sample_count == 10);
        CHECK(v->samples[0].offset == 36 && v->samples[0].size == 1279);
        CHECK(v->samples[1].offset == 3363 && v->samples[1].size == 1281);
        CHECK(v->samples[5].offset == 14631 && v->samples[5].size == 1279);
        CHECK(v->samples[4].dts == 4096 && v->samples[4].duration == 1024 && v->samples[4].cts == 0);
        CHECK((v->samples[9].flags & NXV_SAMPLE_KEY) != 0);
        CHECK(v->st.frame_rate.num == 10 && v->st.frame_rate.den == 1);
        CHECK(v->st.duration_us == 1000000);
        CHECK(v->tick_shift == 0 && v->offset_us == 0);

        CHECK(a->st.type == NXVIDEO_MEDIA_AUDIO && a->st.codec == NXVIDEO_CODEC_PCM);
        CHECK(a->st.fourcc == NXV_TAG('s', 'o', 'w', 't'));
        CHECK(a->st.sample_format == NXVIDEO_SAMPLE_S16LE);
        CHECK(a->st.sample_rate == 8000 && a->st.channels == 1 && a->st.bits_per_sample == 16);
        CHECK(a->st.block_align == 2);
        CHECK(a->ts_den == 8000);
        /* 8000 frames in 8 chunks (7 x 1024 + 832): one entry per chunk */
        CHECK(a->count == 8);
        if (a->count == 8) {
            CHECK(a->samples[0].offset == 1315 && a->samples[0].size == 2048);
            CHECK(a->samples[0].duration == 1024 && a->samples[0].dts == 0);
            CHECK(a->samples[3].offset == 11301 && a->samples[3].dts == 3072);
            CHECK(a->samples[7].size == 832 * 2 && a->samples[7].duration == 832);
            CHECK(a->samples[7].dts == 7168);
        }
        CHECK(d.duration_us == 1000000);
    }
    free_tracks(&d);

    /* the same with an unknown total size */
    CHECK(open_mem(&d, &m, buf, n, 1) == NXVIDEO_SUCCESS);
    CHECK(d.ntracks == 2 && d.tracks[0].count == 10 && d.tracks[1].count == 8);
    free_tracks(&d);
    free(buf);
}

static void test_h264(void) {
    size_t n;
    uint8_t *buf = load(DATA "mp4_h264.mp4", &n);
    struct nxvideo_demuxer d;
    mem_t m;
    static const uint32_t sizes[12] = { 1374, 87, 108, 104, 115, 105, 843, 90, 95, 83, 76, 57 };
    CHECK(buf != NULL);
    if (!buf) return;
    CHECK(nxv_format_mp4.probe(buf, n) == 100);
    CHECK(open_mem(&d, &m, buf, n, 0) == NXVIDEO_SUCCESS);
    CHECK(index_sane(&d, n));
    CHECK(d.ntracks == 1);
    if (d.ntracks == 1) {
        nxv_track_t *v = &d.tracks[0];
        uint64_t off = 48;
        CHECK(v->st.codec == NXVIDEO_CODEC_H264 && v->st.fourcc == NXV_TAG('a', 'v', 'c', '1'));
        CHECK(v->st.width == 64 && v->st.height == 48);
        CHECK(v->st.extradata && v->st.extradata_size > 7 && v->st.extradata[0] == 1);
        CHECK(v->st.extradata[1] == 66);        /* profile_idc: baseline */
        CHECK(v->count == 12);
        for (uint32_t i = 0; i < 12 && i < v->count; i++) {
            CHECK(v->samples[i].size == sizes[i] && v->samples[i].offset == off);
            CHECK(v->samples[i].dts == (int64_t)i * 1024 && v->samples[i].cts == 0);
            CHECK(((v->samples[i].flags & NXV_SAMPLE_KEY) != 0) == (i == 0 || i == 6));
            off += sizes[i];
        }
        CHECK(v->tick_shift == 0);
        CHECK(v->st.duration_us == 1200000);
        CHECK(v->st.start_us == 0);
    }
    free_tracks(&d);
    free(buf);
}

static void test_h264_bframes_aac(void) {
    size_t n;
    uint8_t *buf = load(DATA "mp4_h264_bframes.mp4", &n);
    struct nxvideo_demuxer d;
    mem_t m;
    CHECK(buf != NULL);
    if (!buf) return;
    CHECK(open_mem(&d, &m, buf, n, 0) == NXVIDEO_SUCCESS);
    CHECK(index_sane(&d, n));
    CHECK(d.ntracks == 2);
    if (d.ntracks == 2) {
        nxv_track_t *v = &d.tracks[0], *a = &d.tracks[1];
        CHECK(v->st.codec == NXVIDEO_CODEC_H264 && v->count == 12);
        CHECK(v->st.extradata_size > 7 && v->st.extradata[0] == 1 && v->st.extradata[1] == 77);
        /* edit list media time 2048: ffprobe's first dts is -2048 */
        CHECK(v->tick_shift == 2048);
        if (v->count == 12) {
            /* ffprobe pts = dts + cts - 2048 */
            CHECK(v->samples[0].offset == 48 && v->samples[0].size == 1354);
            CHECK(v->samples[0].dts == 0 && v->samples[0].cts == 2048);
            CHECK(v->samples[1].offset == 1759 && v->samples[1].size == 162);
            CHECK(v->samples[1].dts + v->samples[1].cts - 2048 == 3072);
            CHECK(v->samples[2].dts + v->samples[2].cts - 2048 == 1024);
            CHECK(v->samples[4].offset == 2506 && v->samples[4].dts + v->samples[4].cts - 2048 == 6144);
            CHECK((v->samples[0].flags & NXV_SAMPLE_KEY) && !(v->samples[1].flags & NXV_SAMPLE_KEY));
            CHECK(nxv_ticks_to_us(v, v->samples[0].dts + v->samples[0].cts) == 0);
        }
        CHECK(v->st.start_us == 0);
        CHECK(v->st.duration_us == 1200000);

        CHECK(a->st.codec == NXVIDEO_CODEC_AAC && a->st.fourcc == NXV_TAG('m', 'p', '4', 'a'));
        CHECK(a->st.sample_rate == 8000 && a->st.channels == 1);
        CHECK(a->st.extradata_size == 2 || a->st.extradata_size == 5);  /* AudioSpecificConfig */
        CHECK(a->tick_shift == 1024);                   /* encoder priming */
        CHECK(a->count == 11);
        if (a->count == 11) {
            CHECK(a->samples[0].offset == 1402 && a->samples[0].size == 357);
            CHECK(a->samples[1].offset == 1933 && a->samples[1].size == 307);
            CHECK(a->samples[10].duration == 384);
            CHECK((a->samples[5].flags & NXV_SAMPLE_KEY) != 0);
        }
    }
    free_tracks(&d);
    free(buf);
}

static void test_frag(void) {
    size_t n;
    uint8_t *buf = load(DATA "mp4_frag.mp4", &n);
    struct nxvideo_demuxer d;
    mem_t m;
    static const uint32_t sizes[12] = { 1326, 69, 103, 91, 800, 76, 94, 91, 797, 55, 89, 58 };
    static const uint64_t offs[12] = { 915, 2241, 2310, 2413, 2640, 3440, 3516, 3610, 3837, 4634, 4689, 4778 };
    CHECK(buf != NULL);
    if (!buf) return;
    CHECK(open_mem(&d, &m, buf, n, 0) == NXVIDEO_SUCCESS);
    CHECK(index_sane(&d, n));
    CHECK(d.ntracks == 1);
    if (d.ntracks == 1) {
        nxv_track_t *v = &d.tracks[0];
        CHECK(v->st.codec == NXVIDEO_CODEC_H264 && v->st.extradata_size > 7);
        CHECK(v->count == 12);
        for (uint32_t i = 0; i < 12 && i < v->count; i++) {
            CHECK(v->samples[i].size == sizes[i] && v->samples[i].offset == offs[i]);
            CHECK(v->samples[i].dts == (int64_t)i * 1024 && v->samples[i].duration == 1024);
            CHECK(((v->samples[i].flags & NXV_SAMPLE_KEY) != 0) == (i % 4 == 0));
        }
        CHECK(v->st.duration_us == 1200000);
        CHECK(d.duration_us == 1200000);
    }
    free_tracks(&d);
    free(buf);
}

static void test_edit(void) {
    size_t n;
    uint8_t *buf = load(DATA "mp4_edit.mp4", &n);
    struct nxvideo_demuxer d;
    mem_t m;
    CHECK(buf != NULL);
    if (!buf) return;
    CHECK(open_mem(&d, &m, buf, n, 0) == NXVIDEO_SUCCESS);
    CHECK(d.ntracks == 1);
    if (d.ntracks == 1) {
        nxv_track_t *v = &d.tracks[0];
        /* mp4v with objectTypeIndication 0x6C is JPEG */
        CHECK(v->st.codec == NXVIDEO_CODEC_MJPEG && v->st.fourcc == NXV_TAG('m', 'p', '4', 'v'));
        CHECK(v->count == 6);
        CHECK(v->offset_us == 500000 && v->tick_shift == 0);
        CHECK(v->st.start_us == 500000);
        CHECK(v->st.duration_us == 600000);
        CHECK(d.duration_us == 1100000);
        if (v->count == 6) {
            CHECK(v->samples[0].offset == 44 && v->samples[0].size == 1279);
            CHECK(v->samples[5].offset == 6447 && v->samples[5].size == 1279);
            CHECK(nxv_ticks_to_us(v, v->samples[1].dts) == 600000);     /* ffprobe pts 6144 / 10240 */
        }
    }
    free_tracks(&d);
    free(buf);
}

/* ---- a tiny box writer for hand-built files ---- */

typedef struct {
    uint8_t b[16384];
    size_t n;
    size_t stack[16];
    int depth;
} w_t;

static void w8(w_t *w, uint32_t v) { if (w->n < sizeof w->b) w->b[w->n++] = (uint8_t)v; }
static void w16(w_t *w, uint32_t v) { w8(w, v >> 8); w8(w, v); }
static void w32(w_t *w, uint32_t v) { w16(w, v >> 16); w16(w, v); }
static void w64(w_t *w, uint64_t v) { w32(w, (uint32_t)(v >> 32)); w32(w, (uint32_t)v); }
static void wtag(w_t *w, const char *t) { for (int i = 0; i < 4; i++) w8(w, (uint8_t)t[i]); }
static void wzero(w_t *w, size_t k) { while (k--) w8(w, 0); }
static void open_box(w_t *w, const char *t) { w->stack[w->depth++] = w->n; w32(w, 0); wtag(w, t); }
static void close_box(w_t *w) {
    size_t at = w->stack[--w->depth], len = w->n - at;
    w->b[at] = (uint8_t)(len >> 24); w->b[at + 1] = (uint8_t)(len >> 16);
    w->b[at + 2] = (uint8_t)(len >> 8); w->b[at + 3] = (uint8_t)len;
}
static void full_box(w_t *w, const char *t, uint32_t version, uint32_t flags) {
    open_box(w, t);
    w32(w, (version << 24) | flags);
}
static void put32(w_t *w, size_t at, uint32_t v) {
    w->b[at] = (uint8_t)(v >> 24); w->b[at + 1] = (uint8_t)(v >> 16);
    w->b[at + 2] = (uint8_t)(v >> 8); w->b[at + 3] = (uint8_t)v;
}

static void w_mvhd(w_t *w, uint32_t ts, uint32_t dur) {
    full_box(w, "mvhd", 0, 0);
    w32(w, 0); w32(w, 0); w32(w, ts); w32(w, dur);
    wzero(w, 80);
    close_box(w);
}

static void w_tkhd(w_t *w, uint32_t id, uint32_t width, uint32_t height) {
    full_box(w, "tkhd", 0, 3);
    w32(w, 0); w32(w, 0); w32(w, id); w32(w, 0); w32(w, 0);
    wzero(w, 52);
    w32(w, width << 16); w32(w, height << 16);
    close_box(w);
}

static void w_mdhd(w_t *w, int version, uint32_t ts, uint64_t dur) {
    full_box(w, "mdhd", (uint32_t)version, 0);
    if (version == 1) { w64(w, 0); w64(w, 0); w32(w, ts); w64(w, dur); }
    else { w32(w, 0); w32(w, 0); w32(w, ts); w32(w, (uint32_t)dur); }
    w32(w, 0);
    close_box(w);
}

static void w_hdlr(w_t *w, const char *type) {
    full_box(w, "hdlr", 0, 0);
    w32(w, 0); wtag(w, type); wzero(w, 13);
    close_box(w);
}

/* Visual sample entry header (after the 8-byte box header) */
static void w_visual(w_t *w, const char *fmt, uint32_t width, uint32_t height, uint32_t depth) {
    open_box(w, fmt);
    wzero(w, 6); w16(w, 1);
    wzero(w, 16);
    w16(w, width); w16(w, height);
    w32(w, 0x00480000); w32(w, 0x00480000); w32(w, 0); w16(w, 1);
    wzero(w, 32);
    w16(w, depth); w16(w, 0xFFFF);
}

/* File 1: raw 2vuy video in two co64 chunks with stz2 sizes, and in24
 * PCM (QuickTime v1, sample size 1 = one frame, little-endian via enda)
 * that must be coalesced; video has a v1 elst with a leading empty edit. */
static size_t build_raw_pcm(w_t *w, uint32_t stsz_count_override) {
    size_t mdat_at, v0, v1, a0, co64_at, stco_at;
    memset(w, 0, sizeof *w);
    open_box(w, "ftyp"); wtag(w, "qt  "); w32(w, 0); wtag(w, "qt  "); close_box(w);
    open_box(w, "mdat");
    mdat_at = w->n;
    v0 = w->n; wzero(w, 64 * 2);        /* two 8x4 2vuy frames */
    a0 = w->n; wzero(w, 6 * 1000);      /* 1000 stereo 24-bit frames */
    v1 = w->n; wzero(w, 64);
    close_box(w);
    (void)mdat_at;

    open_box(w, "moov");
    w_mvhd(w, 1000, 1500);
    /* video */
    open_box(w, "trak");
    w_tkhd(w, 1, 8, 4);
    open_box(w, "edts");
    full_box(w, "elst", 1, 0);
    w32(w, 2);
    w64(w, 250); w64(w, UINT64_MAX); w32(w, 0x10000);   /* empty: 0.25 s */
    w64(w, 1000); w64(w, 100); w32(w, 0x10000);         /* media time 100 */
    close_box(w); close_box(w);
    open_box(w, "mdia");
    w_mdhd(w, 1, 600, 600);
    w_hdlr(w, "vide");
    open_box(w, "minf"); open_box(w, "stbl");
    full_box(w, "stsd", 0, 0); w32(w, 1);
    w_visual(w, "2vuy", 8, 4, 24); close_box(w);
    close_box(w);
    full_box(w, "stts", 0, 0); w32(w, 1); w32(w, 3); w32(w, 200); close_box(w);
    full_box(w, "stsc", 0, 0); w32(w, 2); w32(w, 1); w32(w, 2); w32(w, 1); w32(w, 2); w32(w, 1); w32(w, 1); close_box(w);
    full_box(w, "stz2", 0, 0); w8(w, 0); w8(w, 0); w8(w, 0); w8(w, 16); w32(w, 3); w16(w, 64); w16(w, 64); w16(w, 64); w16(w, 0);
    close_box(w);
    full_box(w, "co64", 0, 0); w32(w, 2); co64_at = w->n; w64(w, v0); w64(w, v1); close_box(w);
    (void)co64_at;
    full_box(w, "stss", 0, 0); w32(w, 1); w32(w, 3); close_box(w);
    close_box(w); close_box(w); close_box(w); close_box(w);
    /* audio */
    open_box(w, "trak");
    w_tkhd(w, 2, 0, 0);
    open_box(w, "mdia");
    w_mdhd(w, 0, 8000, 1000);
    w_hdlr(w, "soun");
    open_box(w, "minf"); open_box(w, "stbl");
    full_box(w, "stsd", 0, 0); w32(w, 1);
    open_box(w, "in24");
    wzero(w, 6); w16(w, 1);
    w16(w, 1); w16(w, 0); w32(w, 0);            /* version 1 */
    w16(w, 2); w16(w, 16); w16(w, 0xFFFE); w16(w, 0); w32(w, 8000u << 16);
    w32(w, 1); w32(w, 3); w32(w, 6); w32(w, 3); /* per packet, bytes per packet / frame / sample */
    open_box(w, "wave");
    open_box(w, "frma"); wtag(w, "in24"); close_box(w);
    open_box(w, "enda"); w16(w, 1); close_box(w);
    w32(w, 0); w32(w, 0);                       /* terminator box */
    close_box(w);
    close_box(w);
    close_box(w);
    full_box(w, "stts", 0, 0); w32(w, 1); w32(w, 1000); w32(w, 1); close_box(w);
    full_box(w, "stsc", 0, 0); w32(w, 1); w32(w, 1); w32(w, 1000); w32(w, 1); close_box(w);
    full_box(w, "stsz", 0, 0); w32(w, 1); w32(w, stsz_count_override ? stsz_count_override : 1000); close_box(w);
    full_box(w, "stco", 0, 0); w32(w, 1); stco_at = w->n; w32(w, (uint32_t)a0); close_box(w);
    (void)stco_at;
    close_box(w); close_box(w); close_box(w); close_box(w);
    close_box(w);
    return w->n;
}

static void test_raw_pcm_synthetic(void) {
    static w_t w;
    struct nxvideo_demuxer d;
    mem_t m;
    size_t n = build_raw_pcm(&w, 0);
    CHECK(nxv_format_mp4.probe(w.b, n) == 100);
    CHECK(open_mem(&d, &m, w.b, n, 0) == NXVIDEO_SUCCESS);
    CHECK(index_sane(&d, n));
    CHECK(d.ntracks == 2);
    if (d.ntracks == 2) {
        nxv_track_t *v = &d.tracks[0], *a = &d.tracks[1];
        CHECK(v->st.codec == NXVIDEO_CODEC_RAWVIDEO && v->st.raw_layout == NXV_RAW_UYVY);
        CHECK(v->st.raw_format == NXVIDEO_PIXEL_YUV422P);
        CHECK(v->st.width == 8 && v->st.height == 4);
        CHECK(v->ts_den == 600 && v->tick_shift == 100 && v->offset_us == 250000);
        CHECK(v->count == 3);
        if (v->count == 3) {
            CHECK(v->samples[0].offset == 8 + 12 + 8 && v->samples[1].offset == 8 + 12 + 8 + 64);
            CHECK(v->samples[2].offset == 8 + 12 + 8 + 128 + 6000);
            CHECK(v->samples[2].dts == 400 && v->samples[2].size == 64);
            CHECK(!(v->samples[0].flags & NXV_SAMPLE_KEY) && (v->samples[2].flags & NXV_SAMPLE_KEY));
        }
        CHECK(v->st.duration_us == 1000000);
        CHECK(v->st.start_us == 250000 - 166667);   /* first frame lies before the edit */

        CHECK(a->st.codec == NXVIDEO_CODEC_PCM && a->st.sample_format == NXVIDEO_SAMPLE_S24LE);
        CHECK(a->st.channels == 2 && a->st.sample_rate == 8000 && a->st.block_align == 6);
        CHECK(a->st.bits_per_sample == 24);
        /* 6000 bytes in one chunk: one entry */
        CHECK(a->count == 1);
        if (a->count == 1) {
            CHECK(a->samples[0].size == 6000 && a->samples[0].duration == 1000);
            CHECK(a->samples[0].offset == 8 + 12 + 8 + 128);
        }
        CHECK(a->st.duration_us == 125000);
    }
    free_tracks(&d);

    /* An audio stsz that claims four billion frames in a tiny file: the
     * chunk table holds only 1000 of them, so the tables disagree. */
    n = build_raw_pcm(&w, 0xFFFFFFF0u);
    CHECK(open_mem(&d, &m, w.b, n, 0) == NXVIDEO_ERROR_FORMAT);
    free_tracks(&d);
}

/* File 2: fragmented MJPEG with trex defaults, default-base-is-moof,
 * tfdt v0 and first-sample flags. */
static size_t build_frag(w_t *w, uint32_t trun_count, int with_sizes) {
    size_t moof_at, data_off_at;
    memset(w, 0, sizeof *w);
    open_box(w, "ftyp"); wtag(w, "iso5"); w32(w, 0); wtag(w, "iso5"); close_box(w);
    open_box(w, "moov");
    w_mvhd(w, 1000, 0);
    open_box(w, "trak");
    w_tkhd(w, 7, 16, 16);
    open_box(w, "mdia");
    w_mdhd(w, 0, 100, 0);
    w_hdlr(w, "vide");
    open_box(w, "minf"); open_box(w, "stbl");
    full_box(w, "stsd", 0, 0); w32(w, 1);
    w_visual(w, "mjpa", 16, 16, 24); close_box(w);
    close_box(w);
    full_box(w, "stts", 0, 0); w32(w, 0); close_box(w);
    full_box(w, "stsc", 0, 0); w32(w, 0); close_box(w);
    full_box(w, "stsz", 0, 0); w32(w, 0); w32(w, 0); close_box(w);
    full_box(w, "stco", 0, 0); w32(w, 0); close_box(w);
    close_box(w); close_box(w); close_box(w); close_box(w);
    open_box(w, "mvex");
    full_box(w, "trex", 0, 0); w32(w, 7); w32(w, 1); w32(w, 10); w32(w, 100); w32(w, 0x00010000); close_box(w);
    close_box(w);
    close_box(w);

    moof_at = w->n;
    open_box(w, "moof");
    full_box(w, "mfhd", 0, 0); w32(w, 1); close_box(w);
    open_box(w, "traf");
    full_box(w, "tfhd", 0, 0x020000); w32(w, 7); close_box(w);
    full_box(w, "tfdt", 0, 0); w32(w, 50); close_box(w);
    full_box(w, "trun", 0, 0x000001 | 0x000004 | (with_sizes ? 0x000200 : 0));
    w32(w, trun_count);
    data_off_at = w->n; w32(w, 0);
    w32(w, 0x02000000);                         /* first sample: depends on nothing */
    if (with_sizes) for (uint32_t i = 0; i < trun_count; i++) w32(w, 100 + i);
    close_box(w);
    close_box(w);
    close_box(w);
    put32(w, data_off_at, (uint32_t)(w->n - moof_at + 8));
    open_box(w, "mdat");
    wzero(w, 400);
    close_box(w);
    return w->n;
}

static void test_frag_synthetic(void) {
    static w_t w;
    struct nxvideo_demuxer d;
    mem_t m;
    size_t n = build_frag(&w, 3, 0);
    CHECK(open_mem(&d, &m, w.b, n, 0) == NXVIDEO_SUCCESS);
    CHECK(index_sane(&d, n));
    CHECK(d.ntracks == 1);
    if (d.ntracks == 1) {
        nxv_track_t *v = &d.tracks[0];
        size_t data = n - 400;
        CHECK(v->st.codec == NXVIDEO_CODEC_MJPEG && v->st.width == 16);
        CHECK(v->count == 3);
        if (v->count == 3) {
            CHECK(v->samples[0].offset == data && v->samples[1].offset == data + 100);
            CHECK(v->samples[2].size == 100 && v->samples[2].duration == 10);
            CHECK(v->samples[0].dts == 50 && v->samples[2].dts == 70);
            CHECK((v->samples[0].flags & NXV_SAMPLE_KEY) && !(v->samples[1].flags & NXV_SAMPLE_KEY));
        }
        CHECK(v->st.start_us == 500000 && v->st.duration_us == 300000);
    }
    free_tracks(&d);

    /* per-sample sizes; the fourth sample (103 bytes) still fits in 400 */
    n = build_frag(&w, 4, 1);
    CHECK(open_mem(&d, &m, w.b, n, 0) == NXVIDEO_SUCCESS);
    CHECK(d.ntracks == 1 && d.tracks[0].count == 3);    /* 100+101+102+103 > 400: last is past the end */
    free_tracks(&d);

    /* a trun that claims a billion samples with no per-sample fields */
    n = build_frag(&w, 1000000000u, 0);
    CHECK(open_mem(&d, &m, w.b, n, 0) == NXVIDEO_ERROR_LIMIT);
    free_tracks(&d);
    /* the same count with per-sample fields cannot fit in the box */
    n = build_frag(&w, 3, 1);
    {
        /* patch the trun count (right after the trun's version/flags) */
        size_t at = 0;
        for (size_t i = 0; i + 4 <= n; i++) if (memcmp(w.b + i, "trun", 4) == 0) { at = i + 8; break; }
        CHECK(at != 0);
        put32(&w, at, 0x40000000u);
        CHECK(open_mem(&d, &m, w.b, n, 0) == NXVIDEO_ERROR_FORMAT);
        free_tracks(&d);
    }
}

/* ---- hostile inputs ---- */

static size_t find_box(const uint8_t *b, size_t n, const char *type) {
    for (size_t i = 4; i + 4 <= n; i++) if (memcmp(b + i, type, 4) == 0) return i - 4;
    return SIZE_MAX;
}

static void test_lying_boxes(void) {
    size_t n, at;
    uint8_t *buf = load(DATA "mp4_h264.mp4", &n);
    uint8_t *c;
    struct nxvideo_demuxer d;
    mem_t m;
    if (!buf) { CHECK(0); return; }
    c = (uint8_t *)malloc(n);
    if (!c) { free(buf); CHECK(0); return; }

    /* a trak that claims more than its moov */
    memcpy(c, buf, n);
    at = find_box(c, n, "trak");
    CHECK(at != SIZE_MAX);
    if (at != SIZE_MAX) {
        c[at] = 0; c[at + 1] = 0; c[at + 2] = 0x40; c[at + 3] = 0;
        CHECK(open_mem(&d, &m, c, n, 0) == NXVIDEO_ERROR_FORMAT);
        free_tracks(&d);
    }
    /* stsz with a per-sample table of 2^28 entries in a 4 KB file */
    memcpy(c, buf, n);
    at = find_box(c, n, "stsz");
    if (at != SIZE_MAX) {
        c[at + 16] = 0x10; c[at + 17] = 0; c[at + 18] = 0; c[at + 19] = 0;
        CHECK(open_mem(&d, &m, c, n, 0) == NXVIDEO_ERROR_FORMAT);
        free_tracks(&d);
        /* constant size 1 with a count past the index limit */
        c[at + 15] = 1;
        c[at + 16] = 0xFF; c[at + 17] = 0xFF; c[at + 18] = 0xFF; c[at + 19] = 0xF0;
        CHECK(open_mem(&d, &m, c, n, 0) == NXVIDEO_ERROR_LIMIT);
        free_tracks(&d);
    }
    /* moov that claims 30 MB in a 4 KB file: refused before allocating */
    memcpy(c, buf, n);
    at = find_box(c, n, "moov");
    if (at != SIZE_MAX) {
        c[at] = 0x01; c[at + 1] = 0xE0; c[at + 2] = 0; c[at + 3] = 0;
        CHECK(open_mem(&d, &m, c, n, 0) == NXVIDEO_ERROR_IO);
        free_tracks(&d);
        /* over the header limit */
        c[at] = 0x7F;
        CHECK(open_mem(&d, &m, c, n, 0) == NXVIDEO_ERROR_LIMIT);
        free_tracks(&d);
        /* 64-bit size smaller than its own header */
        memcpy(c, buf, n);
        c[at] = 0; c[at + 1] = 0; c[at + 2] = 0; c[at + 3] = 1;
        CHECK(open_mem(&d, &m, c, n, 0) != NXVIDEO_SUCCESS);
        free_tracks(&d);
    }
    /* mdhd time scale 0 */
    memcpy(c, buf, n);
    at = find_box(c, n, "mdhd");
    if (at != SIZE_MAX) {
        c[at + 20] = c[at + 21] = c[at + 22] = c[at + 23] = 0;
        CHECK(open_mem(&d, &m, c, n, 0) == NXVIDEO_ERROR_FORMAT);
        free_tracks(&d);
    }
    /* avcC that is not version 1 */
    memcpy(c, buf, n);
    at = find_box(c, n, "avcC");
    if (at != SIZE_MAX) {
        c[at + 8] = 2;
        CHECK(open_mem(&d, &m, c, n, 0) == NXVIDEO_ERROR_FORMAT);
        free_tracks(&d);
    }
    /* no moov at all */
    CHECK(open_mem(&d, &m, buf, 48, 0) == NXVIDEO_ERROR_FORMAT);
    free_tracks(&d);
    /* probe */
    CHECK(nxv_format_mp4.probe(buf, 7) == 0);
    CHECK(nxv_format_mp4.probe((const uint8_t *)"\0\0\0\x08RIFF", 8) == 0);
    CHECK(nxv_format_mp4.probe((const uint8_t *)"\0\0\0\x08moov", 8) > 0);
    CHECK(nxv_format_mp4.probe((const uint8_t *)"\0\0\0\x03" "ftyp", 8) == 0);
    free(c);
    free(buf);

    /* stsc whose first_chunk numbers go backwards */
    buf = load(DATA "mp4_h264_bframes.mp4", &n);
    if (!buf) { CHECK(0); return; }
    at = find_box(buf, n, "stsc");
    CHECK(at != SIZE_MAX);
    if (at != SIZE_MAX) {
        /* entries start at at + 16; make entry 2's first_chunk 1 */
        buf[at + 16 + 24 + 3] = 1;
        CHECK(open_mem(&d, &m, buf, n, 0) == NXVIDEO_ERROR_FORMAT);
        free_tracks(&d);
    }
    free(buf);
}

static uint32_t g_rng = 12345u;
static uint32_t rnd(void) { g_rng = g_rng * 1103515245u + 12345u; return g_rng >> 8; }

/* Cuts every fixture short at many lengths and flips bytes. Each open
 * must return an error or succeed with a sane index; the sanitizers catch
 * everything else. */
static void fuzz_file(const char *path) {
    size_t n, step, moov;
    uint8_t *buf = load(path, &n), *c;
    struct nxvideo_demuxer d;
    mem_t m;
    int bad = 0, ok = 0, runs = 0;
    if (!buf) { CHECK(0); return; }
    c = (uint8_t *)malloc(n);
    if (!c) { free(buf); CHECK(0); return; }

    step = n > 12000 ? 3 : 1;
    for (size_t len = 0; len <= n; len += step) {
        nxvideo_error_t e = open_mem(&d, &m, buf, len, 0);
        if (e == NXVIDEO_SUCCESS) { ok++; if (!index_sane(&d, len)) bad++; }
        free_tracks(&d);
        runs++;
    }
    /* flips: half anywhere, half inside the moov box (where they matter) */
    moov = find_box(buf, n, "moov");
    if (moov == SIZE_MAX) moov = 0;
    for (int it = 0; it < 6000; it++) {
        int flips = 1 + (int)(rnd() % 4);
        memcpy(c, buf, n);
        for (int k = 0; k < flips; k++) {
            size_t pos = (it & 1) ? moov + rnd() % (n - moov) : rnd() % n;
            uint32_t r = rnd();
            if (r & 0x100) c[pos] ^= (uint8_t)(1u << (r & 7));
            else c[pos] = (uint8_t)(r >> 16);
        }
        int hide = (it % 3) == 0;
        if (open_mem(&d, &m, c, n, hide) == NXVIDEO_SUCCESS) {
            ok++;
            /* With the size hidden, samples past the end stay in the index
             * (the read fails later); only the other invariants apply. */
            if (!index_sane(&d, hide ? SIZE_MAX : n)) bad++;
        }
        free_tracks(&d);
        runs++;
    }
    printf("  fuzz %s: %d opens, %d succeeded\n", path, runs, ok);
    CHECK(bad == 0);
    CHECK(ok > 0);
    free(c);
    free(buf);
}

static void fuzz_synthetic(void) {
    static w_t w, c;
    struct nxvideo_demuxer d;
    mem_t m;
    int bad = 0;
    size_t sizes[2];
    sizes[0] = build_raw_pcm(&w, 0);
    for (int pass = 0; pass < 2; pass++) {
        size_t n;
        if (pass == 1) sizes[1] = build_frag(&w, 3, 1);
        n = sizes[pass];
        for (size_t len = 0; len <= n; len++) {
            if (open_mem(&d, &m, w.b, len, 0) == NXVIDEO_SUCCESS && !index_sane(&d, len)) bad++;
            free_tracks(&d);
        }
        for (int it = 0; it < 4000; it++) {
            c = w;
            for (int k = 0; k < 1 + (int)(rnd() % 3); k++) c.b[rnd() % n] = (uint8_t)rnd();
            if (open_mem(&d, &m, c.b, n, 0) == NXVIDEO_SUCCESS && !index_sane(&d, n)) bad++;
            free_tracks(&d);
        }
    }
    CHECK(bad == 0);
}

int main(void) {
    test_mjpeg_pcm_mov();
    test_h264();
    test_h264_bframes_aac();
    test_frag();
    test_edit();
    test_raw_pcm_synthetic();
    test_frag_synthetic();
    test_lying_boxes();
    fuzz_file(DATA "mp4_mjpeg_pcm.mov");
    fuzz_file(DATA "mp4_h264.mp4");
    fuzz_file(DATA "mp4_h264_bframes.mp4");
    fuzz_file(DATA "mp4_frag.mp4");
    fuzz_file(DATA "mp4_edit.mp4");
    fuzz_synthetic();
    printf("nxvideo_mp4: %d checks, %d failed -> %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    printf("RESULT: %s\n", g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
