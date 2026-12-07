/*
 * Host test for NXVideo frame buffers, the codec registry / decoder API and
 * the MJPEG, raw video and PCM decoders.
 *
 *   - frames and pools: layout, alignment, reference counting, pool limits
 *     and reuse, pool destroyed while frames are still out
 *   - decoder state machine: AGAIN / EOF / flush / drain, wrong media type
 *   - JPEG: fixtures from tests/host/data/nxvideo/make_codec_fixtures.sh,
 *     every plane compared with ffmpeg's decode (PSNR >= 40 dB)
 *   - raw video and PCM: packets built here, compared exactly
 *   - hostile JPEGs: truncation, byte flips, bad SOF, bad Huffman tables
 *
 * Run from the repository root (fixtures are read by relative path).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <math.h>
#include "nxv_internal.h"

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

static uint32_t g_rng = 0x12345678u;
static uint32_t rnd(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

/* ===================================================================== frames */

static void touch_frame(const nxvideo_frame_info_t *f) {
    /* Write every byte of every padded plane: ASan catches a short buffer. */
    int planes = (f->format == NXVIDEO_PIXEL_YUV420P || f->format == NXVIDEO_PIXEL_YUV422P ||
                  f->format == NXVIDEO_PIXEL_YUV444P) ? 3 : 1;
    int ph = (f->height + 15) & ~15;
    for (int i = 0; i < planes; i++) {
        int rows = (i > 0 && f->format == NXVIDEO_PIXEL_YUV420P) ? ph / 2 : ph;
        memset(f->data[i], 0xA5, (size_t)f->linesize[i] * (size_t)rows);
    }
}

static void test_frames(void) {
    static const struct { nxvideo_pixel_format_t fmt; int bpp; int planes; int cdiv; } fmts[] = {
        { NXVIDEO_PIXEL_YUV420P, 1, 3, 2 }, { NXVIDEO_PIXEL_YUV422P, 1, 3, 2 },
        { NXVIDEO_PIXEL_YUV444P, 1, 3, 1 }, { NXVIDEO_PIXEL_GRAY8, 1, 1, 1 },
        { NXVIDEO_PIXEL_RGB24, 3, 1, 1 }, { NXVIDEO_PIXEL_BGR24, 3, 1, 1 },
        { NXVIDEO_PIXEL_RGBA32, 4, 1, 1 }, { NXVIDEO_PIXEL_BGRA32, 4, 1, 1 },
    };
    nxvideo_frame_info_t a, b;

    for (unsigned i = 0; i < sizeof fmts / sizeof fmts[0]; i++) {
        CHECK(nxvideo_frame_alloc(&a, fmts[i].fmt, 37, 23) == NXVIDEO_SUCCESS);
        CHECK(a.buf != NULL && a.width == 37 && a.height == 23 && a.format == fmts[i].fmt);
        for (int p = 0; p < fmts[i].planes; p++) {
            int w = p ? 48 / fmts[i].cdiv : 48 * fmts[i].bpp;
            CHECK(((uintptr_t)a.data[p] & 31) == 0);
            CHECK(a.linesize[p] % 32 == 0 && a.linesize[p] >= w);
        }
        for (int p = fmts[i].planes; p < 4; p++) CHECK(a.data[p] == NULL);
        touch_frame(&a);
        nxvideo_frame_free(&a);
        CHECK(a.buf == NULL && a.data[0] == NULL);
    }
    CHECK(nxvideo_frame_alloc(&a, NXVIDEO_PIXEL_NV12, 16, 16) == NXVIDEO_ERROR_UNSUPPORTED);
    CHECK(nxvideo_frame_alloc(&a, NXVIDEO_PIXEL_P010, 16, 16) == NXVIDEO_ERROR_UNSUPPORTED);
    CHECK(nxvideo_frame_alloc(&a, (nxvideo_pixel_format_t)77, 16, 16) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_frame_alloc(&a, NXVIDEO_PIXEL_GRAY8, 0, 16) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_frame_alloc(&a, NXVIDEO_PIXEL_GRAY8, 16, -1) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_frame_alloc(&a, NXVIDEO_PIXEL_GRAY8, NXVIDEO_MAX_WIDTH + 1, 16) == NXVIDEO_ERROR_LIMIT);
    CHECK(nxvideo_frame_alloc(&a, NXVIDEO_PIXEL_GRAY8, 8192, 8192) == NXVIDEO_ERROR_LIMIT);
    CHECK(nxvideo_frame_alloc(NULL, NXVIDEO_PIXEL_GRAY8, 16, 16) == NXVIDEO_ERROR_INVALID);
    /* the largest legal picture, the widest packed format */
    CHECK(nxvideo_frame_alloc(&a, NXVIDEO_PIXEL_BGRA32, 4096, 4096) == NXVIDEO_SUCCESS);
    nxvideo_frame_free(&a);

    /* references: the buffer lives until the last one goes */
    CHECK(nxvideo_frame_alloc(&a, NXVIDEO_PIXEL_YUV420P, 16, 16) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_frame_ref(&b, &a) == NXVIDEO_SUCCESS);
    CHECK(b.buf == a.buf && b.data[0] == a.data[0]);
    nxvideo_frame_free(&a);
    touch_frame(&b);
    nxvideo_frame_free(&b);
    nxvideo_frame_free(&b);         /* cleared: harmless */
    nxvideo_frame_free(NULL);

    /* a borrowed frame cannot be referenced and is never freed */
    {
        uint8_t mine[256];
        nxvideo_frame_info_t borrowed;
        memset(&borrowed, 0, sizeof borrowed);
        borrowed.data[0] = mine;
        borrowed.linesize[0] = 16;
        borrowed.width = borrowed.height = 16;
        borrowed.format = NXVIDEO_PIXEL_GRAY8;
        CHECK(nxvideo_frame_ref(&b, &borrowed) == NXVIDEO_ERROR_INVALID);
        nxvideo_frame_free(&borrowed);
        CHECK(borrowed.data[0] == NULL);
    }
    CHECK(nxvideo_frame_ref(NULL, &a) == NXVIDEO_ERROR_INVALID);
}

