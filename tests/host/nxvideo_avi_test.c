/*
 * Host test for the NXVideo readers (src/core/io.c), the generic demuxer
 * (src/core/demux.c) and the AVI container (src/formats/avi.c).
 *
 * Fixtures: tests/host/data/nxvideo/avi_*.avi, made by make_avi_fixtures.sh
 * in that folder; the expected values below are what ffprobe printed for
 * them. OpenDML, absolute-idx1 and index-less variants are built in memory
 * from those files. Hostile inputs: every 7th truncation length, byte
 * flips and size-field rewrites; they must only fail cleanly.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "nxv_internal.h"

/* The MP4 module is written separately; this test only needs AVI. */
static int probe_never(const uint8_t *head, size_t len) { (void)head; (void)len; return 0; }
const nxv_format_t nxv_format_mp4 = { "mp4", probe_never, NULL };

static int g_checks, g_failed;
#define CHECK(cond) do {                                                      \
        g_checks++;                                                           \
        if (!(cond)) { g_failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

#define DATA "tests/host/data/nxvideo/"

/* ---- helpers ---- */

typedef struct { uint8_t *p; size_t n; } blob_t;

static blob_t load(const char *name) {
    blob_t b = { NULL, 0 };
    FILE *f = fopen(name, "rb");
    long n;
    if (!f) { printf("  cannot open %s (run from the repo root)\n", name); return b; }
    if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) > 0 && fseek(f, 0, SEEK_SET) == 0) {
        b.p = (uint8_t *)malloc((size_t)n);
        if (b.p && fread(b.p, 1, (size_t)n, f) == (size_t)n) b.n = (size_t)n;
        else { free(b.p); b.p = NULL; }
    }
    fclose(f);
    return b;
}

static blob_t dup_blob(blob_t b, size_t extra) {
    blob_t c = { (uint8_t *)malloc(b.n + extra + 1), b.n };
    if (c.p) memcpy(c.p, b.p, b.n);
    else c.n = 0;
    return c;
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }

/* first offset of a 4-byte tag at or after from, or 0 */
static size_t find_tag(blob_t b, const char *tag, size_t from) {
    for (size_t i = from; i + 4 <= b.n; i++)
        if (memcmp(b.p + i, tag, 4) == 0) return i;
    return 0;
}

static nxvideo_error_t open_mem(const uint8_t *p, size_t n, nxvideo_demuxer_t *d) {
    nxvideo_reader_t r;
    nxvideo_error_t err = nxvideo_reader_open_memory(&r, p, n);
    if (err != NXVIDEO_SUCCESS) return err;
    err = nxvideo_demuxer_open(&r, d);
    if (err != NXVIDEO_SUCCESS) nxvideo_reader_close(&r);   /* still ours on failure */
    return err;
}

/* One expected packet: stream, pts/dts (us), duration (us), size, ffprobe
 * pos (the offset of the data, after the chunk header), keyframe. */
typedef struct { int st; int64_t pts, dur; uint32_t size; int64_t pos; int key; } exp_pkt_t;

static const exp_pkt_t k_mjpeg_pcm[] = {
    { 0,      0, 100000, 1261,  9956, 1 }, { 1,      0, 128000, 2048, 11226, 1 },
    { 0, 100000, 100000, 1263, 13282, 1 }, { 1, 128000, 128000, 2048, 14554, 1 },
    { 0, 200000, 100000, 1262, 16610, 1 }, { 1, 256000, 128000, 2048, 17880, 1 },
    { 0, 300000, 100000, 1263, 19936, 1 }, { 1, 384000, 128000, 2048, 21208, 1 },
    { 0, 400000, 100000, 1264, 23264, 1 }, { 0, 500000, 100000, 1261, 24536, 1 },
    { 1, 512000, 128000, 2048, 25806, 1 }, { 0, 600000, 100000, 1258, 27862, 1 },
    { 1, 640000, 128000, 2048, 29128, 1 }, { 0, 700000, 100000, 1255, 31184, 1 },
    { 1, 768000, 128000, 2048, 32448, 1 }, { 0, 800000, 100000, 1248, 34504, 1 },
    { 1, 896000, 104000, 1664, 35760, 1 }, { 0, 900000, 100000, 1237, 37432, 1 },
};

static const exp_pkt_t k_h264[] = {
    { 0,      0, 40000, 1180, 5728, 1 }, { 0,  40000, 40000,  25, 6916, 0 },
    { 0,  80000, 40000,   40, 6950, 0 }, { 0, 120000, 40000,  38, 6998, 0 },
    { 0, 160000, 40000,   48, 7044, 0 }, { 0, 200000, 40000, 645, 7100, 1 },
    { 0, 240000, 40000,   24, 7754, 0 }, { 0, 280000, 40000,  27, 7786, 0 },
    { 0, 320000, 40000,   41, 7822, 0 }, { 0, 360000, 40000,  42, 7872, 0 },
    { 0, 400000, 40000,  564, 7922, 1 }, { 0, 440000, 40000,  11, 8494, 0 },
};

