/*
 * Host test for the NXVideo H.264 decoder (nxvideo/src/codecs/h264, the
 * engine adapter nxvideo/src/codecs/h264.c).
 *
 * Runs without ffmpeg: every fixture stream has a .crc file with the
 * Adler-32 of each frame as ffmpeg decodes it (make_h264_fixtures.sh), and
 * the decoder must produce exactly those frames.
 *
 *   - library API: bad arguments, limits, strerror, two decoders side by side
 *   - elementary streams, frame by frame: Constrained Baseline (CAVLC,
 *     slices), Main (CABAC, B-frames, spatial and temporal direct, weighted
 *     prediction), High (8x8 transform, scaling matrices, cropping), I_PCM,
 *     VUI range / matrix
 *   - through the engine: MP4 (avcC, length prefixed), fragmented MP4, AVI
 *     (Annex B), demuxer -> decoder -> frames with presentation times in
 *     order, also with B-frames; the same through the timed player
 *   - seek + flush: decoding restarts at the keyframe with the right picture
 *   - streams that must be refused with a reason: interlaced, High 10,
 *     4:2:2, 4:4:4
 *   - hostile input: every truncation of a stream, random bit flips, damaged
 *     avcC, damaged containers; nothing may crash, leak or hang (the test is
 *     built with AddressSanitizer and UBSan)
 *
 * Fixtures: tests/host/data/nxvideo. Run from the repository root.
 *
 * Build (the globs are written [a-z]*.c only because a slash followed by a
 * star cannot stand inside a C comment):
 *   gcc -std=c11 -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=undefined \
 *       -DNXVIDEO_HAVE_H264 -Inxvideo/include -Inxvideo/src tests/host/nxvideo_h264_test.c \
 *       nxvideo/src/core/[a-z]*.c nxvideo/src/formats/[a-z]*.c nxvideo/src/codecs/[a-z]*.c \
 *       nxvideo/src/codecs/h264/[a-z]*.c nxvideo/src/convert/[a-z]*.c -lm -o nxvideo_h264_test
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include "nxvideo/nxvideo.h"
#include "codecs/h264/nxh264.h"

static int g_checks, g_failed;
#define CHECK(cond) do {                                                      \
        g_checks++;                                                           \
        if (!(cond)) { g_failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

#define DATA_DIR "tests/host/data/nxvideo/"
#define MAX_FRAMES 64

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

/* The checksums of a .crc file (one "0x%08x" per line). */
static int read_crcs(const char *name, uint32_t *crc, int cap) {
    char path[256], line[64];
    FILE *f;
    int n = 0;
    snprintf(path, sizeof path, DATA_DIR "%s", name);
    f = fopen(path, "r");
    if (!f) { printf("  cannot open %s\n", path); return 0; }
    while (n < cap && fgets(line, sizeof line, f)) crc[n++] = (uint32_t)strtoul(line, NULL, 16);
    fclose(f);
    return n;
}