static void test_pools(void) {
    nxvideo_frame_pool_t pool;
    nxvideo_frame_info_t f[4], g;
    uint8_t *first;

    CHECK(nxvideo_frame_pool_create(0) == NULL);
    CHECK(nxvideo_frame_pool_create(65) == NULL);
    pool = nxvideo_frame_pool_create(2);
    CHECK(pool != NULL);
    if (!pool) return;
    CHECK(nxvideo_frame_pool_get(pool, NXVIDEO_PIXEL_YUV420P, 64, 48, &f[0]) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_frame_pool_get(pool, NXVIDEO_PIXEL_YUV420P, 64, 48, &f[1]) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_frame_pool_get(pool, NXVIDEO_PIXEL_YUV420P, 64, 48, &f[2]) == NXVIDEO_ERROR_LIMIT);
    CHECK(nxvideo_frame_pool_get(pool, NXVIDEO_PIXEL_NV12, 64, 48, &f[2]) == NXVIDEO_ERROR_UNSUPPORTED);
    CHECK(nxvideo_frame_pool_get(NULL, NXVIDEO_PIXEL_GRAY8, 64, 48, &f[2]) == NXVIDEO_ERROR_INVALID);
    touch_frame(&f[0]);
    touch_frame(&f[1]);

    /* a reference keeps the buffer out of the pool */
    CHECK(nxvideo_frame_ref(&g, &f[0]) == NXVIDEO_SUCCESS);
    first = f[0].data[0];
    nxvideo_frame_free(&f[0]);
    CHECK(nxvideo_frame_pool_get(pool, NXVIDEO_PIXEL_YUV420P, 64, 48, &f[0]) == NXVIDEO_ERROR_LIMIT);
    nxvideo_frame_free(&g);
    /* now it is back and is reused for the same size */
    CHECK(nxvideo_frame_pool_get(pool, NXVIDEO_PIXEL_YUV420P, 64, 48, &f[0]) == NXVIDEO_SUCCESS);
    CHECK(f[0].data[0] == first);
    nxvideo_frame_free(&f[0]);
    /* a bigger request does not get the small buffer */
    CHECK(nxvideo_frame_pool_get(pool, NXVIDEO_PIXEL_BGRA32, 640, 480, &f[0]) == NXVIDEO_SUCCESS);
    touch_frame(&f[0]);
    nxvideo_frame_free(&f[0]);
    /* same format, different size within the buffer: reused, layout recomputed */
    CHECK(nxvideo_frame_pool_get(pool, NXVIDEO_PIXEL_BGRA32, 600, 470, &f[0]) == NXVIDEO_SUCCESS);
    CHECK(f[0].width == 600 && f[0].linesize[0] >= 608 * 4);
    touch_frame(&f[0]);

    /* destroy with two frames out: both stay valid, the last one frees it all
     * (LeakSanitizer reports it otherwise) */
    nxvideo_frame_pool_destroy(pool);
    touch_frame(&f[0]);
    touch_frame(&f[1]);
    CHECK(nxvideo_frame_ref(&g, &f[1]) == NXVIDEO_SUCCESS);
    nxvideo_frame_free(&f[1]);
    nxvideo_frame_free(&f[0]);
    touch_frame(&g);
    nxvideo_frame_free(&g);

    /* destroy of an idle pool, and of NULL */
    pool = nxvideo_frame_pool_create(64);
    CHECK(pool != NULL);
    for (int i = 0; i < 3; i++) CHECK(nxvideo_frame_pool_get(pool, NXVIDEO_PIXEL_GRAY8, 16 + i * 16, 16, &f[i]) == NXVIDEO_SUCCESS);
    for (int i = 0; i < 3; i++) nxvideo_frame_free(&f[i]);
    nxvideo_frame_pool_destroy(pool);
    nxvideo_frame_pool_destroy(NULL);
}

/* =================================================================== registry */

static void test_registry(void) {
    int n = nxvideo_codec_count();
#ifdef NXVIDEO_HAVE_H264
    CHECK(n == 4);
#else
    CHECK(n == 3);
#endif
    for (int i = 0; i < n; i++) {
        const nxvideo_codec_desc_t *d = nxvideo_codec_at(i);
        CHECK(d != NULL && d->name != NULL && d->open && d->close && d->send && d->drain && d->flush);
        if (d) CHECK(nxvideo_codec_find(d->id) == d);
        if (d) CHECK(d->type == NXVIDEO_MEDIA_VIDEO ? (d->receive_video && !d->receive_audio)
                                                    : (d->receive_audio && !d->receive_video));
    }
    CHECK(nxvideo_codec_at(-1) == NULL);
    CHECK(nxvideo_codec_at(n) == NULL);
    CHECK(nxvideo_codec_find(NXVIDEO_CODEC_MJPEG) == &nxv_codec_mjpeg);
    CHECK(nxvideo_codec_find(NXVIDEO_CODEC_RAWVIDEO) == &nxv_codec_rawvideo);
    CHECK(nxvideo_codec_find(NXVIDEO_CODEC_PCM) == &nxv_codec_pcm);
    CHECK(nxvideo_codec_find(NXVIDEO_CODEC_H265) == NULL);
    CHECK(nxvideo_codec_find(NXVIDEO_CODEC_UNKNOWN) == NULL);
    CHECK(nxv_codec_mjpeg.intra_only == 1 && nxv_codec_pcm.intra_only == 1);
    CHECK(nxv_codec_pcm.type == NXVIDEO_MEDIA_AUDIO);
}

/* ======================================================================= JPEG */

static double psnr(const uint8_t *a, int astride, const uint8_t *b, int w, int h) {
    double se = 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            double d = (double)a[(size_t)y * (size_t)astride + (size_t)x] - (double)b[(size_t)y * (size_t)w + (size_t)x];
            se += d * d;
        }
    if (se == 0) return 99.0;
    return 10.0 * log10(255.0 * 255.0 / (se / ((double)w * h)));
}

/* Decode one picture with a fresh decoder. */
static nxvideo_error_t decode_jpeg(const uint8_t *data, size_t size, nxvideo_frame_info_t *out) {
    nxvideo_decoder_t d = nxvideo_decoder_create(NXVIDEO_CODEC_MJPEG, NULL);
    nxvideo_packet_t pkt;
    nxvideo_error_t rc;
    memset(out, 0, sizeof *out);
    if (!d) return NXVIDEO_ERROR_NO_MEMORY;
    memset(&pkt, 0, sizeof pkt);
    pkt.data = (uint8_t *)(uintptr_t)data;
    pkt.size = size;
    pkt.pts_us = 40000;
    pkt.duration_us = 40000;
    rc = nxvideo_decoder_send_packet(d, &pkt);
    if (rc == NXVIDEO_SUCCESS) rc = nxvideo_decoder_receive(d, out);
    nxvideo_decoder_destroy(d);     /* the frame outlives the decoder and its pool */
    return rc;
}