static const exp_pkt_t k_u8[] = {
    { 0,      0, 92880, 2048, 5628, 1 }, { 0,  92880, 92880, 2048, 7684, 1 },
    { 0, 185760, 14240,  314, 9740, 1 },
};

/* Reads every packet with nxvideo_demuxer_read and compares. keys: 0 to
 * skip the keyframe check (an index-less scan cannot know them). */
static void expect_packets(nxvideo_demuxer_t d, const exp_pkt_t *e, size_t n, int keys) {
    nxvideo_packet_t pkt;
    size_t i = 0;
    nxvideo_error_t err;
    nxvideo_packet_init(&pkt);
    while ((err = nxvideo_demuxer_read(d, &pkt)) == NXVIDEO_SUCCESS && i < n + 4) {
        if (i < n) {
            const exp_pkt_t *x = &e[i];
            int ok = pkt.stream_index == x->st && pkt.pts_us == x->pts && pkt.dts_us == x->pts &&
                     pkt.duration_us == x->dur && pkt.size == x->size && pkt.pos == x->pos &&
                     (!keys || pkt.keyframe == x->key);
            if (!ok)
                printf("  packet %zu: st %d pts %lld dur %lld size %zu pos %lld key %d\n", i, (int)pkt.stream_index,
                       (long long)pkt.pts_us, (long long)pkt.duration_us, pkt.size, (long long)pkt.pos, (int)pkt.keyframe);
            CHECK(ok);
            /* sixteen zero bytes after the data */
            int pad = 1;
            for (int k = 0; k < 16; k++) pad &= pkt.data[pkt.size + (size_t)k] == 0;
            CHECK(pad);
        }
        i++;
    }
    CHECK(err == NXVIDEO_ERROR_EOF);
    CHECK(i == n);
    CHECK(nxvideo_demuxer_read(d, &pkt) == NXVIDEO_ERROR_EOF);
    nxvideo_packet_free(&pkt);
}

/* read_stream over one stream gives that stream's packets of e[] in order */
static void expect_stream(nxvideo_demuxer_t d, int st, const exp_pkt_t *e, size_t n) {
    nxvideo_packet_t pkt;
    size_t k = 0, got = 0;
    nxvideo_packet_init(&pkt);
    while (nxvideo_demuxer_read_stream(d, st, &pkt) == NXVIDEO_SUCCESS && got < n + 4) {
        while (k < n && e[k].st != st) k++;
        CHECK(k < n);
        if (k < n) {
            CHECK(pkt.stream_index == st && pkt.pts_us == e[k].pts && pkt.size == e[k].size);
            k++;
        }
        got++;
    }
    while (k < n && e[k].st != st) k++;
    CHECK(k == n);
    nxvideo_packet_free(&pkt);
}

/* ---- readers ---- */

static void test_memory_reader(void) {
    static const uint8_t data[10] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 };
    nxvideo_reader_t r;
    uint8_t buf[16];
    CHECK(nxvideo_reader_open_memory(NULL, data, 10) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_reader_open_memory(&r, NULL, 10) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_reader_open_memory(&r, data, 10) == NXVIDEO_SUCCESS);
    CHECK(r.size(r.user) == 10);
    CHECK(r.read(r.user, buf, 4) == 4 && buf[3] == 3);
    CHECK(r.read(r.user, buf, 16) == 6 && buf[0] == 4 && buf[5] == 9);
    CHECK(r.read(r.user, buf, 16) == 0);
    CHECK(r.seek(r.user, 8) == 0 && r.read(r.user, buf, 4) == 2 && buf[0] == 8);
    CHECK(r.seek(r.user, 1000) == 0 && r.read(r.user, buf, 4) == 0);
    CHECK(r.seek(r.user, UINT64_MAX) == 0 && r.read(r.user, buf, 4) == 0);
    CHECK(r.read(r.user, buf, 0) == 0);
    nxvideo_reader_close(&r);
    CHECK(r.read == NULL && r.user == NULL);
    nxvideo_reader_close(&r);       /* closing twice is harmless */
    nxvideo_reader_close(NULL);

    CHECK(nxvideo_reader_open_memory(&r, NULL, 0) == NXVIDEO_SUCCESS);
    CHECK(r.size(r.user) == 0 && r.read(r.user, buf, 4) == 0);
    nxvideo_reader_close(&r);
}