static uint32_t g_rng = 0x13572468u;
static uint32_t rnd(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

/* Adler-32 as ffmpeg's framecrc computes it: over Y, then U, then V rows. */
static uint32_t adler_rows(uint32_t ad, const uint8_t *p, int stride, int w, int h) {
    uint32_t a = ad & 0xFFFF, b = ad >> 16;
    for (int y = 0; y < h; y++) {
        const uint8_t *row = p + (size_t)y * (size_t)stride;
        for (int x = 0; x < w; x++) {
            a += row[x];
            if (a >= 65521) a -= 65521;
            b += a;
            if (b >= 65521) b -= 65521;
        }
    }
    return b << 16 | a;
}

static uint32_t crc_planes(const uint8_t *const plane[3], const int32_t stride[3], int w, int h) {
    uint32_t ad = adler_rows(0, plane[0], stride[0], w, h);     /* ffmpeg starts framecrc at 0 */
    ad = adler_rows(ad, plane[1], stride[1], (w + 1) / 2, (h + 1) / 2);
    return adler_rows(ad, plane[2], stride[2], (w + 1) / 2, (h + 1) / 2);
}

/* ---- Annex B: split a stream into access units (7.4.1.2.3) ---- */

static size_t next_start(const uint8_t *d, size_t size, size_t pos) {
    while (pos + 3 <= size) {
        if (d[pos] == 0 && d[pos + 1] == 0 && d[pos + 2] == 1) return pos;
        pos++;
    }
    return size;
}

static size_t next_au(const uint8_t *d, size_t size, size_t pos) {
    int seen_vcl = 0;
    size_t p = pos;
    while (p < size) {
        size_t nal = p + 3;
        int type;
        if (nal >= size) return size;       /* a start code with nothing behind it */
        type = d[nal] & 31;
        if (seen_vcl) {
            if (type >= 6 && type <= 9) break;
            if ((type == 1 || type == 5) && nal + 1 < size && (d[nal + 1] & 0x80)) break;
        }
        if (type == 1 || type == 5) seen_vcl = 1;
        p = next_start(d, size, nal);
    }
    if (p >= size) return size;
    while (p > pos && d[p - 1] == 0) p--;
    return p;
}

typedef struct {
    int      n;
    uint32_t crc[MAX_FRAMES];
    int64_t  pts[MAX_FRAMES];
    int      w, h, full_range, matrix, corrupt, keyframes;
} result_t;

static void take_frames(nxh264_t *dec, result_t *r) {
    nxh264_frame_t f;
    while (nxh264_get_frame(dec, &f) == NXH264_OK) {
        if (r->n < MAX_FRAMES) {
            r->crc[r->n] = crc_planes(f.plane, f.stride, f.width, f.height);
            r->pts[r->n] = f.pts;
        }
        r->n++;
        r->w = f.width;
        r->h = f.height;
        r->full_range = f.full_range;
        r->matrix = f.matrix;
        r->corrupt += f.corrupt;
        r->keyframes += f.keyframe;
    }
}

/* Decode an Annex B buffer with the library alone. Returns the last
 * error that was not NXH264_OK (0 when all access units were fine). */
static int decode_es(const uint8_t *data, size_t size, result_t *r, const nxh264_config_t *cfg, char *reason, size_t rcap) {
    nxh264_t *dec = NULL;
    size_t pos;
    int64_t pts = 0;
    int err = 0;
    memset(r, 0, sizeof *r);
    if (reason && rcap) reason[0] = 0;
    if (nxh264_create(cfg, &dec) != NXH264_OK) return NXH264_ERR_NOMEM;
    pos = next_start(data, size, 0);
    while (pos < size) {
        size_t end = next_au(data, size, pos);
        int rc = nxh264_decode(dec, data + pos, end - pos, pts);
        pts += 1000;
        if (rc != NXH264_OK) {
            err = rc;
            if (rc == NXH264_ERR_UNSUPPORTED && reason && rcap) snprintf(reason, rcap, "%s", nxh264_unsupported_reason(dec));
        }
        take_frames(dec, r);
        if (end <= pos) break;              /* cannot happen; never loop on the spot */
        pos = next_start(data, size, end);
    }
    nxh264_flush(dec);
    take_frames(dec, r);
    nxh264_destroy(dec);
    return err;
}

/* ================================================================ library API */

static void test_api(void) {
    nxh264_t *d = NULL;
    nxh264_frame_t f;
    nxh264_config_t cfg;
    static const uint8_t junk[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9 };

    CHECK(nxh264_create(NULL, NULL) == NXH264_ERR_INVALID);
    memset(&cfg, 0, sizeof cfg);
    cfg.max_width = -1;
    CHECK(nxh264_create(&cfg, &d) == NXH264_ERR_INVALID && d == NULL);
    CHECK(nxh264_create(NULL, &d) == NXH264_OK && d != NULL);
    CHECK(nxh264_decode(NULL, junk, 4, 0) == NXH264_ERR_INVALID);
    CHECK(nxh264_decode(d, NULL, 4, 0) == NXH264_ERR_INVALID);
    CHECK(nxh264_decode(d, NULL, 0, 0) == NXH264_OK);
    CHECK(nxh264_decode(d, junk, sizeof junk, 0) == NXH264_OK);     /* no start code: nothing in it */
    CHECK(nxh264_get_frame(d, NULL) == NXH264_ERR_INVALID);
    CHECK(nxh264_get_frame(d, &f) == NXH264_ERR_AGAIN);
    CHECK(nxh264_frames_ready(d) == 0 && nxh264_frames_ready(NULL) == 0);
    CHECK(nxh264_set_avcc(d, NULL, 10) == NXH264_ERR_INVALID);
    CHECK(nxh264_set_avcc(d, junk, 3) == NXH264_ERR_DATA);
    CHECK(nxh264_set_avcc(d, junk, sizeof junk) != NXH264_OK);
    CHECK(nxh264_set_nal_length_size(d, 5) == NXH264_ERR_INVALID);
    CHECK(nxh264_set_nal_length_size(d, 0) == NXH264_OK);
    CHECK(nxh264_check_support(d) == NXH264_OK);
    CHECK(nxh264_flush(d) == NXH264_OK && nxh264_flush(NULL) == NXH264_ERR_INVALID);
    CHECK(strcmp(nxh264_unsupported_reason(d), "") == 0 && strcmp(nxh264_unsupported_reason(NULL), "") == 0);
    nxh264_reset(d);
    nxh264_reset(NULL);
    nxh264_destroy(d);
    nxh264_destroy(NULL);
    for (int e = 0; e >= -7; e--) CHECK(strlen(nxh264_strerror(e)) > 0);
    CHECK(nxvideo_has_h264() == 1);
}

/* ================================================================== streams */

static void check_stream(const char *base, int frames, int w, int h) {
    char name[64];
    size_t size;
    uint8_t *data;
    uint32_t crc[MAX_FRAMES];
    result_t r;
    int n, rc, same = 1, order = 1;

    snprintf(name, sizeof name, "%s.h264", base);
    data = read_file(name, &size);
    snprintf(name, sizeof name, "%s.crc", base);
    n = read_crcs(name, crc, MAX_FRAMES);
    CHECK(data != NULL && n == frames);
    if (!data) return;
    rc = decode_es(data, size, &r, NULL, NULL, 0);
    CHECK(rc == NXH264_OK);
    CHECK(r.n == frames && r.w == w && r.h == h && r.corrupt == 0);
    for (int i = 0; i < r.n && i < n; i++)
        if (r.crc[i] != crc[i]) { same = 0; printf("  %s: frame %d differs\n", base, i); }
    CHECK(same);
    /* display order: picture order follows the pts the caller passed in,
     * each pts exactly once */
    {
        int seen[MAX_FRAMES];
        memset(seen, 0, sizeof seen);
        for (int i = 0; i < r.n && i < MAX_FRAMES; i++) {
            int64_t k = r.pts[i] / 1000;
            if (k < 0 || k >= frames || seen[k]) order = 0;
            else seen[k] = 1;
        }
    }
    CHECK(order);
    free(data);
}

static void test_streams(void) {
    size_t size;
    uint8_t *data;
    result_t r;

    check_stream("h264_baseline", 12, 64, 48);
    check_stream("h264_main", 14, 64, 48);
    check_stream("h264_temporal", 14, 64, 48);
    check_stream("h264_high", 12, 82, 50);
    check_stream("h264_high_cqm", 10, 64, 48);
    check_stream("h264_fullrange", 6, 32, 32);
    check_stream("h264_pcm_cavlc", 2, 48, 32);
    check_stream("h264_pcm_cabac", 2, 48, 32);

    /* VUI: full range and BT.709 reach the caller; the default is limited / unspecified */
    data = read_file("h264_fullrange.h264", &size);
    if (data) {
        CHECK(decode_es(data, size, &r, NULL, NULL, 0) == NXH264_OK);
        CHECK(r.full_range == 1 && r.matrix == 1);
        free(data);
    }
    data = read_file("h264_baseline.h264", &size);
    if (data) {
        CHECK(decode_es(data, size, &r, NULL, NULL, 0) == NXH264_OK);
        CHECK(r.full_range == 0 && r.keyframes == 2);
        free(data);
    }
}

/* Two decoders fed in turn give the same pictures as one alone (no shared state). */
static void test_side_by_side(void) {
    size_t sa, sb;
    uint8_t *a = read_file("h264_main.h264", &sa), *b = read_file("h264_high.h264", &sb);
    result_t alone_a, alone_b, ra, rb;
    nxh264_t *da = NULL, *db = NULL;
    size_t pa, pb;
    int64_t ta = 0, tb = 0;
    CHECK(a && b);
    if (!a || !b) { free(a); free(b); return; }
    decode_es(a, sa, &alone_a, NULL, NULL, 0);
    decode_es(b, sb, &alone_b, NULL, NULL, 0);
    memset(&ra, 0, sizeof ra);
    memset(&rb, 0, sizeof rb);
    CHECK(nxh264_create(NULL, &da) == NXH264_OK && nxh264_create(NULL, &db) == NXH264_OK);
    pa = next_start(a, sa, 0);
    pb = next_start(b, sb, 0);
    while (pa < sa || pb < sb) {
        if (pa < sa) {
            size_t end = next_au(a, sa, pa);
            nxh264_decode(da, a + pa, end - pa, ta);
            ta += 1000;
            pa = next_start(a, sa, end);
        }
        if (pb < sb) {
            size_t end = next_au(b, sb, pb);
            nxh264_decode(db, b + pb, end - pb, tb);
            tb += 1000;
            pb = next_start(b, sb, end);
        }
        take_frames(da, &ra);
        take_frames(db, &rb);
    }
    nxh264_flush(da);
    nxh264_flush(db);
    take_frames(da, &ra);
    take_frames(db, &rb);
    CHECK(ra.n == alone_a.n && memcmp(ra.crc, alone_a.crc, sizeof ra.crc) == 0);
    CHECK(rb.n == alone_b.n && memcmp(rb.crc, alone_b.crc, sizeof rb.crc) == 0);
    nxh264_destroy(da);
    nxh264_destroy(db);
    free(a);
    free(b);
}

/* ============================================================== unsupported */

static void test_unsupported(void) {
    static const struct { const char *file, *word; } k[] = {
        { "h264_unsup_interlaced.h264", "interlaced" },
        { "h264_unsup_high10.h264", "bit depth" },
        { "h264_unsup_422.h264", "4:2:2" },
        { "h264_unsup_444.h264", "4:4:4" },
    };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++) {
        size_t size;
        uint8_t *data = read_file(k[i].file, &size);
        result_t r;
        char reason[128];
        CHECK(data != NULL);
        if (!data) continue;
        CHECK(decode_es(data, size, &r, NULL, reason, sizeof reason) == NXH264_ERR_UNSUPPORTED);
        CHECK(r.n == 0);
        CHECK(strstr(reason, k[i].word) != NULL);
        if (!strstr(reason, k[i].word)) printf("  %s: reason \"%s\"\n", k[i].file, reason);

        /* the engine: the first packet reports it, nothing comes out */
        {
            nxvideo_decoder_t dec = nxvideo_decoder_create(NXVIDEO_CODEC_H264, NULL);
            nxvideo_frame_info_t f;
            CHECK(dec != NULL);
            if (dec) {
                CHECK(nxvideo_decoder_send(dec, data, size, 0.0) == NXVIDEO_ERROR_UNSUPPORTED);
                CHECK(nxvideo_decoder_receive(dec, &f) == NXVIDEO_ERROR_AGAIN);
                nxvideo_decoder_destroy(dec);
            }
        }
        free(data);
    }

    /* limits: a decoder that allows 32x32 refuses a 64x48 stream; a tiny
     * picture memory budget is refused as well */
    {
        size_t size;
        uint8_t *data = read_file("h264_baseline.h264", &size);
        nxh264_config_t cfg;
        result_t r;
        if (data) {
            memset(&cfg, 0, sizeof cfg);
            cfg.max_width = 32;
            CHECK(decode_es(data, size, &r, &cfg, NULL, 0) == NXH264_ERR_LIMIT && r.n == 0);
            memset(&cfg, 0, sizeof cfg);
            cfg.max_pixels = 64 * 32;
            CHECK(decode_es(data, size, &r, &cfg, NULL, 0) == NXH264_ERR_LIMIT && r.n == 0);
            memset(&cfg, 0, sizeof cfg);
            cfg.max_dpb_bytes = 10000;
            CHECK(decode_es(data, size, &r, &cfg, NULL, 0) == NXH264_ERR_LIMIT && r.n == 0);
            free(data);
        }
    }
}