static void check_jpeg(const char *base, nxvideo_pixel_format_t fmt, int w, int h) {
    char name[64];
    size_t jsize, rsize;
    uint8_t *jpg, *ref;
    nxvideo_frame_info_t f;
    int cw = w, ch = h, planes = 3;

    snprintf(name, sizeof name, "%s.jpg", base);
    jpg = read_file(name, &jsize);
    snprintf(name, sizeof name, "%s.ref", base);
    ref = read_file(name, &rsize);
    CHECK(jpg && ref);
    if (!jpg || !ref) { free(jpg); free(ref); return; }
    if (fmt == NXVIDEO_PIXEL_YUV420P) { cw = (w + 1) / 2; ch = (h + 1) / 2; }
    if (fmt == NXVIDEO_PIXEL_YUV422P) cw = (w + 1) / 2;
    if (fmt == NXVIDEO_PIXEL_GRAY8) planes = 1;
    CHECK(rsize == (size_t)w * h + (planes == 3 ? 2 * (size_t)cw * ch : 0));

    CHECK(decode_jpeg(jpg, jsize, &f) == NXVIDEO_SUCCESS);
    CHECK(f.format == fmt && f.width == w && f.height == h);
    CHECK(f.full_range == 1 && f.matrix == NXVIDEO_MATRIX_BT601 && f.keyframe == 1);
    CHECK(f.pts_us == 40000 && f.duration_us == 40000);
    if (f.buf && f.format == fmt && f.width == w && f.height == h &&
        rsize == (size_t)w * h + (planes == 3 ? 2 * (size_t)cw * ch : 0)) {
        double py = psnr(f.data[0], f.linesize[0], ref, w, h);
        printf("  %-16s Y %.1f dB", base, py);
        CHECK(py >= 40.0);
        if (planes == 3) {
            double pu = psnr(f.data[1], f.linesize[1], ref + (size_t)w * h, cw, ch);
            double pv = psnr(f.data[2], f.linesize[2], ref + (size_t)w * h + (size_t)cw * ch, cw, ch);
            printf("  U %.1f dB  V %.1f dB", pu, pv);
            CHECK(pu >= 40.0 && pv >= 40.0);
        }
        printf("\n");
    }
    nxvideo_frame_free(&f);
    free(jpg);
    free(ref);
}

static void test_jpeg_fixtures(void) {
    size_t size;
    uint8_t *p;
    nxvideo_frame_info_t f;
    check_jpeg("codec_420", NXVIDEO_PIXEL_YUV420P, 64, 48);
    check_jpeg("codec_422", NXVIDEO_PIXEL_YUV422P, 64, 48);
    check_jpeg("codec_444", NXVIDEO_PIXEL_YUV444P, 64, 48);
    check_jpeg("codec_odd", NXVIDEO_PIXEL_YUV420P, 37, 23);
    check_jpeg("codec_gray", NXVIDEO_PIXEL_GRAY8, 40, 30);
    check_jpeg("codec_rst", NXVIDEO_PIXEL_YUV420P, 64, 48);
    check_jpeg("codec_nodht", NXVIDEO_PIXEL_YUV420P, 64, 48);
    check_jpeg("codec_ff422", NXVIDEO_PIXEL_YUV422P, 48, 40);
    check_jpeg("codec_ff444", NXVIDEO_PIXEL_YUV444P, 48, 40);

    /* AVI1 interlaced Motion JPEG carries two pictures in one packet: the
     * first one (here the grayscale picture) is decoded and returned */
    {
        size_t s1, s2;
        uint8_t *a = read_file("codec_gray.jpg", &s1), *b = read_file("codec_420.jpg", &s2), *both;
        CHECK(a && b);
        both = (a && b) ? (uint8_t *)malloc(s1 + s2) : NULL;
        if (both) {
            memcpy(both, a, s1);
            memcpy(both + s1, b, s2);
            CHECK(decode_jpeg(both, s1 + s2, &f) == NXVIDEO_SUCCESS);
            CHECK(f.format == NXVIDEO_PIXEL_GRAY8 && f.width == 40 && f.height == 30);
            nxvideo_frame_free(&f);
            free(both);
        }
        free(a);
        free(b);
    }

    p = read_file("codec_progressive.jpg", &size);
    CHECK(p != NULL);
    if (p) {
        CHECK(decode_jpeg(p, size, &f) == NXVIDEO_ERROR_UNSUPPORTED);
        CHECK(f.buf == NULL);
        free(p);
    }
}

/* Offset of the first marker m (the 0xFF byte) before the scan data, or 0. */
static size_t find_marker(const uint8_t *p, size_t size, int m) {
    size_t i = 2;
    while (i + 4 <= size && p[i] == 0xFF) {
        if (p[i + 1] == m) return i;
        if (p[i + 1] == 0xDA) break;
        i += 2 + nxv_rb16(p + i + 2);
    }
    return 0;
}

static void expect_patched(const uint8_t *orig, size_t size, size_t off, const uint8_t *bytes, size_t n,
                           nxvideo_error_t want) {
    uint8_t *p = (uint8_t *)malloc(size);
    nxvideo_frame_info_t f;
    nxvideo_error_t rc;
    if (!p) { CHECK(0); return; }
    memcpy(p, orig, size);
    memcpy(p + off, bytes, n);
    rc = decode_jpeg(p, size, &f);
    if (rc != want) printf("  patch at %zu: got %d want %d\n", off, (int)rc, (int)want);
    CHECK(rc == want);
    nxvideo_frame_free(&f);
    free(p);
}