static void test_file_reader(void) {
    nxvideo_reader_t r;
    nxvideo_demuxer_t d = NULL;
    uint8_t buf[12];
    CHECK(nxvideo_reader_open_file(&r, DATA "no_such_file.avi") == NXVIDEO_ERROR_IO);
    CHECK(nxvideo_reader_open_file(&r, NULL) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_reader_open_file(&r, "") == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_reader_open_file(NULL, DATA "avi_h264.avi") == NXVIDEO_ERROR_INVALID);

    CHECK(nxvideo_reader_open_file(&r, DATA "avi_h264.avi") == NXVIDEO_SUCCESS);
    CHECK(r.size(r.user) == 8706);
    CHECK(r.read(r.user, buf, 12) == 12 && memcmp(buf, "RIFF", 4) == 0 && memcmp(buf + 8, "AVI ", 4) == 0);
    CHECK(r.seek(r.user, 8700) == 0 && r.read(r.user, buf, 12) == 6);
    CHECK(r.seek(r.user, 100000) == 0 && r.read(r.user, buf, 12) == 0);
    CHECK(r.seek(r.user, 0) == 0 && r.read(r.user, buf, 4) == 4 && memcmp(buf, "RIFF", 4) == 0);
    CHECK(nxvideo_demuxer_open(&r, &d) == NXVIDEO_SUCCESS);
    if (d) {
        CHECK(nxvideo_demuxer_size(d) == 8706);
        expect_packets(d, k_h264, sizeof k_h264 / sizeof k_h264[0], 1);
        nxvideo_demuxer_close(d);   /* closes the file */
    } else {
        nxvideo_reader_close(&r);
    }
}

/* ---- AVI ---- */

static void test_mjpeg_pcm(blob_t b) {
    nxvideo_demuxer_t d = NULL;
    const nxvideo_stream_t *v, *a;
    nxvideo_packet_t pkt;
    int64_t actual = -1;
    const size_t n = sizeof k_mjpeg_pcm / sizeof k_mjpeg_pcm[0];

    CHECK(open_mem(b.p, b.n, &d) == NXVIDEO_SUCCESS);
    if (!d) return;
    CHECK(strcmp(nxvideo_demuxer_container(d), "avi") == 0);
    CHECK(nxvideo_demuxer_stream_count(d) == 2);
    CHECK(nxvideo_demuxer_size(d) == (int64_t)b.n);
    CHECK(nxvideo_demuxer_duration(d) == 1000000);
    CHECK(nxvideo_demuxer_find_stream(d, NXVIDEO_MEDIA_VIDEO) == 0);
    CHECK(nxvideo_demuxer_find_stream(d, NXVIDEO_MEDIA_AUDIO) == 1);
    CHECK(nxvideo_demuxer_find_stream(d, NXVIDEO_MEDIA_UNKNOWN) == -1);
    CHECK(nxvideo_demuxer_stream(d, 2) == NULL && nxvideo_demuxer_stream(d, -1) == NULL);

    v = nxvideo_demuxer_stream(d, 0);
    a = nxvideo_demuxer_stream(d, 1);
    CHECK(v && a);
    if (!v || !a) { nxvideo_demuxer_close(d); return; }
    CHECK(v->index == 0 && v->type == NXVIDEO_MEDIA_VIDEO && v->codec == NXVIDEO_CODEC_MJPEG);
    CHECK(v->fourcc == NXV_TAG('M', 'J', 'P', 'G') && strcmp(v->codec_name, "Motion JPEG") == 0);
    CHECK(v->width == 64 && v->height == 48 && v->bits_per_pixel == 24);
    CHECK(v->frame_rate.num == 10 && v->frame_rate.den == 1);
    CHECK(v->sample_count == 10 && v->duration_us == 1000000 && v->start_us == 0);
    CHECK(v->extradata == NULL && v->extradata_size == 0);
    CHECK(a->index == 1 && a->type == NXVIDEO_MEDIA_AUDIO && a->codec == NXVIDEO_CODEC_PCM);
    CHECK(a->fourcc == 1 && a->sample_format == NXVIDEO_SAMPLE_S16LE);
    CHECK(a->sample_rate == 8000 && a->channels == 1 && a->bits_per_sample == 16 && a->block_align == 2);
    CHECK(a->sample_count == 8 && a->duration_us == 1000000 && a->start_us == 0);
    CHECK(a->bitrate == 128000);

    expect_packets(d, k_mjpeg_pcm, n, 1);

    /* read_stream: independent cursors */
    CHECK(nxvideo_demuxer_seek(d, 0, NULL) == NXVIDEO_SUCCESS);
    expect_stream(d, 0, k_mjpeg_pcm, n);
    expect_stream(d, 1, k_mjpeg_pcm, n);
    nxvideo_packet_init(&pkt);
    CHECK(nxvideo_demuxer_read_stream(d, 0, &pkt) == NXVIDEO_ERROR_EOF);
    CHECK(nxvideo_demuxer_read_stream(d, 2, &pkt) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_demuxer_read_stream(d, -1, &pkt) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_demuxer_read_stream(d, 0, NULL) == NXVIDEO_ERROR_INVALID);

    /* seek: video to the keyframe at or before, audio to the sample holding it */
    CHECK(nxvideo_demuxer_seek(d, 450000, &actual) == NXVIDEO_SUCCESS && actual == 400000);
    CHECK(nxvideo_demuxer_read(d, &pkt) == NXVIDEO_SUCCESS && pkt.stream_index == 1 && pkt.pts_us == 384000);
    CHECK(nxvideo_demuxer_read(d, &pkt) == NXVIDEO_SUCCESS && pkt.stream_index == 0 && pkt.pts_us == 400000);
    CHECK(nxvideo_demuxer_seek(d, 400000, &actual) == NXVIDEO_SUCCESS && actual == 400000);
    CHECK(nxvideo_demuxer_read_stream(d, 0, &pkt) == NXVIDEO_SUCCESS && pkt.pts_us == 400000 && pkt.size == 1264);
    CHECK(nxvideo_demuxer_seek(d, -5000000, &actual) == NXVIDEO_SUCCESS && actual == 0);
    CHECK(nxvideo_demuxer_read_stream(d, 1, &pkt) == NXVIDEO_SUCCESS && pkt.pts_us == 0);
    CHECK(nxvideo_demuxer_seek(d, 50000000, &actual) == NXVIDEO_SUCCESS && actual == 900000);
    CHECK(nxvideo_demuxer_read_stream(d, 1, &pkt) == NXVIDEO_SUCCESS && pkt.pts_us == 896000);
    CHECK(nxvideo_demuxer_read_stream(d, 0, &pkt) == NXVIDEO_SUCCESS && pkt.pts_us == 900000);
    CHECK(nxvideo_demuxer_read(d, &pkt) == NXVIDEO_ERROR_EOF);
    CHECK(nxvideo_demuxer_seek(d, 0, &actual) == NXVIDEO_SUCCESS && actual == 0);
    nxvideo_packet_free(&pkt);
    expect_packets(d, k_mjpeg_pcm, n, 1);
    nxvideo_demuxer_close(d);

    /* a reader that does not know its size */
    {
        nxvideo_reader_t r;
        CHECK(nxvideo_reader_open_memory(&r, b.p, b.n) == NXVIDEO_SUCCESS);
        r.size = NULL;
        d = NULL;
        CHECK(nxvideo_demuxer_open(&r, &d) == NXVIDEO_SUCCESS);
        if (d) {
            CHECK(nxvideo_demuxer_size(d) == -1);
            expect_packets(d, k_mjpeg_pcm, n, 1);
            nxvideo_demuxer_close(d);
        } else {
            nxvideo_reader_close(&r);
        }
    }
}