/* =================================================================== engine */

typedef struct {
    int      n;
    uint32_t crc[MAX_FRAMES];
    int64_t  pts[MAX_FRAMES], dur[MAX_FRAMES];
    int      key[MAX_FRAMES];
    int      w, h, errors;
} eresult_t;

static void engine_take(nxvideo_decoder_t dec, eresult_t *r, nxvideo_error_t *last) {
    nxvideo_frame_info_t f;
    nxvideo_error_t rc;
    while ((rc = nxvideo_decoder_receive(dec, &f)) == NXVIDEO_SUCCESS) {
        if (r->n < MAX_FRAMES) {
            const uint8_t *pl[3] = { f.data[0], f.data[1], f.data[2] };
            r->crc[r->n] = crc_planes(pl, f.linesize, f.width, f.height);
            r->pts[r->n] = f.pts_us;
            r->dur[r->n] = f.duration_us;
            r->key[r->n] = f.keyframe;
        }
        if (f.format != NXVIDEO_PIXEL_YUV420P) r->errors++;
        r->w = f.width;
        r->h = f.height;
        r->n++;
        nxvideo_frame_free(&f);
    }
    *last = rc;
}

static int cmp_i64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

/* demuxer -> decoder -> frames; from `seek_us` when it is >= 0. The packet
 * presentation times that were sent are returned sorted in ppts. */