static void test_jpeg_hostile(void) {
    static const char *const files[] = { "codec_420.jpg", "codec_rst.jpg", "codec_gray.jpg", "codec_444.jpg",
                                         "codec_nodht.jpg", "codec_odd.jpg", "codec_ff422.jpg" };
    size_t size;
    uint8_t *p = read_file("codec_420.jpg", &size);
    int bad_rc = 0, decoded = 0, failed = 0;
    size_t sof, dht;

    CHECK(p != NULL);
    if (!p) return;

    /* bad frame headers (SOF0: FF C0 len(2) P Y(2) X(2) Nf, then comps) */
    sof = find_marker(p, size, 0xC0);
    CHECK(sof != 0);
    if (sof) {
        static const uint8_t huge[4] = { 0xFF, 0xFF, 0xFF, 0xFF }, zero_w[2] = { 0, 0 };
        static const uint8_t mid[4] = { 0x10, 0x00, 0x10, 0x01 };     /* 4096 x 4097 */
        static const uint8_t p12 = 12, nf4 = 4, y411 = 0x41, y21 = 0x12, ybad = 0x05;
        expect_patched(p, size, sof + 5, huge, 4, NXVIDEO_ERROR_LIMIT);
        expect_patched(p, size, sof + 5, mid, 4, NXVIDEO_ERROR_LIMIT);
        expect_patched(p, size, sof + 7, zero_w, 2, NXVIDEO_ERROR_DECODE);
        expect_patched(p, size, sof + 5, zero_w, 2, NXVIDEO_ERROR_UNSUPPORTED);    /* DNL height */
        expect_patched(p, size, sof + 4, &p12, 1, NXVIDEO_ERROR_UNSUPPORTED);
        expect_patched(p, size, sof + 9, &nf4, 1, NXVIDEO_ERROR_UNSUPPORTED);
        expect_patched(p, size, sof + 11, &y411, 1, NXVIDEO_ERROR_UNSUPPORTED);    /* 4:1:1 */
        expect_patched(p, size, sof + 11, &y21, 1, NXVIDEO_ERROR_UNSUPPORTED);     /* 4:4:0 */
        expect_patched(p, size, sof + 11, &ybad, 1, NXVIDEO_ERROR_DECODE);         /* h = 0 */
        {
            uint8_t sof1 = 0xC1, sof2 = 0xC2, sof3 = 0xC3, sof9 = 0xC9;
            nxvideo_frame_info_t f;
            expect_patched(p, size, sof + 1, &sof2, 1, NXVIDEO_ERROR_UNSUPPORTED);
            expect_patched(p, size, sof + 1, &sof3, 1, NXVIDEO_ERROR_UNSUPPORTED);
            expect_patched(p, size, sof + 1, &sof9, 1, NXVIDEO_ERROR_UNSUPPORTED);
            /* SOF1 (extended sequential) decodes the same */
            p[sof + 1] = sof1;
            CHECK(decode_jpeg(p, size, &f) == NXVIDEO_SUCCESS);
            nxvideo_frame_free(&f);
            p[sof + 1] = 0xC0;
        }
    }
    /* bad Huffman tables: DHT = FF C4 len(2) TcTh counts[16] values */
    dht = find_marker(p, size, 0xC4);
    CHECK(dht != 0);
    if (dht) {
        /* the first table is the Annex K DC luminance table: 12 codes */
        static const uint8_t over[16] = { 3, 1, 2, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0 };
        static const uint8_t full16[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 12 };
        static const uint8_t many[16] = { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 };
        static const uint8_t tc2 = 0x20, th4 = 0x04;
        CHECK(p[dht + 4] == 0x00);
        expect_patched(p, size, dht + 5, over, 16, NXVIDEO_ERROR_DECODE);
        expect_patched(p, size, dht + 5, many, 16, NXVIDEO_ERROR_DECODE);
        expect_patched(p, size, dht + 4, &tc2, 1, NXVIDEO_ERROR_DECODE);
        expect_patched(p, size, dht + 4, &th4, 1, NXVIDEO_ERROR_DECODE);
        /* legal but unhelpful: all codes 16 bits long -> damaged scan */
        expect_patched(p, size, dht + 5, full16, 16, NXVIDEO_ERROR_DECODE);
    }
    /* scan header pointing at a missing component / table */
    {
        size_t sos = 0;
        for (size_t i = 2; i + 1 < size; i++) if (p[i] == 0xFF && p[i + 1] == 0xDA) { sos = i; break; }
        CHECK(sos != 0);
        if (sos) {
            static const uint8_t bad_id = 9, bad_tab = 0x44, bad_tab2 = 0x22, ss = 1, ns0 = 0;
            expect_patched(p, size, sos + 5, &bad_id, 1, NXVIDEO_ERROR_DECODE);
            expect_patched(p, size, sos + 6, &bad_tab, 1, NXVIDEO_ERROR_DECODE);
            expect_patched(p, size, sos + 6, &bad_tab2, 1, NXVIDEO_ERROR_DECODE);  /* table 2 never defined */
            expect_patched(p, size, sos + 4, &ns0, 1, NXVIDEO_ERROR_DECODE);
            expect_patched(p, size, sos + 11, &ss, 1, NXVIDEO_ERROR_DECODE);
        }
    }
    free(p);

    /* truncation and byte flips: an error or a picture, never a crash */
    for (unsigned fi = 0; fi < sizeof files / sizeof files[0]; fi++) {
        uint8_t *q;
        p = read_file(files[fi], &size);
        CHECK(p != NULL);
        if (!p) continue;
        q = (uint8_t *)malloc(size);
        if (!q) { free(p); CHECK(0); continue; }
        for (size_t n = 0; n < size; n += (n < 2048 ? 1 : 13)) {
            nxvideo_frame_info_t f;
            uint8_t *cut = (uint8_t *)malloc(n ? n : 1);        /* exact size: ASan sees overreads */
            nxvideo_error_t rc;
            if (!cut) continue;
            memcpy(cut, p, n);
            rc = decode_jpeg(cut, n, &f);
            if (rc == NXVIDEO_SUCCESS) { decoded++; touch_frame(&f); }
            else if (rc < 0 && rc >= NXVIDEO_ERROR_STATE && rc != NXVIDEO_ERROR_AGAIN) failed++;
            else bad_rc++;
            nxvideo_frame_free(&f);
            free(cut);
        }
        for (int it = 0; it < 1500; it++) {
            nxvideo_frame_info_t f;
            nxvideo_error_t rc;
            int flips = 1 + (int)(rnd() % 4);
            memcpy(q, p, size);
            for (int k = 0; k < flips; k++) q[rnd() % size] ^= (uint8_t)(1u + rnd() % 255u);
            rc = decode_jpeg(q, size, &f);
            if (rc == NXVIDEO_SUCCESS) { decoded++; touch_frame(&f); }
            else if (rc < 0 && rc >= NXVIDEO_ERROR_STATE && rc != NXVIDEO_ERROR_AGAIN) failed++;
            else bad_rc++;
            nxvideo_frame_free(&f);
        }
        free(q);
        free(p);
    }
    printf("  hostile JPEGs: %d decoded, %d refused, %d odd return codes\n", decoded, failed, bad_rc);
    CHECK(bad_rc == 0);
    CHECK(failed > 0);
}

/* ============================================================ decoder states */