/* idx1 rewritten with absolute offsets */
static void test_idx1_absolute(blob_t b) {
    blob_t c = dup_blob(b, 0);
    size_t movi = find_tag(c, "movi", 12), idx = find_tag(c, "idx1", movi);
    nxvideo_demuxer_t d = NULL;
    CHECK(movi && idx);
    if (!movi || !idx || !c.p) { free(c.p); return; }
    uint32_t len = (uint32_t)c.p[idx + 4] | ((uint32_t)c.p[idx + 5] << 8) | ((uint32_t)c.p[idx + 6] << 16) |
                   ((uint32_t)c.p[idx + 7] << 24);
    for (size_t e = idx + 8; e + 16 <= idx + 8 + len && e + 16 <= c.n; e += 16) {
        uint8_t *o = c.p + e + 8;
        uint32_t off = (uint32_t)o[0] | ((uint32_t)o[1] << 8) | ((uint32_t)o[2] << 16) | ((uint32_t)o[3] << 24);
        put32(o, off + (uint32_t)movi);
    }
    CHECK(open_mem(c.p, c.n, &d) == NXVIDEO_SUCCESS);
    if (d) {
        expect_packets(d, k_mjpeg_pcm, sizeof k_mjpeg_pcm / sizeof k_mjpeg_pcm[0], 1);
        nxvideo_demuxer_close(d);
    }
    free(c.p);
}

/* idx1 removed: the movi list is scanned */
static void test_no_index(blob_t b, const exp_pkt_t *e, size_t n, int keys_known) {
    blob_t c = dup_blob(b, 0);
    size_t idx = find_tag(c, "idx1", 12);
    nxvideo_demuxer_t d = NULL;
    CHECK(idx != 0);
    if (!idx || !c.p) { free(c.p); return; }
    memcpy(c.p + idx, "JUNK", 4);
    CHECK(open_mem(c.p, c.n, &d) == NXVIDEO_SUCCESS);
    if (d) {
        expect_packets(d, e, n, keys_known);
        if (!keys_known) {
            /* only the first sample is known to be a keyframe */
            int64_t actual = -1;
            CHECK(nxvideo_demuxer_seek(d, 300000, &actual) == NXVIDEO_SUCCESS && actual == 0);
        }
        nxvideo_demuxer_close(d);
    }
    free(c.p);
}