static nxvideo_error_t decode_container(const uint8_t *data, size_t size, int64_t seek_us, eresult_t *r,
                                        int64_t *ppts, int *npkts, int64_t *seek_actual) {
    nxvideo_reader_t rd;
    nxvideo_demuxer_t dmx = NULL;
    nxvideo_decoder_t dec = NULL;
    nxvideo_packet_t pkt;
    nxvideo_error_t rc, last = NXVIDEO_SUCCESS;
    int vidx, guard = 0;

    memset(r, 0, sizeof *r);
    if (npkts) *npkts = 0;
    rc = nxvideo_reader_open_memory(&rd, data, size);
    if (rc != NXVIDEO_SUCCESS) return rc;
    rc = nxvideo_demuxer_open(&rd, &dmx);
    if (rc != NXVIDEO_SUCCESS) { nxvideo_reader_close(&rd); return rc; }
    vidx = nxvideo_demuxer_find_stream(dmx, NXVIDEO_MEDIA_VIDEO);
    if (vidx < 0) { nxvideo_demuxer_close(dmx); return NXVIDEO_ERROR_FORMAT; }
    rc = nxvideo_decoder_open(nxvideo_demuxer_stream(dmx, vidx), &dec);
    if (rc != NXVIDEO_SUCCESS) { nxvideo_demuxer_close(dmx); return rc; }
    if (seek_us >= 0) {
        /* decode a few packets first so that the flush has something to drop */
        nxvideo_packet_init(&pkt);
        for (int i = 0; i < 3; i++)
            if (nxvideo_demuxer_read_stream(dmx, vidx, &pkt) == NXVIDEO_SUCCESS) {
                eresult_t tmp;
                memset(&tmp, 0, sizeof tmp);
                nxvideo_decoder_send_packet(dec, &pkt);
                engine_take(dec, &tmp, &last);
            }
        nxvideo_packet_free(&pkt);
        rc = nxvideo_demuxer_seek(dmx, seek_us, seek_actual);
        nxvideo_decoder_flush(dec);
        if (rc != NXVIDEO_SUCCESS) { nxvideo_decoder_destroy(dec); nxvideo_demuxer_close(dmx); return rc; }
    }
    nxvideo_packet_init(&pkt);
    while (guard++ < 100000) {
        rc = nxvideo_demuxer_read_stream(dmx, vidx, &pkt);
        if (rc != NXVIDEO_SUCCESS) break;
        if (pkt.size == 0) continue;
        if (ppts && npkts && *npkts < MAX_FRAMES) ppts[(*npkts)++] = pkt.pts_us;
        rc = nxvideo_decoder_send_packet(dec, &pkt);
        if (rc != NXVIDEO_SUCCESS) r->errors++;
        engine_take(dec, r, &last);
        if (last != NXVIDEO_ERROR_AGAIN) r->errors++;
    }
    nxvideo_packet_free(&pkt);
    nxvideo_decoder_drain(dec);
    engine_take(dec, r, &last);
    if (last != NXVIDEO_ERROR_EOF) r->errors++;
    nxvideo_decoder_destroy(dec);
    nxvideo_demuxer_close(dmx);
    if (ppts && npkts) qsort(ppts, (size_t)*npkts, sizeof *ppts, cmp_i64);
    return rc == NXVIDEO_ERROR_EOF ? NXVIDEO_SUCCESS : rc;
}