static void test_decoder_api(void) {
    size_t size;
    uint8_t *jpg = read_file("codec_gray.jpg", &size);
    nxvideo_decoder_t d;
    nxvideo_frame_info_t f, f2;
    nxvideo_audio_frame_t af;
    nxvideo_stream_t st;

    CHECK(nxvideo_decoder_create(NXVIDEO_CODEC_RAWVIDEO, NULL) == NULL);
    CHECK(nxvideo_decoder_create(NXVIDEO_CODEC_PCM, NULL) == NULL);
    CHECK(nxvideo_decoder_create(NXVIDEO_CODEC_H265, NULL) == NULL);
    CHECK(nxvideo_decoder_receive(NULL, &f) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_decoder_send(NULL, NULL, 0, 0) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_decoder_flush(NULL) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_decoder_codec(NULL) == NULL);
    nxvideo_decoder_destroy(NULL);

    memset(&st, 0, sizeof st);
    st.type = NXVIDEO_MEDIA_VIDEO;
    st.codec = NXVIDEO_CODEC_H265;
    CHECK(nxvideo_decoder_open(&st, &d) == NXVIDEO_ERROR_UNSUPPORTED && d == NULL);
    st.codec = NXVIDEO_CODEC_MJPEG;
    st.type = NXVIDEO_MEDIA_AUDIO;
    CHECK(nxvideo_decoder_open(&st, &d) == NXVIDEO_ERROR_INVALID);
    st.type = NXVIDEO_MEDIA_VIDEO;
    st.extradata_size = 4;
    CHECK(nxvideo_decoder_open(&st, &d) == NXVIDEO_ERROR_INVALID);     /* size without data */
    CHECK(nxvideo_decoder_open(NULL, &d) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_decoder_open(&st, NULL) == NXVIDEO_ERROR_INVALID);
    {
        /* the decoder keeps its own copy of the extradata */
        uint8_t *extra = (uint8_t *)malloc(4);
        if (extra) {
            memcpy(extra, "abcd", 4);
            st.extradata = extra;
            CHECK(nxvideo_decoder_open(&st, &d) == NXVIDEO_SUCCESS);
            free(extra);
            st.extradata = NULL;
            st.extradata_size = 0;
            nxvideo_decoder_destroy(d);
        }
    }

    CHECK(jpg != NULL);
    if (!jpg) return;
    d = nxvideo_decoder_create(NXVIDEO_CODEC_MJPEG, NULL);
    CHECK(d != NULL);
    if (!d) { free(jpg); return; }
    CHECK(nxvideo_decoder_codec(d) == &nxv_codec_mjpeg);
    CHECK(nxvideo_decoder_receive(d, &f) == NXVIDEO_ERROR_AGAIN);
    CHECK(nxvideo_decoder_receive_audio(d, &af) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_decoder_send(d, jpg, size, 1.5) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_decoder_send(d, jpg, size, 2.0) == NXVIDEO_ERROR_AGAIN);     /* receive first */
    CHECK(nxvideo_decoder_receive(d, &f) == NXVIDEO_SUCCESS);
    CHECK(f.pts_us == 1500000 && f.pts == 1.5);
    CHECK(nxvideo_decoder_receive(d, &f2) == NXVIDEO_ERROR_AGAIN);
    CHECK(nxvideo_decoder_send(d, jpg, size, 2.0) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_decoder_flush(d) == NXVIDEO_SUCCESS);                         /* drops it */
    CHECK(nxvideo_decoder_receive(d, &f2) == NXVIDEO_ERROR_AGAIN);
    /* a damaged packet does not wedge the decoder */
    CHECK(nxvideo_decoder_send(d, jpg, 10, 2.5) == NXVIDEO_ERROR_DECODE);
    CHECK(nxvideo_decoder_send(d, NULL, 5, 2.5) == NXVIDEO_ERROR_INVALID);
    CHECK(nxvideo_decoder_send(d, jpg, size, 3.0) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_decoder_drain(d) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_decoder_receive(d, &f2) == NXVIDEO_SUCCESS && f2.pts_us == 3000000);
    nxvideo_frame_free(&f2);
    CHECK(nxvideo_decoder_receive(d, &f2) == NXVIDEO_ERROR_EOF);
    CHECK(nxvideo_decoder_receive(d, &f2) == NXVIDEO_ERROR_EOF);
    CHECK(nxvideo_decoder_send(d, jpg, size, 4.0) == NXVIDEO_ERROR_EOF);
    CHECK(nxvideo_decoder_flush(d) == NXVIDEO_SUCCESS);                         /* ready again */
    CHECK(nxvideo_decoder_send(d, jpg, size, 5.0) == NXVIDEO_SUCCESS);
    CHECK(nxvideo_decoder_send_packet(d, NULL) == NXVIDEO_ERROR_INVALID);
    /* destroy with a frame waiting and one frame still held by us */
    nxvideo_decoder_destroy(d);
    CHECK(f.buf != NULL && f2.buf == NULL);
    touch_frame(&f);
    nxvideo_frame_free(&f);
    free(jpg);
}

/* ================================================================= raw video */

static nxvideo_decoder_t open_raw(uint32_t layout, nxvideo_pixel_format_t fmt, int w, int h) {
    nxvideo_stream_t st;
    nxvideo_decoder_t d = NULL;
    memset(&st, 0, sizeof st);
    st.type = NXVIDEO_MEDIA_VIDEO;
    st.codec = NXVIDEO_CODEC_RAWVIDEO;
    st.width = w;
    st.height = h;
    st.raw_layout = layout;
    st.raw_format = fmt;
    if (nxvideo_decoder_open(&st, &d) != NXVIDEO_SUCCESS) return NULL;
    return d;
}

/* Decode buf (exactly size bytes) into *f. */
static nxvideo_error_t raw_decode(nxvideo_decoder_t d, const uint8_t *buf, size_t size, nxvideo_frame_info_t *f) {
    nxvideo_packet_t pkt;
    nxvideo_error_t rc;
    uint8_t *copy = (uint8_t *)malloc(size ? size : 1);
    memset(f, 0, sizeof *f);
    if (!copy) return NXVIDEO_ERROR_NO_MEMORY;
    memcpy(copy, buf, size);
    memset(&pkt, 0, sizeof pkt);
    pkt.data = copy;
    pkt.size = size;
    pkt.pts_us = 7;
    rc = nxvideo_decoder_send_packet(d, &pkt);
    if (rc == NXVIDEO_SUCCESS) rc = nxvideo_decoder_receive(d, f);
    free(copy);
    return rc;
}