/* Turn an ffmpeg AVI into an OpenDML one: the JUNK placeholder in every
 * strl becomes an 'indx' super index, 'ix##' chunks built from idx1 are
 * appended, and idx1 is hidden. bad_ix: give stream 0's ix chunk the wrong
 * stream number, so the reader must fall back (idx1 is kept then). */
static blob_t make_odml(blob_t b, int bad_ix) {
    blob_t c = dup_blob(b, 65536);
    size_t movi = find_tag(b, "movi", 12), idx = find_tag(b, "idx1", movi);
    size_t pos = 12, strl_junk[4];
    int nstrl = 0;
    if (!c.p || !movi || !idx) { free(c.p); c.p = NULL; c.n = 0; return c; }

    /* the JUNK chunk right after each strf */
    for (size_t s = find_tag(b, "strf", pos); s && nstrl < 4; s = find_tag(b, "strf", s + 4)) {
        size_t flen = (size_t)b.p[s + 4] | ((size_t)b.p[s + 5] << 8);
        size_t j = s + 8 + flen + (flen & 1);
        if (j + 8 <= b.n && memcmp(b.p + j, "JUNK", 4) == 0) strl_junk[nstrl++] = j;
        if (s > movi) break;
    }
    uint32_t ilen = (uint32_t)b.p[idx + 4] | ((uint32_t)b.p[idx + 5] << 8) | ((uint32_t)b.p[idx + 6] << 16);
    const uint64_t base = movi;     /* qwBaseOffset: make the entries relative to something */

    for (int st = 0; st < nstrl; st++) {
        size_t ix = c.n, cnt = 0;
        uint8_t *h = c.p + ix;
        memcpy(h, "ix0", 3);
        h[3] = (uint8_t)('0' + st);
        for (size_t e = idx + 8; e + 16 <= idx + 8 + ilen; e += 16) {
            const uint8_t *en = b.p + e;
            if (en[0] != '0' || en[1] != (uint8_t)('0' + st)) continue;
            uint32_t flags = en[4] | ((uint32_t)en[5] << 8), off = en[8] | ((uint32_t)en[9] << 8) |
                             ((uint32_t)en[10] << 16) | ((uint32_t)en[11] << 24);
            uint32_t size = en[12] | ((uint32_t)en[13] << 8) | ((uint32_t)en[14] << 16);
            uint64_t data = movi + off + 8;
            put32(h + 8 + 24 + cnt * 8, (uint32_t)(data - base));
            put32(h + 8 + 28 + cnt * 8, size | ((flags & 0x10) ? 0 : 0x80000000u));
            cnt++;
        }
        put32(h + 4, (uint32_t)(24 + cnt * 8));
        put16(h + 8, 2);                    /* wLongsPerEntry */
        h[10] = 0; h[11] = 1;               /* AVI_INDEX_OF_CHUNKS */
        put32(h + 12, (uint32_t)cnt);
        memcpy(h + 16, st == 0 && bad_ix ? "05dc" : (st == 0 ? "00dc" : "01wb"), 4);
        put64(h + 20, base);
        put32(h + 28, 0);
        c.n += 8 + 24 + cnt * 8;

        uint8_t *j = c.p + strl_junk[st];
        memcpy(j, "indx", 4);               /* keeps the JUNK size (plenty) */
        memset(j + 8, 0, 24 + 16);
        put16(j + 8, 4);
        j[10] = 0; j[11] = 0;               /* AVI_INDEX_OF_INDEXES */
        put32(j + 12, 1);
        memcpy(j + 16, st == 0 ? "00dc" : "01wb", 4);
        put64(j + 32, ix);
        put32(j + 40, (uint32_t)(8 + 24 + cnt * 8));
        put32(j + 44, (uint32_t)cnt);
    }
    if (!bad_ix) memcpy(c.p + idx, "JUNK", 4);
    return c;
}

static void test_odml(blob_t b, const exp_pkt_t *e, size_t n) {
    for (int bad = 0; bad < 2; bad++) {
        blob_t c = make_odml(b, bad);
        nxvideo_demuxer_t d = NULL;
        CHECK(c.p != NULL);
        if (!c.p) continue;
        CHECK(find_tag(c, "indx", 12) != 0);
        CHECK(open_mem(c.p, c.n, &d) == NXVIDEO_SUCCESS);
        if (d) {
            expect_packets(d, e, n, 1);
            nxvideo_demuxer_close(d);
        }
        free(c.p);
    }
}