static void check_container(const char *file, const char *crcfile, int frames, int w, int h, int64_t frame_us) {
    size_t size;
    uint8_t *data = read_file(file, &size);
    uint32_t crc[MAX_FRAMES];
    int64_t ppts[MAX_FRAMES];
    eresult_t r;
    int n = read_crcs(crcfile, crc, MAX_FRAMES), npkts = 0, same = 1, times = 1;

    CHECK(data != NULL && n == frames);
    if (!data) return;
    CHECK(decode_container(data, size, -1, &r, ppts, &npkts, NULL) == NXVIDEO_SUCCESS);
    CHECK(r.n == frames && npkts == frames && r.errors == 0 && r.w == w && r.h == h);
    for (int i = 0; i < r.n && i < n; i++)
        if (r.crc[i] != crc[i]) { same = 0; printf("  %s: frame %d differs\n", file, i); }
    CHECK(same);
    /* presentation times: strictly rising, one frame apart, and exactly
     * the times of the packets (which arrive in decode order) */
    for (int i = 0; i < r.n && i < npkts; i++) {
        if (r.pts[i] != ppts[i]) times = 0;
        if (i && r.pts[i] - r.pts[i - 1] != frame_us) times = 0;
        if (r.dur[i] != frame_us) times = 0;
    }
    if (!times) for (int i = 0; i < r.n; i++) printf("  %s: frame %d pts %lld dur %lld\n", file, i, (long long)r.pts[i], (long long)r.dur[i]);
    CHECK(times);
    CHECK(r.n > 0 && r.key[0] == 1);
    free(data);
}