static void test_raw(void) {
    enum { W = 5, H = 3 };
    uint8_t src[256];
    nxvideo_frame_info_t f;
    nxvideo_decoder_t d;
    int ok;

    for (int i = 0; i < (int)sizeof src; i++) src[i] = (uint8_t)(i * 7 + 3);

    /* DIB BGR24: stride 16 (15 rounded to 4), bottom-up and top-down */
    for (int bu = 0; bu < 2; bu++) {
        d = open_raw(bu ? NXV_RAW_BGR24_BOTTOMUP : NXV_RAW_BGR24_TOPDOWN, NXVIDEO_PIXEL_BGR24, W, H);
        CHECK(d != NULL);
        if (!d) continue;
        CHECK(raw_decode(d, src, 16 * H - 1, &f) == NXVIDEO_ERROR_DECODE);
        CHECK(raw_decode(d, src, 16 * H, &f) == NXVIDEO_SUCCESS);
        ok = f.format == NXVIDEO_PIXEL_BGR24 && f.width == W && f.height == H && f.pts_us == 7;
        for (int y = 0; ok && y < H; y++)
            ok = memcmp(f.data[0] + y * f.linesize[0], src + (bu ? H - 1 - y : y) * 16, W * 3) == 0;
        CHECK(ok);
        nxvideo_frame_free(&f);
        nxvideo_decoder_destroy(d);
    }
    /* DIB BGRA: no padding */
    for (int bu = 0; bu < 2; bu++) {
        d = open_raw(bu ? NXV_RAW_BGRA_BOTTOMUP : NXV_RAW_BGRA_TOPDOWN, NXVIDEO_PIXEL_BGRA32, W, H);
        CHECK(d != NULL);
        if (!d) continue;
        CHECK(raw_decode(d, src, W * 4 * H - 1, &f) == NXVIDEO_ERROR_DECODE);
        CHECK(raw_decode(d, src, W * 4 * H, &f) == NXVIDEO_SUCCESS);
        ok = f.format == NXVIDEO_PIXEL_BGRA32;
        for (int y = 0; ok && y < H; y++)
            ok = memcmp(f.data[0] + y * f.linesize[0], src + (bu ? H - 1 - y : y) * W * 4, W * 4) == 0;
        CHECK(ok);
        nxvideo_frame_free(&f);
        nxvideo_decoder_destroy(d);
    }
    /* QuickTime RGB24 (packed rows) and ARGB */
    d = open_raw(NXV_RAW_RGB24, NXVIDEO_PIXEL_RGB24, W, H);
    CHECK(d != NULL);
    if (d) {
        CHECK(raw_decode(d, src, W * 3 * H, &f) == NXVIDEO_SUCCESS);
        ok = f.format == NXVIDEO_PIXEL_RGB24 && f.full_range == 1;
        for (int y = 0; ok && y < H; y++) ok = memcmp(f.data[0] + y * f.linesize[0], src + y * W * 3, W * 3) == 0;
        CHECK(ok);
        nxvideo_frame_free(&f);
        nxvideo_decoder_destroy(d);
    }
    d = open_raw(NXV_RAW_ARGB, NXVIDEO_PIXEL_BGRA32, W, H);
    CHECK(d != NULL);
    if (d) {
        CHECK(raw_decode(d, src, W * 4 * H, &f) == NXVIDEO_SUCCESS);
        ok = f.format == NXVIDEO_PIXEL_BGRA32;
        for (int y = 0; ok && y < H; y++)
            for (int x = 0; ok && x < W; x++) {
                const uint8_t *s = src + (y * W + x) * 4, *o = f.data[0] + y * f.linesize[0] + x * 4;
                ok = o[0] == s[3] && o[1] == s[2] && o[2] == s[1] && o[3] == s[0];
            }
        CHECK(ok);
        nxvideo_frame_free(&f);
        nxvideo_decoder_destroy(d);
    }
    /* I420 / YV12: chroma 3 x 2 */
    for (int yv = 0; yv < 2; yv++) {
        const int cw = 3, chh = 2, ysz = W * H, csz = cw * chh;
        d = open_raw(yv ? NXV_RAW_YV12 : NXV_RAW_I420, NXVIDEO_PIXEL_YUV420P, W, H);
        CHECK(d != NULL);
        if (!d) continue;
        CHECK(raw_decode(d, src, ysz + 2 * csz - 1, &f) == NXVIDEO_ERROR_DECODE);
        CHECK(raw_decode(d, src, ysz + 2 * csz, &f) == NXVIDEO_SUCCESS);
        ok = f.format == NXVIDEO_PIXEL_YUV420P && f.full_range == 0;
        for (int y = 0; ok && y < H; y++) ok = memcmp(f.data[0] + y * f.linesize[0], src + y * W, W) == 0;
        for (int y = 0; ok && y < chh; y++) {
            const uint8_t *u = src + ysz + (yv ? csz : 0), *v = src + ysz + (yv ? 0 : csz);
            ok = memcmp(f.data[1] + y * f.linesize[1], u + y * cw, cw) == 0 &&
                 memcmp(f.data[2] + y * f.linesize[2], v + y * cw, cw) == 0;
        }
        CHECK(ok);
        nxvideo_frame_free(&f);
        nxvideo_decoder_destroy(d);
    }
    /* YUY2 / UYVY: 3 pairs (12 bytes) per row for width 5 */
    for (int uy = 0; uy < 2; uy++) {
        d = open_raw(uy ? NXV_RAW_UYVY : NXV_RAW_YUY2, NXVIDEO_PIXEL_YUV422P, W, H);
        CHECK(d != NULL);
        if (!d) continue;
        CHECK(raw_decode(d, src, 12 * H - 1, &f) == NXVIDEO_ERROR_DECODE);
        CHECK(raw_decode(d, src, 12 * H, &f) == NXVIDEO_SUCCESS);
        ok = f.format == NXVIDEO_PIXEL_YUV422P;
        for (int y = 0; ok && y < H; y++)
            for (int x = 0; ok && x < W; x++) {
                const uint8_t *pair = src + y * 12 + (x / 2) * 4;
                uint8_t yy = uy ? pair[(x & 1) ? 3 : 1] : pair[(x & 1) ? 2 : 0];
                uint8_t u = uy ? pair[0] : pair[1], v = uy ? pair[2] : pair[3];
                ok = f.data[0][y * f.linesize[0] + x] == yy &&
                     f.data[1][y * f.linesize[1] + x / 2] == u && f.data[2][y * f.linesize[2] + x / 2] == v;
            }
        CHECK(ok);
        nxvideo_frame_free(&f);
        nxvideo_decoder_destroy(d);
    }
    d = open_raw(NXV_RAW_GRAY8, NXVIDEO_PIXEL_GRAY8, W, H);
    CHECK(d != NULL);
    if (d) {
        CHECK(raw_decode(d, src, W * H + 9, &f) == NXVIDEO_SUCCESS);    /* extra bytes ignored */
        ok = f.format == NXVIDEO_PIXEL_GRAY8;
        for (int y = 0; ok && y < H; y++) ok = memcmp(f.data[0] + y * f.linesize[0], src + y * W, W) == 0;
        CHECK(ok);
        nxvideo_frame_free(&f);
        CHECK(raw_decode(d, src, 0, &f) == NXVIDEO_ERROR_DECODE);
        nxvideo_decoder_destroy(d);
    }
    /* layout / format disagreement and bad sizes are refused at open */
    CHECK(open_raw(NXV_RAW_I420, NXVIDEO_PIXEL_RGB24, W, H) == NULL);
    CHECK(open_raw(NXV_RAW_NONE, NXVIDEO_PIXEL_RGB24, W, H) == NULL);
    CHECK(open_raw(99, NXVIDEO_PIXEL_RGB24, W, H) == NULL);
    CHECK(open_raw(NXV_RAW_GRAY8, NXVIDEO_PIXEL_GRAY8, 0, H) == NULL);
    CHECK(open_raw(NXV_RAW_GRAY8, NXVIDEO_PIXEL_GRAY8, W, -3) == NULL);
    CHECK(open_raw(NXV_RAW_GRAY8, NXVIDEO_PIXEL_GRAY8, 9000, 2) == NULL);
    /* 4096 x 4096 BGRA is 64 MiB: over the packet limit */
    CHECK(open_raw(NXV_RAW_BGRA_TOPDOWN, NXVIDEO_PIXEL_BGRA32, 4096, 4096) == NULL);
}