static void test_h264(blob_t b) {
    nxvideo_demuxer_t d = NULL;
    const nxvideo_stream_t *v;
    int64_t actual = -1;
    nxvideo_packet_t pkt;
    CHECK(open_mem(b.p, b.n, &d) == NXVIDEO_SUCCESS);
    if (!d) return;
    v = nxvideo_demuxer_stream(d, 0);
    CHECK(nxvideo_demuxer_stream_count(d) == 1 && v != NULL);
    if (v) {
        CHECK(v->codec == NXVIDEO_CODEC_H264 && v->fourcc == NXV_TAG('H', '2', '6', '4'));
        CHECK(v->width == 64 && v->height == 48);
        CHECK(v->frame_rate.num == 25 && v->frame_rate.den == 1);
        CHECK(v->sample_count == 12 && v->duration_us == 480000);
    }
    CHECK(nxvideo_demuxer_find_stream(d, NXVIDEO_MEDIA_AUDIO) == -1);
    expect_packets(d, k_h264, sizeof k_h264 / sizeof k_h264[0], 1);
    nxvideo_packet_init(&pkt);
    CHECK(nxvideo_demuxer_seek(d, 300000, &actual) == NXVIDEO_SUCCESS && actual == 200000);
    CHECK(nxvideo_demuxer_read(d, &pkt) == NXVIDEO_SUCCESS && pkt.keyframe && pkt.size == 645);
    CHECK(nxvideo_demuxer_seek(d, 199999, &actual) == NXVIDEO_SUCCESS && actual == 0);
    CHECK(nxvideo_demuxer_seek(d, 400000, &actual) == NXVIDEO_SUCCESS && actual == 400000);
    CHECK(nxvideo_demuxer_seek(d, 10000000, NULL) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_demuxer_read(d, &pkt) == NXVIDEO_SUCCESS && pkt.pts_us == 400000);
    nxvideo_packet_free(&pkt);
    nxvideo_demuxer_close(d);
}

typedef struct {
    const char *file;
    uint32_t fourcc;
    nxvideo_pixel_format_t fmt;
    uint32_t layout, flipped_layout;
    uint32_t size;
} raw_case_t;

static void test_raw(void) {
    static const raw_case_t cases[] = {
        { DATA "avi_raw_bgr24.avi",   0, NXVIDEO_PIXEL_BGR24,   NXV_RAW_BGR24_TOPDOWN, NXV_RAW_BGR24_BOTTOMUP, 576 },
        { DATA "avi_raw_bgra.avi",    0, NXVIDEO_PIXEL_BGRA32,  NXV_RAW_BGRA_TOPDOWN,  NXV_RAW_BGRA_BOTTOMUP,  768 },
        { DATA "avi_raw_yuv420p.avi", NXV_TAG('I', '4', '2', '0'), NXVIDEO_PIXEL_YUV420P, NXV_RAW_I420, NXV_RAW_I420, 288 },
        { DATA "avi_raw_gray.avi",    NXV_TAG('Y', '8', '0', '0'), NXVIDEO_PIXEL_GRAY8, NXV_RAW_GRAY8, NXV_RAW_GRAY8, 192 },
        { DATA "avi_raw_yuyv422.avi", NXV_TAG('Y', 'U', 'Y', '2'), NXVIDEO_PIXEL_YUV422P, NXV_RAW_YUY2, NXV_RAW_YUY2, 384 },
        { DATA "avi_raw_uyvy422.avi", NXV_TAG('U', 'Y', 'V', 'Y'), NXVIDEO_PIXEL_YUV422P, NXV_RAW_UYVY, NXV_RAW_UYVY, 384 },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const raw_case_t *rc = &cases[i];
        blob_t b = load(rc->file);
        CHECK(b.p != NULL);
        if (!b.p) continue;
        for (int flip = 0; flip < 2; flip++) {
            nxvideo_demuxer_t d = NULL;
            nxvideo_packet_t pkt;
            int count = 0;
            if (flip) {
                /* negate biHeight: bottom-up for RGB */
                size_t s = find_tag(b, "strf", 12);
                CHECK(s != 0);
                if (!s) break;
                int32_t h = (int32_t)((uint32_t)b.p[s + 16] | ((uint32_t)b.p[s + 17] << 8) |
                                      ((uint32_t)b.p[s + 18] << 16) | ((uint32_t)b.p[s + 19] << 24));
                put32(b.p + s + 16, (uint32_t)(-h));
            }
            CHECK(open_mem(b.p, b.n, &d) == NXVIDEO_SUCCESS);
            if (!d) continue;
            const nxvideo_stream_t *v = nxvideo_demuxer_stream(d, 0);
            CHECK(v && v->codec == NXVIDEO_CODEC_RAWVIDEO && v->fourcc == rc->fourcc && v->raw_format == rc->fmt);
            CHECK(v && v->raw_layout == (flip ? rc->flipped_layout : rc->layout));
            CHECK(v && v->width == 16 && v->height == 12 && v->frame_rate.num == 5 && v->frame_rate.den == 1);
            CHECK(v && v->duration_us == 600000 && v->sample_count == 3);
            nxvideo_packet_init(&pkt);
            while (nxvideo_demuxer_read(d, &pkt) == NXVIDEO_SUCCESS && count < 10) {
                CHECK(pkt.size == rc->size && pkt.keyframe && pkt.pts_us == 200000 * count);
                count++;
            }
            CHECK(count == 3);
            nxvideo_packet_free(&pkt);
            nxvideo_demuxer_close(d);
        }
        free(b.p);
    }
}