static void test_engine(void) {
    const nxvideo_codec_desc_t *c = nxvideo_codec_find(NXVIDEO_CODEC_H264);
    CHECK(c != NULL && c->intra_only == 0 && c->type == NXVIDEO_MEDIA_VIDEO);

    check_container("mp4_h264.mp4", "mp4_h264.crc", 12, 64, 48, 100000);
    check_container("mp4_h264_bframes.mp4", "mp4_h264_bframes.crc", 12, 64, 48, 100000);
    check_container("mp4_frag.mp4", "mp4_frag.crc", 12, 64, 48, 100000);
    check_container("avi_h264.avi", "avi_h264.crc", 12, 64, 48, 40000);
    check_container("avi_h264_bframes.avi", "avi_h264_bframes.crc", 12, 64, 48, 100000);

    /* Annex B through nxvideo_decoder_create: a whole stream in one packet */
    {
        size_t size;
        uint8_t *data = read_file("h264_baseline.h264", &size);
        uint32_t crc[MAX_FRAMES];
        int n = read_crcs("h264_baseline.crc", crc, MAX_FRAMES);
        nxvideo_decoder_t dec = nxvideo_decoder_create(NXVIDEO_CODEC_H264, NULL);
        eresult_t r;
        nxvideo_error_t last;
        size_t pos;
        int64_t t = 0;
        memset(&r, 0, sizeof r);
        CHECK(dec != NULL && data != NULL);
        if (dec && data) {
            pos = next_start(data, size, 0);
            while (pos < size) {
                size_t end = next_au(data, size, pos);
                CHECK(nxvideo_decoder_send(dec, data + pos, end - pos, (double)t / 10.0) == NXVIDEO_SUCCESS);
                /* a second packet before the output is taken: refused, not lost */
                engine_take(dec, &r, &last);
                t++;
                pos = next_start(data, size, end);
            }
            CHECK(nxvideo_decoder_drain(dec) == NXVIDEO_SUCCESS);
            engine_take(dec, &r, &last);
            CHECK(last == NXVIDEO_ERROR_EOF);
            CHECK(nxvideo_decoder_send(dec, data, 4, 0.0) == NXVIDEO_ERROR_EOF);
            CHECK(r.n == n && n == 12);
            for (int i = 0; i < r.n && i < n; i++) CHECK(r.crc[i] == crc[i]);
            for (int i = 1; i < r.n; i++) CHECK(r.pts[i] == r.pts[i - 1] + 100000);
        }
        if (dec) nxvideo_decoder_destroy(dec);
        free(data);
    }

    /* output must be received before the next packet */
    {
        size_t size;
        uint8_t *data = read_file("h264_baseline.h264", &size);
        nxvideo_decoder_t dec = nxvideo_decoder_create(NXVIDEO_CODEC_H264, NULL);
        nxvideo_frame_info_t f;
        if (dec && data) {
            size_t a = next_start(data, size, 0), b = next_au(data, size, a);
            CHECK(nxvideo_decoder_send(dec, data + a, b - a, 0.0) == NXVIDEO_SUCCESS);
            CHECK(nxvideo_decoder_send(dec, data + a, b - a, 0.0) == NXVIDEO_ERROR_AGAIN);
            CHECK(nxvideo_decoder_receive(dec, &f) == NXVIDEO_SUCCESS);
            nxvideo_frame_free(&f);
            CHECK(nxvideo_decoder_receive(dec, &f) == NXVIDEO_ERROR_AGAIN);
            CHECK(nxvideo_decoder_flush(dec) == NXVIDEO_SUCCESS);
            CHECK(nxvideo_decoder_receive(dec, &f) == NXVIDEO_ERROR_AGAIN);
        }
        if (dec) nxvideo_decoder_destroy(dec);
        free(data);
    }
}

/* Seek, flush, decode on: the first picture is the keyframe at or before
 * the target, with the same contents as in a straight decode. */