/* ======================================================================= PCM */

static nxvideo_decoder_t open_pcm(nxvideo_sample_format_t sf, int ch, int rate) {
    nxvideo_stream_t st;
    nxvideo_decoder_t d = NULL;
    memset(&st, 0, sizeof st);
    st.type = NXVIDEO_MEDIA_AUDIO;
    st.codec = NXVIDEO_CODEC_PCM;
    st.sample_format = sf;
    st.channels = ch;
    st.sample_rate = rate;
    if (nxvideo_decoder_open(&st, &d) != NXVIDEO_SUCCESS) return NULL;
    return d;
}

/* Decode buf and compare with want[n] exactly. */
static int pcm_case(nxvideo_sample_format_t sf, int ch, const uint8_t *buf, size_t size,
                    const float *want, int nframes) {
    nxvideo_decoder_t d = open_pcm(sf, ch, 48000);
    nxvideo_audio_frame_t a;
    nxvideo_packet_t pkt;
    uint8_t *copy;
    int ok = 0;
    if (!d) return 0;
    copy = (uint8_t *)malloc(size);
    if (copy) {
        memcpy(copy, buf, size);
        memset(&pkt, 0, sizeof pkt);
        pkt.data = copy;
        pkt.size = size;
        pkt.pts_us = 123;
        if (nxvideo_decoder_send_packet(d, &pkt) == NXVIDEO_SUCCESS &&
            nxvideo_decoder_receive_audio(d, &a) == NXVIDEO_SUCCESS) {
            ok = a.frames == nframes && a.channels == ch && a.sample_rate == 48000 && a.pts_us == 123;
            for (int i = 0; ok && i < nframes * ch; i++)
                if (a.samples[i] != want[i]) { ok = 0; printf("  pcm fmt %d sample %d: %.9g != %.9g\n", sf, i, a.samples[i], want[i]); }
        }
        free(copy);
    }
    nxvideo_decoder_destroy(d);
    return ok;
}