static void test_audio_only(void) {
    nxvideo_demuxer_t d = NULL;
    blob_t b = load(DATA "avi_pcm_u8.avi");
    int64_t actual = -1;
    nxvideo_packet_t pkt;
    CHECK(b.p != NULL);
    if (b.p && open_mem(b.p, b.n, &d) == NXVIDEO_SUCCESS) {
        const nxvideo_stream_t *a = nxvideo_demuxer_stream(d, 0);
        CHECK(a && a->codec == NXVIDEO_CODEC_PCM && a->sample_format == NXVIDEO_SAMPLE_U8);
        CHECK(a && a->channels == 2 && a->sample_rate == 11025 && a->block_align == 2 && a->bits_per_sample == 8);
        CHECK(a && a->duration_us == 200000 && a->sample_count == 3);
        CHECK(nxvideo_demuxer_find_stream(d, NXVIDEO_MEDIA_VIDEO) == -1);
        expect_packets(d, k_u8, 3, 1);
        /* no video: the audio stream is the reference */
        nxvideo_packet_init(&pkt);
        CHECK(nxvideo_demuxer_seek(d, 100000, &actual) == NXVIDEO_SUCCESS && actual == 92880);
        CHECK(nxvideo_demuxer_read(d, &pkt) == NXVIDEO_SUCCESS && pkt.pts_us == 92880);
        nxvideo_packet_free(&pkt);
        nxvideo_demuxer_close(d);
    } else {
        CHECK(0);
    }
    free(b.p);

    static const struct { const char *f; nxvideo_sample_format_t sf; int bits; uint32_t size; } other[] = {
        { DATA "avi_pcm_f32.avi",   NXVIDEO_SAMPLE_F32LE, 32, 3200 },
        { DATA "avi_pcm_mulaw.avi", NXVIDEO_SAMPLE_MULAW,  8,  800 },
    };
    for (size_t i = 0; i < 2; i++) {
        b = load(other[i].f);
        d = NULL;
        CHECK(b.p != NULL);
        if (b.p && open_mem(b.p, b.n, &d) == NXVIDEO_SUCCESS) {
            const nxvideo_stream_t *a = nxvideo_demuxer_stream(d, 0);
            CHECK(a && a->codec == NXVIDEO_CODEC_PCM && a->sample_format == other[i].sf);
            CHECK(a && a->channels == 1 && a->sample_rate == 8000 && a->bits_per_sample == other[i].bits);
            CHECK(a && a->block_align == other[i].bits / 8 && a->duration_us == 100000);
            nxvideo_packet_init(&pkt);
            CHECK(nxvideo_demuxer_read(d, &pkt) == NXVIDEO_SUCCESS && pkt.size == other[i].size &&
                  pkt.pts_us == 0 && pkt.duration_us == 100000 && pkt.keyframe);
            CHECK(nxvideo_demuxer_read(d, &pkt) == NXVIDEO_ERROR_EOF);
            nxvideo_packet_free(&pkt);
            nxvideo_demuxer_close(d);
        } else {
            CHECK(0);
        }
        free(b.p);
    }
}

static void test_bad_args(blob_t b) {
    nxvideo_demuxer_t d = (nxvideo_demuxer_t)1;
    nxvideo_reader_t r;
    static const uint8_t not_avi[64] = "RIFF\x10\x00\x00\x00WAVEfmt ";
    nxvideo_packet_t pkt;
    CHECK(nxvideo_demuxer_open(NULL, &d) == NXVIDEO_ERROR_INVALID && d == NULL);
    CHECK(nxvideo_reader_open_memory(&r, b.p, b.n) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_demuxer_open(&r, NULL) == NXVIDEO_ERROR_INVALID);
    nxvideo_reader_close(&r);
    CHECK(open_mem(not_avi, sizeof not_avi, &d) == NXVIDEO_ERROR_FORMAT);
    CHECK(open_mem(b.p, 0, &d) == NXVIDEO_ERROR_FORMAT);
    CHECK(open_mem(b.p, 11, &d) == NXVIDEO_ERROR_FORMAT);
    CHECK(open_mem(b.p, 13, &d) == NXVIDEO_ERROR_FORMAT);
    nxvideo_packet_init(&pkt);
    CHECK(nxvideo_demuxer_read(NULL, &pkt) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_demuxer_seek(NULL, 0, NULL) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_demuxer_stream_count(NULL) == 0);
    CHECK(nxvideo_demuxer_stream(NULL, 0) == NULL);
    CHECK(nxvideo_demuxer_find_stream(NULL, NXVIDEO_MEDIA_VIDEO) == -1);
    CHECK(nxvideo_demuxer_size(NULL) == -1);
    nxvideo_demuxer_close(NULL);
}

/* ---- hostile inputs ---- */

static uint32_t g_rng = 0x12345678u;
static uint32_t rnd(void) { g_rng = g_rng * 1664525u + 1013904223u; return g_rng >> 8; }