static void check_seek(const char *file, int64_t target_us, int64_t expect_key_us) {
    size_t size;
    uint8_t *data = read_file(file, &size);
    eresult_t full, part;
    int64_t actual = -1;
    int first = -1, same = 1;
    CHECK(data != NULL);
    if (!data) return;
    CHECK(decode_container(data, size, -1, &full, NULL, NULL, NULL) == NXVIDEO_SUCCESS);
    CHECK(decode_container(data, size, target_us, &part, NULL, NULL, &actual) == NXVIDEO_SUCCESS);
    CHECK(actual == expect_key_us);
    CHECK(part.n > 0 && part.errors == 0 && part.pts[0] == expect_key_us && part.key[0] == 1);
    for (int i = 0; i < full.n; i++)
        if (full.pts[i] == expect_key_us) first = i;
    CHECK(first >= 0 && part.n == full.n - first);
    for (int i = 0; first >= 0 && i < part.n && first + i < full.n; i++)
        if (part.crc[i] != full.crc[first + i] || part.pts[i] != full.pts[first + i]) same = 0;
    CHECK(same);
    free(data);
}

static void test_seek(void) {
    check_seek("mp4_h264.mp4", 800000, 600000);         /* keyframes every 6 frames at 10 fps */
    check_seek("mp4_h264.mp4", 0, 0);
    check_seek("avi_h264.avi", 250000, 200000);         /* keyframes every 5 frames at 25 fps */
    check_seek("avi_h264_bframes.avi", 900000, 600000);
    check_seek("mp4_frag.mp4", 1000000, 800000);        /* a fragment every 4 frames */
}

/* The timed player: every picture is shown once, in order. */
typedef struct {
    int     n, ordered;
    int64_t last;
} shown_t;

static void on_frame(void *ud, const nxvideo_frame_info_t *f) {
    shown_t *s = (shown_t *)ud;
    if (s->n && f->pts_us <= s->last) s->ordered = 0;
    s->last = f->pts_us;
    s->n++;
}

static void test_player(void) {
    static const struct { const char *file; int frames; } k[] = {
        { DATA_DIR "mp4_h264.mp4", 12 }, { DATA_DIR "mp4_h264_bframes.mp4", 12 }, { DATA_DIR "avi_h264_bframes.avi", 12 },
    };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++) {
        nxvideo_player_t p = nxvideo_player_create(NULL);
        shown_t s = { 0, 1, 0 };
        nxvideo_media_info_t info;
        uint64_t now = 1000;
        CHECK(p != NULL);
        if (!p) continue;
        nxvideo_player_on_frame(p, on_frame, &s);
        CHECK(nxvideo_player_open(p, k[i].file) == NXVIDEO_SUCCESS);
        CHECK(nxvideo_player_info(p, &info) == NXVIDEO_SUCCESS);
        CHECK(nxvideo_player_play(p) == NXVIDEO_SUCCESS);
        for (int step = 0; step < 400 && nxvideo_player_state(p) == NXVIDEO_STATE_PLAYING; step++) {
            CHECK(nxvideo_player_update(p, now) == NXVIDEO_SUCCESS);
            now += 10;
        }
        CHECK(s.n == k[i].frames && s.ordered);
        if (s.n != k[i].frames) printf("  %s: %d pictures shown\n", k[i].file, s.n);
        /* seek back into the middle while stopped at the end: a picture appears */
        CHECK(nxvideo_player_seek(p, 0.45) == NXVIDEO_SUCCESS);
        CHECK(nxvideo_player_update(p, now) == NXVIDEO_SUCCESS);
        {
            nxvideo_frame_info_t f;
            CHECK(nxvideo_player_current_frame(p, &f) == NXVIDEO_SUCCESS);
            CHECK(f.pts_us <= 450000 && f.pts_us + 100000 > 450000);
            nxvideo_frame_free(&f);
        }
        nxvideo_player_destroy(p);
    }
}

/* =========================================================== hostile input */

/* A damaged stream may fail or give damaged pictures, but the frame count
 * and sizes must stay sane. */
static void hostile_decode(const uint8_t *data, size_t size, int max_frames) {
    result_t r;
    int rc = decode_es(data, size, &r, NULL, NULL, 0);
    g_checks++;
    if (!(rc <= 0 && rc >= -6 && r.n <= max_frames)) {
        g_failed++;
        printf("  FAIL hostile: rc %d frames %d\n", rc, r.n);
    }
}