static void test_pcm(void) {
    {
        const uint8_t u8[] = { 0, 128, 255, 64 };
        const float w[] = { -1.0f, 0.0f, 127.0f / 128.0f, -0.5f };
        CHECK(pcm_case(NXVIDEO_SAMPLE_U8, 2, u8, 4, w, 2));
        const uint8_t s8[] = { 0x80, 0, 0x7F, 0xC0 };
        const float w8[] = { -1.0f, 0.0f, 127.0f / 128.0f, -0.5f };
        CHECK(pcm_case(NXVIDEO_SAMPLE_S8, 1, s8, 4, w8, 4));
    }
    {
        const uint8_t le[] = { 0x00, 0x80, 0xFF, 0x7F, 0x00, 0x40, 0x99 };      /* last byte: partial */
        const uint8_t be[] = { 0x80, 0x00, 0x7F, 0xFF, 0x40, 0x00 };
        const float w[] = { -1.0f, 32767.0f / 32768.0f, 0.5f };
        CHECK(pcm_case(NXVIDEO_SAMPLE_S16LE, 1, le, 7, w, 3));
        CHECK(pcm_case(NXVIDEO_SAMPLE_S16BE, 1, be, 6, w, 3));
        /* stereo: 7 bytes is one whole frame */
        CHECK(pcm_case(NXVIDEO_SAMPLE_S16LE, 2, le, 7, w, 1));
    }
    {
        const uint8_t le[] = { 0x00, 0x00, 0x80, 0xFF, 0xFF, 0x7F, 0x00, 0x00, 0xC0 };
        const uint8_t be[] = { 0x80, 0x00, 0x00, 0x7F, 0xFF, 0xFF, 0xC0, 0x00, 0x00 };
        const float w[] = { -1.0f, 8388607.0f / 8388608.0f, -0.5f };
        CHECK(pcm_case(NXVIDEO_SAMPLE_S24LE, 3, le, 9, w, 1));
        CHECK(pcm_case(NXVIDEO_SAMPLE_S24BE, 3, be, 9, w, 1));
    }
    {
        const uint8_t le[] = { 0, 0, 0, 0x80,  0, 0, 0, 0x40,  0, 0, 0, 0 };
        const uint8_t be[] = { 0x80, 0, 0, 0,  0x40, 0, 0, 0,  0, 0, 0, 0 };
        const float w[] = { -1.0f, 0.5f, 0.0f };
        CHECK(pcm_case(NXVIDEO_SAMPLE_S32LE, 1, le, 12, w, 3));
        CHECK(pcm_case(NXVIDEO_SAMPLE_S32BE, 1, be, 12, w, 3));
    }
    {
        /* 0.25, -0.75, 2.0 (clamped), NaN (-> 0) */
        const uint8_t be[] = { 0x3E, 0x80, 0, 0,  0xBF, 0x40, 0, 0,  0x40, 0, 0, 0,  0x7F, 0xC0, 0, 0 };
        uint8_t le[16];
        const float w[] = { 0.25f, -0.75f, 1.0f, 0.0f };
        for (int i = 0; i < 16; i++) le[i] = be[(i & ~3) + 3 - (i & 3)];
        CHECK(pcm_case(NXVIDEO_SAMPLE_F32BE, 2, be, 16, w, 2));
        CHECK(pcm_case(NXVIDEO_SAMPLE_F32LE, 2, le, 16, w, 2));
    }
    {
        /* 0.125, -1.0, -inf (clamped) */
        const uint8_t be[] = { 0x3F, 0xC0, 0, 0, 0, 0, 0, 0,  0xBF, 0xF0, 0, 0, 0, 0, 0, 0,
                               0xFF, 0xF0, 0, 0, 0, 0, 0, 0 };
        uint8_t le[24];
        const float w[] = { 0.125f, -1.0f, -1.0f };
        for (int i = 0; i < 24; i++) le[i] = be[(i & ~7) + 7 - (i & 7)];
        CHECK(pcm_case(NXVIDEO_SAMPLE_F64BE, 1, be, 24, w, 3));
        CHECK(pcm_case(NXVIDEO_SAMPLE_F64LE, 1, le, 24, w, 3));
    }
    {
        /* G.711 reference points */
        const uint8_t a[] = { 0xD5, 0x55, 0xAA, 0x2A };
        const float wa[] = { 8.0f / 32768.0f, -8.0f / 32768.0f, 32256.0f / 32768.0f, -32256.0f / 32768.0f };
        const uint8_t u[] = { 0xFF, 0x7F, 0x80, 0x00 };
        const float wu[] = { 0.0f, 0.0f, 32124.0f / 32768.0f, -32124.0f / 32768.0f };
        CHECK(pcm_case(NXVIDEO_SAMPLE_ALAW, 1, a, 4, wa, 4));
        CHECK(pcm_case(NXVIDEO_SAMPLE_MULAW, 1, u, 4, wu, 4));
        /* symmetry over the whole table: the top bit is the sign */
        uint8_t all[256];
        float wall[256];
        for (int i = 0; i < 256; i++) all[i] = (uint8_t)i;
        {
            nxvideo_decoder_t d = open_pcm(NXVIDEO_SAMPLE_ALAW, 1, 8000), e = open_pcm(NXVIDEO_SAMPLE_MULAW, 1, 8000);
            nxvideo_audio_frame_t fa, fu;
            int ok = d && e && nxvideo_decoder_send(d, all, 256, 0) == NXVIDEO_SUCCESS &&
                     nxvideo_decoder_send(e, all, 256, 0) == NXVIDEO_SUCCESS &&
                     nxvideo_decoder_receive_audio(d, &fa) == NXVIDEO_SUCCESS &&
                     nxvideo_decoder_receive_audio(e, &fu) == NXVIDEO_SUCCESS && fa.frames == 256 && fu.frames == 256;
            for (int i = 0; ok && i < 128; i++) {
                ok = fa.samples[i] == -fa.samples[i + 128] && fu.samples[i] == -fu.samples[i + 128] &&
                     fa.samples[i] >= -1.0f && fa.samples[i] <= 1.0f && fu.samples[i] >= -1.0f && fu.samples[i] <= 1.0f;
                wall[i] = fa.samples[i];
            }
            CHECK(ok);
            nxvideo_decoder_destroy(d);
            nxvideo_decoder_destroy(e);
        }
        (void)wall;
    }
    /* open-time checks */
    CHECK(open_pcm(NXVIDEO_SAMPLE_S16LE, 0, 48000) == NULL);
    CHECK(open_pcm(NXVIDEO_SAMPLE_S16LE, NXVIDEO_MAX_CHANNELS + 1, 48000) == NULL);
    CHECK(open_pcm(NXVIDEO_SAMPLE_S16LE, 2, 0) == NULL);
    CHECK(open_pcm(NXVIDEO_SAMPLE_S16LE, 2, NXVIDEO_MAX_SAMPLE_RATE + 1) == NULL);
    CHECK(open_pcm(NXVIDEO_SAMPLE_NONE, 2, 48000) == NULL);
    CHECK(open_pcm((nxvideo_sample_format_t)99, 2, 48000) == NULL);
    {
        nxvideo_decoder_t d = open_pcm(NXVIDEO_SAMPLE_S16LE, NXVIDEO_MAX_CHANNELS, NXVIDEO_MAX_SAMPLE_RATE);
        nxvideo_audio_frame_t a;
        nxvideo_frame_info_t f;
        const uint8_t buf[16] = { 0 };
        CHECK(d != NULL);
        if (d) {
            /* state machine */
            CHECK(nxvideo_decoder_receive(d, &f) == NXVIDEO_ERROR_INVALID);
            CHECK(nxvideo_decoder_receive_audio(d, &a) == NXVIDEO_ERROR_AGAIN);
            CHECK(nxvideo_decoder_send(d, buf, 15, 0) == NXVIDEO_SUCCESS);       /* < one frame */
            CHECK(nxvideo_decoder_receive_audio(d, &a) == NXVIDEO_ERROR_AGAIN);
            CHECK(nxvideo_decoder_send(d, buf, 16, 0.5) == NXVIDEO_SUCCESS);
            CHECK(nxvideo_decoder_send(d, buf, 16, 0.6) == NXVIDEO_ERROR_AGAIN);
            CHECK(nxvideo_decoder_receive_audio(d, &a) == NXVIDEO_SUCCESS && a.frames == 1 && a.pts_us == 500000);
            CHECK(nxvideo_decoder_send(d, buf, 16, 0.6) == NXVIDEO_SUCCESS);
            CHECK(nxvideo_decoder_flush(d) == NXVIDEO_SUCCESS);
            CHECK(nxvideo_decoder_receive_audio(d, &a) == NXVIDEO_ERROR_AGAIN);
            CHECK(nxvideo_decoder_send(d, buf, 16, 0.7) == NXVIDEO_SUCCESS);
            CHECK(nxvideo_decoder_drain(d) == NXVIDEO_SUCCESS);
            CHECK(nxvideo_decoder_receive_audio(d, &a) == NXVIDEO_SUCCESS);
            CHECK(nxvideo_decoder_receive_audio(d, &a) == NXVIDEO_ERROR_EOF);
            CHECK(nxvideo_decoder_send(d, buf, 16, 0.8) == NXVIDEO_ERROR_EOF);
            nxvideo_decoder_destroy(d);
        }
    }
}

int main(void) {
    printf("[nxvideo_codec_test] frames, decoder API, MJPEG, raw video, PCM\n");
    test_frames();
    test_pools();
    test_registry();
    test_decoder_api();
    test_jpeg_fixtures();
    test_jpeg_hostile();
    test_raw();
    test_pcm();
    printf("nxvideo_codec_test: %d checks, %d failed -> %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    printf("RESULT: %s\n", g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