static int g_opened;

/* Open, read everything both ways, seek around. Only cleanliness counts. */
static void exercise(const uint8_t *p, size_t n, int unknown_size) {
    nxvideo_reader_t r;
    nxvideo_demuxer_t d = NULL;
    nxvideo_packet_t pkt;
    if (nxvideo_reader_open_memory(&r, p, n) != NXVIDEO_SUCCESS) return;
    if (unknown_size) r.size = NULL;
    if (nxvideo_demuxer_open(&r, &d) != NXVIDEO_SUCCESS) { nxvideo_reader_close(&r); return; }
    g_opened++;
    nxvideo_packet_init(&pkt);
    for (int i = 0; i < 4000 && nxvideo_demuxer_read(d, &pkt) != NXVIDEO_ERROR_EOF; i++) { }
    for (int s = 0; s < nxvideo_demuxer_stream_count(d); s++) {
        const nxvideo_stream_t *st = nxvideo_demuxer_stream(d, s);
        (void)st->codec_name[sizeof st->codec_name - 1];
        CHECK(memchr(st->codec_name, 0, sizeof st->codec_name) != NULL);
        nxvideo_demuxer_seek(d, (int64_t)(rnd() % 2000000) - 100000, NULL);
        for (int i = 0; i < 4000 && nxvideo_demuxer_read_stream(d, s, &pkt) != NXVIDEO_ERROR_EOF; i++) { }
    }
    nxvideo_demuxer_seek(d, INT64_MAX, NULL);
    nxvideo_demuxer_seek(d, INT64_MIN, NULL);
    (void)nxvideo_demuxer_read(d, &pkt);
    nxvideo_packet_free(&pkt);
    nxvideo_demuxer_close(d);
}

static void hostile(blob_t b, const char *name) {
    blob_t c = dup_blob(b, 0);
    static const uint32_t evil[] = { 0, 1, 3, 4, 7, 8, 16, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu, 0xFFFFFFF8u, 0x10000u };
    int before = g_checks;
    if (!c.p) { CHECK(0); return; }
    g_opened = 0;
    for (size_t len = 0; len <= b.n; len += 7) exercise(b.p, len, (len / 7) % 5 == 0);
    for (int it = 0; it < 600; it++) {
        memcpy(c.p, b.p, b.n);
        int flips = 1 + (int)(rnd() % 8);
        for (int k = 0; k < flips; k++) {
            /* half the damage lands in the headers, where it matters most */
            size_t at = (it & 1) ? rnd() % (b.n < 6144 ? b.n : 6144) : rnd() % b.n;
            if (rnd() % 3 == 0 && at + 4 <= b.n) put32(c.p + (at & ~(size_t)3), evil[rnd() % 12]);
            else c.p[at] ^= (uint8_t)(1u << (rnd() % 8));
        }
        exercise(c.p, c.n, it % 7 == 0);
    }
    printf("  hostile %s: %d of the damaged copies still opened\n", name, g_opened);
    CHECK(g_checks >= before);
    free(c.p);
}

int main(void) {
    blob_t mj = load(DATA "avi_mjpeg_pcm.avi");
    blob_t h264 = load(DATA "avi_h264.avi");
    CHECK(mj.p != NULL && h264.p != NULL);
    if (!mj.p || !h264.p) {
        printf("nxvideo_avi: %d checks, %d failed -> FAIL\nRESULT: FAIL\n", g_checks, g_failed);
        return 1;
    }

    test_memory_reader();
    test_file_reader();
    test_bad_args(mj);
    test_mjpeg_pcm(mj);
    test_idx1_absolute(mj);
    test_no_index(mj, k_mjpeg_pcm, sizeof k_mjpeg_pcm / sizeof k_mjpeg_pcm[0], 1);
    test_no_index(h264, k_h264, sizeof k_h264 / sizeof k_h264[0], 0);
    test_odml(mj, k_mjpeg_pcm, sizeof k_mjpeg_pcm / sizeof k_mjpeg_pcm[0]);
    test_odml(h264, k_h264, sizeof k_h264 / sizeof k_h264[0]);
    test_h264(h264);
    test_raw();
    test_audio_only();

    hostile(mj, "avi_mjpeg_pcm");
    hostile(h264, "avi_h264");
    {
        blob_t od = make_odml(h264, 0);
        if (od.p) hostile(od, "odml(avi_h264)");
        free(od.p);
        od = make_odml(mj, 0);
        if (od.p) hostile(od, "odml(avi_mjpeg_pcm)");
        free(od.p);
    }
    {
        blob_t u8 = load(DATA "avi_pcm_u8.avi");
        if (u8.p) hostile(u8, "avi_pcm_u8");
        free(u8.p);
    }

    free(mj.p);
    free(h264.p);
    printf("nxvideo_avi: %d checks, %d failed -> %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    printf("RESULT: %s\n", g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