static void test_hostile(void) {
    static const char *const files[] = { "h264_baseline.h264", "h264_main.h264", "h264_temporal.h264", "h264_high.h264",
                                         "h264_high_cqm.h264", "h264_pcm_cabac.h264", "h264_unsup_interlaced.h264" };
    size_t size;
    uint8_t *data, *copy;

    /* every truncation of two small streams (CAVLC and CABAC) */
    for (int f = 0; f < 2; f++) {
        data = read_file(f ? "h264_high.h264" : "h264_baseline.h264", &size);
        CHECK(data != NULL);
        if (!data) continue;
        for (size_t cut = 0; cut < size; cut++) {
            /* an exact-size copy, so that a read past the end is caught */
            copy = (uint8_t *)malloc(cut ? cut : 1);
            if (!copy) break;
            memcpy(copy, data, cut);
            hostile_decode(copy, cut, 14);
            free(copy);
        }
        free(data);
    }

    /* random bit flips: 1 to 4 flipped bits per mutant, 600 mutants per stream */
    for (size_t f = 0; f < sizeof files / sizeof files[0]; f++) {
        data = read_file(files[f], &size);
        CHECK(data != NULL);
        if (!data) continue;
        copy = (uint8_t *)malloc(size);
        for (int m = 0; copy && m < 600; m++) {
            int flips = 1 + (int)(rnd() % 4);
            memcpy(copy, data, size);
            for (int i = 0; i < flips; i++) copy[rnd() % size] ^= (uint8_t)(1u << (rnd() % 8));
            hostile_decode(copy, size, 16);
        }
        /* bursts: a run of random bytes somewhere in the stream */
        for (int m = 0; copy && m < 150; m++) {
            size_t at = rnd() % size, len = 1 + rnd() % 24;
            memcpy(copy, data, size);
            for (size_t i = at; i < size && i < at + len; i++) copy[i] = (uint8_t)rnd();
            hostile_decode(copy, size, 16);
        }
        free(copy);
        free(data);
    }

    /* pure noise, and noise behind start codes */
    for (int m = 0; m < 300; m++) {
        uint8_t buf[512];
        size_t n = 1 + rnd() % sizeof buf;
        for (size_t i = 0; i < n; i++) buf[i] = (uint8_t)rnd();
        if (m & 1) {
            static const uint8_t nal[] = { 0x67, 0x68, 0x65, 0x41, 0x01, 0x06 };
            for (size_t i = 0; i + 5 < n; i += 40) {
                buf[i] = buf[i + 1] = 0;
                buf[i + 2] = 1;
                buf[i + 3] = nal[rnd() % sizeof nal];
            }
        }
        hostile_decode(buf, n, 16);
    }

    /* damaged containers through the engine (avcC, sample sizes, packets) */
    {
        static const char *const cont[] = { "mp4_h264_bframes.mp4", "avi_h264_bframes.avi", "mp4_frag.mp4" };
        for (size_t f = 0; f < sizeof cont / sizeof cont[0]; f++) {
            data = read_file(cont[f], &size);
            CHECK(data != NULL);
            if (!data) continue;
            copy = (uint8_t *)malloc(size);
            for (int m = 0; copy && m < 400; m++) {
                eresult_t r;
                int flips = 1 + (int)(rnd() % 6);
                memcpy(copy, data, size);
                for (int i = 0; i < flips; i++) copy[rnd() % size] ^= (uint8_t)(1u << (rnd() % 8));
                decode_container(copy, size, (m & 3) == 3 ? 300000 : -1, &r, NULL, NULL, NULL);
                g_checks++;
                if (r.n > 40) { g_failed++; printf("  FAIL hostile container: %d frames\n", r.n); }
            }
            for (size_t cut = 0; copy && cut < size; cut += 37) {
                eresult_t r;
                decode_container(data, cut, -1, &r, NULL, NULL, NULL);
            }
            free(copy);
            free(data);
        }
    }

    /* a damaged picture is concealed, reported, and decoding carries on */
    data = read_file("h264_baseline.h264", &size);
    if (data) {
        result_t r;
        int rc;
        /* wipe the second half of the fifth access unit's first slice */
        size_t pos = next_start(data, size, 0);
        for (int i = 0; i < 4; i++) pos = next_start(data, size, next_au(data, size, pos));
        {
            size_t end = next_au(data, size, pos), nal2 = next_start(data, size, pos + 3);
            if (nal2 > end) nal2 = end;
            for (size_t i = pos + (nal2 - pos) / 2; i < nal2; i++) data[i] = 0x55;
        }
        rc = decode_es(data, size, &r, NULL, NULL, 0);
        CHECK(rc == NXH264_ERR_DATA || rc == NXH264_OK);
        CHECK(r.n == 12 && r.corrupt >= 1);
        free(data);
    }
}

int main(void) {
    printf("[nxvideo_h264_test] H.264 decoder: streams, engine, seek, refused streams, hostile input\n");
    test_api();
    test_streams();
    test_side_by_side();
    test_unsupported();
    test_engine();
    test_seek();
    test_player();
    test_hostile();
    printf("nxvideo_h264_test: %d checks, %d failed -> %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    printf("RESULT: %s\n", g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
