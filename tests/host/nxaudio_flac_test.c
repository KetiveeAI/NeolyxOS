/*
 * Host test for the NXAudio FLAC decoder (nxaudio/src/codecs/flac.c), the
 * PCM containers (WAV, AIFF, AIFF-C) and the decoder front end.
 *
 * Files made by ffmpeg (tests/host/data/nxaudio/make_fixtures.sh):
 *   - every FLAC fixture decodes to exactly the samples ffmpeg decodes (the
 *     MD5 of ffmpeg's s16le / s24le output is in expected.txt), the stream's
 *     own MD5 matches, and the float output is the same integers scaled
 *   - the same through a memory reader and through a reader that cannot
 *     seek, in odd block sizes
 *   - seeking to many positions gives the samples of the linear decode
 *   - WAV and AIFF fixtures give the floats ffmpeg gives
 *
 * Streams written by this test (ffmpeg's encoder only writes 16 and 24 bit):
 *   - 8, 12, 20, 24 and 32 bit; constant, verbatim, fixed orders 0 - 4 and
 *     LPC subframes; Rice partitions with 4 and 5 bit parameters and escape
 *     codes; wasted bits; left/side, side/right and mid/side; every block
 *     size code; variable block size; sample rates given in the frame header
 *   - damage: a flipped bit is found by the frame CRC or the MD5, a cut file
 *     ends with an error, never with invented samples
 *
 * Build and run from the repository root:
 *
 *   gcc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -Inxaudio/include -Inxaudio/src tests/host/nxaudio_flac_test.c \
 *       nxaudio/src/core/[a-z]*.c nxaudio/src/codecs/[a-z]*.c nxaudio/src/dsp/[a-z]*.c \
 *       nxaudio/src/out/[a-z]*.c -lm -o /tmp/nxaudio_flac_test && /tmp/nxaudio_flac_test
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include "nxaudio/nxaudio.h"
#include "nxa_internal.h"

#define DATA "tests/host/data/nxaudio/"

static int g_checks, g_failed;
#define CHECK(cond) do {                                                      \
        g_checks++;                                                           \
        if (!(cond)) { g_failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

static uint32_t g_rng = 0x2468ace1u;
static uint32_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5; return g_rng; }

static uint8_t *read_file(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    uint8_t *buf;
    long n;
    *size = 0;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); n = ftell(f); rewind(f);
    buf = malloc((size_t)n + 1);
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); buf = NULL; }
    fclose(f);
    if (buf) *size = (size_t)n;
    return buf;
}

static void md5_hex(nxa_md5_t *ctx, char out[33]) {
    uint8_t d[16];
    nxa_md5_final(ctx, d);
    for (int i = 0; i < 16; i++) sprintf(out + 2 * i, "%02x", d[i]);
}

/* A reader that can only read forward, in pieces of odd sizes. */
typedef struct { const uint8_t *p; size_t size, pos; } fwd_t;
static int64_t fwd_read(void *user, void *dst, size_t n) {
    fwd_t *f = user;
    size_t piece = 1 + rnd() % 700;
    if (n > piece) n = piece;
    if (n > f->size - f->pos) n = f->size - f->pos;
    memcpy(dst, f->p + f->pos, n);
    f->pos += n;
    return (int64_t)n;
}

/* Decode everything with read_s32 in odd blocks; returns the samples
 * (malloc) and the frame count, -1 on a decode error. */
static int32_t *decode_all(nxaudio_decoder_t *dec, int64_t *frames_out, nxaudio_error_t *err_out) {
    nxaudio_stream_info_t in;
    size_t cap = 4096, n = 0;
    int32_t *buf;
    int64_t got;
    nxaudio_decoder_info(dec, &in);
    buf = malloc(cap * in.channels * sizeof(int32_t));
    *err_out = NXAUDIO_SUCCESS;
    for (;;) {
        size_t want = 1 + rnd() % 1500;
        if (n + want > cap) { cap = (n + want) * 2; buf = realloc(buf, cap * in.channels * sizeof(int32_t)); }
        got = nxaudio_decoder_read_s32(dec, buf + n * in.channels, want);
        if (got < 0) { *err_out = (nxaudio_error_t)got; break; }
        if (got == 0) break;
        n += (size_t)got;
    }
    *frames_out = (int64_t)n;
    return buf;
}

static void md5_samples(const int32_t *s, size_t count, unsigned bits, char hex[33]) {
    nxa_md5_t ctx;
    const unsigned bytes = (bits + 7) / 8;
    nxa_md5_init(&ctx);
    for (size_t i = 0; i < count; i++) {
        uint8_t b[4] = { (uint8_t)s[i], (uint8_t)(s[i] >> 8), (uint8_t)(s[i] >> 16), (uint8_t)(s[i] >> 24) };
        nxa_md5_update(&ctx, b, bytes);
    }
    md5_hex(&ctx, hex);
}

/* ============ fixtures against ffmpeg's decode ============ */
static int g_flac_files, g_pcm_files;
static uint64_t g_flac_samples;

static void check_flac_fixture(const char *name, const char *want_md5, unsigned frames, unsigned ch, unsigned rate, unsigned bits) {
    char path[256], hex[33];
    size_t size;
    uint8_t *file;
    nxaudio_decoder_t *dec = NULL;
    nxaudio_stream_info_t in;
    int32_t *ref, *alt;
    int64_t n, n2;
    nxaudio_error_t err;

    snprintf(path, sizeof path, DATA "%s", name);
    file = read_file(path, &size);
    CHECK(file != NULL);
    if (!file) return;

    /* from the file */
    CHECK(nxaudio_decoder_open_file(&dec, path) == NXAUDIO_SUCCESS);
    if (!dec) { free(file); return; }
    CHECK(nxaudio_decoder_info(dec, &in) == NXAUDIO_SUCCESS);
    CHECK(in.codec == NXAUDIO_CODEC_FLAC && in.lossless && in.seekable && !in.is_float);
    CHECK(in.sample_rate == rate && in.channels == ch && in.bits_per_sample == bits && in.total_frames == frames);
    CHECK(nxaudio_decoder_verified(dec) == 0);
    ref = decode_all(dec, &n, &err);
    CHECK(err == NXAUDIO_SUCCESS && n == (int64_t)frames);
    md5_samples(ref, (size_t)n * ch, bits, hex);
    if (strcmp(hex, want_md5) != 0) printf("  %s: decoded %s, ffmpeg %s\n", name, hex, want_md5);
    CHECK(strcmp(hex, want_md5) == 0);                          /* bit exact with ffmpeg */
    CHECK(nxaudio_decoder_verified(dec) == 1);                  /* and with the stream's MD5 */
    CHECK(nxaudio_decoder_tell(dec) == frames);
    CHECK(nxaudio_decoder_read_s32(dec, ref, 1) == 0);          /* the end stays the end */
    g_flac_files++;
    g_flac_samples += (uint64_t)n * ch;

    /* float output: the same integers, scaled */
    CHECK(nxaudio_decoder_seek(dec, 0) == NXAUDIO_SUCCESS);
    {
        float *fl = malloc(((size_t)n + 1) * ch * sizeof(float));
        const float scale = 1.0f / (float)(1u << (bits - 1));
        int same = 1;
        size_t done = 0;
        for (;;) {
            int64_t got = nxaudio_decoder_read(dec, fl + done * ch, 777);
            if (got <= 0) { CHECK(got == 0); break; }
            done += (size_t)got;
            if (done > (size_t)n) break;
        }
        CHECK(done == (size_t)n);
        for (size_t i = 0; i < (size_t)n * ch && done == (size_t)n; i++) if (fl[i] != (float)ref[i] * scale) same = 0;
        CHECK(same);
        free(fl);
    }

    /* seeking: every target gives the samples of the linear decode */
    {
        int32_t got[64 * 8];
        int ok = 1;
        for (int t = 0; t < 60 && ok; t++) {
            uint64_t target = t == 0 ? 0 : t == 1 ? (uint64_t)n - 1 : t == 2 ? (uint64_t)n / 2 : rnd() % (uint64_t)n;
            size_t want = 64, have;
            int64_t r;
            if (nxaudio_decoder_seek(dec, target) != NXAUDIO_SUCCESS) { ok = 0; break; }
            if (nxaudio_decoder_tell(dec) != target) ok = 0;
            have = (size_t)((uint64_t)n - target) < want ? (size_t)((uint64_t)n - target) : want;
            r = nxaudio_decoder_read_s32(dec, got, want);
            if (r != (int64_t)have || memcmp(got, ref + target * ch, have * ch * sizeof(int32_t)) != 0) ok = 0;
            if (!ok) printf("  %s: seek to %llu failed (read %lld)\n", name, (unsigned long long)target, (long long)r);
        }
        CHECK(ok);
        CHECK(nxaudio_decoder_seek(dec, (uint64_t)n) == NXAUDIO_SUCCESS && nxaudio_decoder_read_s32(dec, got, 4) == 0);
        CHECK(nxaudio_decoder_seek(dec, (uint64_t)n + 1000) == NXAUDIO_SUCCESS && nxaudio_decoder_read_s32(dec, got, 4) == 0);

    }
    nxaudio_decoder_close(dec);

    /* from memory */
    dec = NULL;
    CHECK(nxaudio_decoder_open_memory(&dec, file, size) == NXAUDIO_SUCCESS);
    if (dec) {
        alt = decode_all(dec, &n2, &err);
        CHECK(err == NXAUDIO_SUCCESS && n2 == n && memcmp(alt, ref, (size_t)n * ch * sizeof(int32_t)) == 0);
        CHECK(nxaudio_decoder_verified(dec) == 1);
        free(alt);
        nxaudio_decoder_close(dec);
    }

    /* from a reader that cannot seek and returns odd amounts */
    {
        fwd_t fw = { file, size, 0 };
        nxaudio_reader_t rd = { &fw, fwd_read, NULL, NULL, NULL };
        dec = NULL;
        CHECK(nxaudio_decoder_open(&dec, &rd) == NXAUDIO_SUCCESS);
        if (dec) {
            CHECK(nxaudio_decoder_info(dec, &in) == NXAUDIO_SUCCESS && !in.seekable);
            CHECK(nxaudio_decoder_seek(dec, 0) == NXAUDIO_ERROR_UNSUPPORTED);
            alt = decode_all(dec, &n2, &err);
            CHECK(err == NXAUDIO_SUCCESS && n2 == n && memcmp(alt, ref, (size_t)n * ch * sizeof(int32_t)) == 0);
            CHECK(nxaudio_decoder_verified(dec) == 1);
            free(alt);
            nxaudio_decoder_close(dec);
        }
    }

    /* whole-file load */
    {
        nxaudio_pcm_t pcm;
        CHECK(nxaudio_load_memory(file, size, &pcm) == NXAUDIO_SUCCESS);
        CHECK(pcm.frames == (uint64_t)n && pcm.channels == ch && pcm.sample_rate == rate && pcm.codec == NXAUDIO_CODEC_FLAC);
        nxaudio_pcm_free(&pcm);
        CHECK(pcm.samples == NULL);
    }
    free(ref);
    free(file);
}

static void check_pcm_fixture(const char *name, const char *want_md5, unsigned frames, unsigned ch, unsigned rate) {
    char path[256], hex[33];
    nxaudio_pcm_t pcm;
    nxaudio_decoder_t *dec = NULL;
    nxa_md5_t ctx;
    const int aiff = strstr(name, ".aif") != NULL;

    snprintf(path, sizeof path, DATA "%s", name);
    CHECK(nxaudio_load_file(path, &pcm) == NXAUDIO_SUCCESS);
    if (!pcm.samples) return;
    CHECK(pcm.frames == frames && pcm.channels == ch && pcm.sample_rate == rate);
    CHECK(pcm.codec == (aiff ? NXAUDIO_CODEC_AIFF : NXAUDIO_CODEC_WAV));
    nxa_md5_init(&ctx);
    nxa_md5_update(&ctx, pcm.samples, (size_t)pcm.frames * ch * sizeof(float));    /* host is little endian */
    md5_hex(&ctx, hex);
    if (strcmp(hex, want_md5) != 0) printf("  %s: decoded %s, ffmpeg %s\n", name, hex, want_md5);
    CHECK(strcmp(hex, want_md5) == 0);

    /* seek and tell */
    CHECK(nxaudio_decoder_open_file(&dec, path) == NXAUDIO_SUCCESS);
    if (dec) {
        float one[8], all[8];
        nxaudio_stream_info_t in;
        CHECK(nxaudio_decoder_info(dec, &in) == NXAUDIO_SUCCESS && in.total_frames == frames && in.seekable);
        CHECK(in.lossless == !in.is_float);
        CHECK(nxaudio_decoder_seek(dec, frames - 3) == NXAUDIO_SUCCESS && nxaudio_decoder_tell(dec) == frames - 3);
        CHECK(nxaudio_decoder_read(dec, one, 1) == 1);
        memcpy(all, pcm.samples + (size_t)(frames - 3) * ch, ch * sizeof(float));
        CHECK(memcmp(one, all, ch * sizeof(float)) == 0);
        CHECK(nxaudio_decoder_read(dec, one, 1) == 1 && nxaudio_decoder_read(dec, one, 1) == 1);
        CHECK(nxaudio_decoder_read(dec, one, 1) == 0);
        CHECK(nxaudio_decoder_seek(dec, frames + 5) == NXAUDIO_SUCCESS && nxaudio_decoder_read(dec, one, 1) == 0);
        if (in.is_float) {
            int32_t i32[8];
            CHECK(nxaudio_decoder_seek(dec, 0) == NXAUDIO_SUCCESS);
            CHECK(nxaudio_decoder_read_s32(dec, i32, 1) == NXAUDIO_ERROR_UNSUPPORTED);
        }
        nxaudio_decoder_close(dec);
    }
    nxaudio_pcm_free(&pcm);
    g_pcm_files++;
}

static void test_fixtures(void) {
    FILE *f = fopen(DATA "expected.txt", "r");
    char line[512], name[128], md5[64];
    unsigned frames, ch, rate, bits;
    CHECK(f != NULL);
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || sscanf(line, "%127s %63s %u %u %u %u", name, md5, &frames, &ch, &rate, &bits) != 6) continue;
        if (strstr(name, ".flac")) check_flac_fixture(name, md5, frames, ch, rate, bits);
        else check_pcm_fixture(name, md5, frames, ch, rate);
    }
    fclose(f);
    printf("  fixtures: %d FLAC files (%llu samples) bit exact with ffmpeg and MD5 verified, %d PCM files exact\n",
           g_flac_files, (unsigned long long)g_flac_samples, g_pcm_files);
    CHECK(g_flac_files == 13 && g_pcm_files == 14);
}

/* ============ a small FLAC writer for the cases ffmpeg cannot make ============ */
typedef struct { uint8_t *p; size_t cap, bits; } bw_t;
static void bw_put(bw_t *b, uint64_t v, int n) {
    for (int i = n - 1; i >= 0; i--) {
        if (b->bits / 8 >= b->cap) { fprintf(stderr, "test buffer too small\n"); exit(2); }
        if ((b->bits & 7) == 0) b->p[b->bits / 8] = 0;
        if ((v >> i) & 1) b->p[b->bits / 8] |= (uint8_t)(0x80 >> (b->bits & 7));
        b->bits++;
    }
}
static void bw_unary(bw_t *b, uint32_t zeros) { while (zeros--) bw_put(b, 0, 1); bw_put(b, 1, 1); }
static void bw_align(bw_t *b) { while (b->bits & 7) bw_put(b, 0, 1); }

static uint8_t crc8(const uint8_t *p, size_t n) {
    uint8_t c = 0;
    while (n--) { c ^= *p++; for (int i = 0; i < 8; i++) c = (uint8_t)((c & 0x80) ? (c << 1) ^ 0x07 : c << 1); }
    return c;
}
static uint16_t crc16(const uint8_t *p, size_t n) {
    uint16_t c = 0;
    while (n--) { c ^= (uint16_t)(*p++ << 8); for (int i = 0; i < 8; i++) c = (uint16_t)((c & 0x8000) ? (c << 1) ^ 0x8005 : c << 1); }
    return c;
}

static void put_residual(bw_t *b, const int64_t *res, uint32_t n, uint32_t order, int porder, int method, int escape_part) {
    const int pbits = method ? 5 : 4, kmax = method ? 30 : 14;
    uint32_t at = 0;
    bw_put(b, (uint64_t)method, 2);
    bw_put(b, (uint64_t)porder, 4);
    for (int p = 0; p < (1 << porder); p++) {
        uint32_t count = (n >> porder) - (p == 0 ? order : 0);
        uint64_t sum = 0;
        int k = 0;
        for (uint32_t i = 0; i < count; i++) sum += (uint64_t)(res[at + i] < 0 ? -res[at + i] : res[at + i]);
        while (k < kmax && count && (sum / count) >> k) k++;
        int raw = 1;
        for (uint32_t i = 0; i < count; i++) {
            int64_t v = res[at + i];
            while (raw < 32 && (v < -((int64_t)1 << (raw - 1)) || v > ((int64_t)1 << (raw - 1)) - 1)) raw++;
        }
        if (p == escape_part && raw < 32) {
            bw_put(b, method ? 31 : 15, pbits);
            bw_put(b, (uint64_t)raw, 5);
            for (uint32_t i = 0; i < count; i++) bw_put(b, (uint64_t)res[at + i], raw);
        } else {
            bw_put(b, (uint64_t)k, pbits);
            for (uint32_t i = 0; i < count; i++) {
                const int64_t v = res[at + i];
                const uint64_t u = v >= 0 ? (uint64_t)v << 1 : ((uint64_t)(-(v + 1)) << 1) | 1;
                bw_unary(b, (uint32_t)(u >> k));
                bw_put(b, u, k);
            }
        }
        at += count;
    }
}

/* kind: 0 constant, 1 verbatim, 2 fixed, 3 LPC (the same predictor as fixed) */
static void put_subframe(bw_t *b, const int64_t *x, uint32_t n, int bps, int kind, int order, int porder, int method,
                         int escape_part, int wasted) {
    static const int coef[5][4] = { { 0 }, { 1 }, { 2, -1 }, { 3, -3, 1 }, { 4, -6, 4, -1 } };
    int64_t *y = malloc(n * sizeof(int64_t)), *res = malloc(n * sizeof(int64_t));
    for (uint32_t i = 0; i < n; i++) y[i] = x[i] >> wasted;
    bps -= wasted;
    if (kind >= 2) {
        /* A residual must fit in 32 bits; where it does not, the block is stored verbatim. */
        for (uint32_t i = (uint32_t)order; i < n; i++) {
            int64_t pred = 0;
            for (int j = 0; j < order; j++) pred += coef[order][j] * y[i - 1 - (uint32_t)j];
            res[i - (uint32_t)order] = y[i] - pred;
            if (res[i - (uint32_t)order] <= INT32_MIN || res[i - (uint32_t)order] > INT32_MAX) kind = 1;
        }
    }
    bw_put(b, 0, 1);
    bw_put(b, kind == 0 ? 0 : kind == 1 ? 1 : kind == 2 ? (8 | order) : (32 | (order - 1)), 6);
    if (wasted) { bw_put(b, 1, 1); bw_unary(b, (uint32_t)wasted - 1); } else bw_put(b, 0, 1);
    if (kind == 0) {
        bw_put(b, (uint64_t)y[0], bps);
    } else if (kind == 1) {
        for (uint32_t i = 0; i < n; i++) bw_put(b, (uint64_t)y[i], bps);
    } else {
        for (int i = 0; i < order; i++) bw_put(b, (uint64_t)y[i], bps);
        if (kind == 3) {
            bw_put(b, 4, 4);                /* precision 5 bits */
            bw_put(b, 0, 5);                /* shift 0 */
            for (int j = 0; j < order; j++) bw_put(b, (uint64_t)coef[order][j], 5);
        }
        put_residual(b, res, n, (uint32_t)order, porder, method, escape_part);
    }
    free(y); free(res);
}

typedef struct {
    uint32_t rate, channels, bps, frames;
    uint32_t block;         /* nominal block size */
    int      variable;      /* block sizes change from frame to frame */
    int      stereo_modes;  /* cycle through left/side, side/right, mid/side */
    int      wasted;        /* low bits that are always zero in channel 0 */
    int      rate_in_header;
    int      no_md5;
    int      no_total;
} synth_t;

/* Writes the stream into out (malloc) and the samples it holds into *pcm. */
static size_t synth_flac(const synth_t *sp, int32_t **pcm_out, uint8_t **out) {
    const uint32_t ch = sp->channels;
    const size_t cap = 4096 + (size_t)sp->frames * ch * 8;
    bw_t b = { malloc(cap), cap, 0 };
    int32_t *pcm = malloc((size_t)sp->frames * ch * sizeof(int32_t));
    int64_t *chan = malloc((size_t)65536 * sizeof(int64_t)), *chan2 = malloc((size_t)65536 * sizeof(int64_t));
    const int64_t lim = ((int64_t)1 << (sp->bps - 1));
    uint32_t pos = 0, frame_no = 0;
    static const uint32_t var_sizes[] = { 192, 576, 1152, 2304, 4608, 256, 512, 1024, 2048, 4096, 17, 255, 1000, 4097 };
    nxa_md5_t md5;

    /* samples: per channel a mix of a step function (constant blocks), a
     * smooth curve and noise up to full scale */
    for (uint32_t i = 0; i < sp->frames; i++)
        for (uint32_t c = 0; c < ch; c++) {
            int64_t v;
            const uint32_t seg = (i / 700 + c) % 5;
            if (seg == 0) v = (int64_t)(c * 37) - lim / 3;
            else if (seg == 1) v = (int64_t)(rnd() % (uint64_t)(2 * lim)) - lim;             /* full-scale noise */
            else if (seg == 2) v = ((int64_t)(i % 400) - 200) * (lim / 256) + (int64_t)(rnd() % 3);
            else if (seg == 3) v = (i & 1) ? lim - 1 : -lim;                                 /* extreme swings */
            else v = (int64_t)((i * (uint64_t)(c + 3)) % 97) - 48;
            if (c == 0 && sp->wasted) v = (v >> sp->wasted) * ((int64_t)1 << sp->wasted);
            if (v > lim - 1) v = lim - 1;
            if (v < -lim) v = -lim;
            pcm[(size_t)i * ch + c] = (int32_t)v;
        }

    bw_put(&b, 0x664C6143, 32);                         /* fLaC */
    bw_put(&b, 0x00, 8); bw_put(&b, 34, 24);            /* STREAMINFO, not last */
    bw_put(&b, sp->variable ? 17 : sp->block, 16);
    bw_put(&b, sp->variable ? 4608 : sp->block, 16);
    bw_put(&b, 0, 24); bw_put(&b, 0, 24);
    bw_put(&b, sp->rate, 20); bw_put(&b, ch - 1, 3); bw_put(&b, sp->bps - 1, 5);
    bw_put(&b, sp->no_total ? 0 : sp->frames, 36);
    nxa_md5_init(&md5);
    for (size_t i = 0; i < (size_t)sp->frames * ch; i++) {
        uint8_t le[4] = { (uint8_t)pcm[i], (uint8_t)(pcm[i] >> 8), (uint8_t)(pcm[i] >> 16), (uint8_t)(pcm[i] >> 24) };
        nxa_md5_update(&md5, le, (sp->bps + 7) / 8);
    }
    {
        uint8_t d[16];
        nxa_md5_final(&md5, d);
        for (int i = 0; i < 16; i++) bw_put(&b, sp->no_md5 ? 0 : d[i], 8);
    }
    bw_put(&b, 0x04, 8); bw_put(&b, 12, 24);            /* a comment block to skip */
    bw_put(&b, 0, 32); bw_put(&b, 0, 32); bw_put(&b, 0, 32);
    bw_put(&b, 0x81, 8); bw_put(&b, 5, 24);             /* padding, last */
    bw_put(&b, 0, 32); bw_put(&b, 0, 8);

    while (pos < sp->frames) {
        uint32_t n = sp->variable ? var_sizes[frame_no % 14] : sp->block;
        const size_t start = b.bits / 8;
        int assign = 0, bs_code;
        uint64_t num = sp->variable ? pos : frame_no;
        if (n > sp->frames - pos) n = sp->frames - pos;
        if (ch == 2 && sp->stereo_modes) assign = (int)(frame_no % 4);     /* 0 independent, 1 L/S, 2 S/R, 3 M/S */

        bw_put(&b, 0x3FFE, 14); bw_put(&b, 0, 1); bw_put(&b, (uint64_t)sp->variable, 1);
        bs_code = n == 192 ? 1 : n == 576 ? 2 : n == 1152 ? 3 : n == 2304 ? 4 : n == 4608 ? 5 : n == 256 ? 8 : n == 512 ? 9 :
                  n == 1024 ? 10 : n == 2048 ? 11 : n == 4096 ? 12 : n == 8192 ? 13 : n == 16384 ? 14 : n == 32768 ? 15 :
                  n <= 256 ? 6 : 7;
        bw_put(&b, (uint64_t)bs_code, 4);
        bw_put(&b, sp->rate_in_header == 1 ? 12 : sp->rate_in_header == 2 ? 13 : sp->rate_in_header == 3 ? 14 : 0, 4);
        bw_put(&b, assign ? (uint64_t)(7 + assign) : ch - 1, 4);
        bw_put(&b, (frame_no & 1) ? 0 : sp->bps == 8 ? 1 : sp->bps == 12 ? 2 : sp->bps == 16 ? 4 : sp->bps == 20 ? 5 :
                   sp->bps == 24 ? 6 : sp->bps == 32 ? 7 : 0, 3);
        bw_put(&b, 0, 1);
        /* coded number, UTF-8 style */
        if (num < 0x80) bw_put(&b, num, 8);
        else {
            const int extra = num < 0x800 ? 1 : num < 0x10000 ? 2 : num < 0x200000 ? 3 : num < 0x4000000 ? 4 : 5;
            bw_put(&b, ((1u << (extra + 1)) - 1) << 1, extra + 2);
            bw_put(&b, num >> (6 * extra), 6 - extra);
            for (int i = extra - 1; i >= 0; i--) { bw_put(&b, 2, 2); bw_put(&b, (num >> (6 * i)) & 0x3F, 6); }
        }
        if (bs_code == 6) bw_put(&b, n - 1, 8);
        if (bs_code == 7) bw_put(&b, n - 1, 16);
        if (sp->rate_in_header == 1) bw_put(&b, sp->rate / 1000, 8);
        if (sp->rate_in_header == 2) bw_put(&b, sp->rate, 16);
        if (sp->rate_in_header == 3) bw_put(&b, sp->rate / 10, 16);
        bw_put(&b, crc8(b.p + start, b.bits / 8 - start), 8);

        for (uint32_t c = 0; c < ch; c++) {
            int bps = (int)sp->bps, kind, order, porder, constant = 1, wasted = 0;
            for (uint32_t i = 0; i < n; i++) {
                const int64_t l = pcm[(size_t)(pos + i) * ch], r = ch > 1 ? pcm[(size_t)(pos + i) * ch + 1] : 0;
                if (assign == 1) chan[i] = c == 0 ? l : l - r;
                else if (assign == 2) chan[i] = c == 0 ? l - r : r;
                else if (assign == 3) chan[i] = c == 0 ? (l + r) >> 1 : l - r;
                else chan[i] = pcm[(size_t)(pos + i) * ch + c];
            }
            if ((assign == 1 && c == 1) || (assign == 2 && c == 0) || (assign == 3 && c == 1)) bps++;
            for (uint32_t i = 1; i < n; i++) if (chan[i] != chan[0]) constant = 0;
            if (c == 0 && sp->wasted && !assign) {
                int64_t any = 0;
                for (uint32_t i = 0; i < n; i++) any |= chan[i];
                wasted = any ? sp->wasted : 0;
            }
            order = (int)((frame_no + c) % 5);
            kind = constant ? 0 : (frame_no + c) % 7 == 3 ? 1 : ((frame_no + c) % 3 == 1 && order > 0) ? 3 : 2;
            if ((uint32_t)order > n) order = 0;
            /* the partition order must divide the block and leave the first partition its warm-up */
            porder = (int)((frame_no + 2 * c) % 5);
            while (porder > 0 && ((n & ((1u << porder) - 1)) != 0 || (n >> porder) <= (uint32_t)order)) porder--;
            memcpy(chan2, chan, n * sizeof(int64_t));
            put_subframe(&b, chan2, n, bps, kind, order, porder, bps > 16 || (frame_no & 2) ? 1 : 0,
                         (frame_no % 3 == 0) ? (int)(frame_no % (1u << porder)) : -1, wasted);
        }
        bw_align(&b);
        bw_put(&b, crc16(b.p + start, b.bits / 8 - start), 16);
        pos += n;
        frame_no++;
    }
    free(chan); free(chan2);
    *pcm_out = pcm;
    *out = b.p;
    return b.bits / 8;
}

static void test_synth(void) {
    static const synth_t cases[] = {
        /* rate    ch bps frames block var modes wasted rate_hdr no_md5 no_total */
        { 8000,    1, 8,  9000,  1024, 0, 0, 0, 0, 0, 0 },
        { 8000,    2, 8,  9000,  4096, 0, 1, 2, 0, 0, 0 },
        { 44100,   2, 12, 12000, 576,  0, 1, 0, 0, 0, 0 },
        { 44100,   1, 12, 7000,  4608, 1, 0, 3, 0, 0, 0 },
        { 48000,   2, 16, 20000, 1152, 1, 1, 0, 0, 0, 0 },
        { 96000,   2, 20, 12000, 2048, 0, 1, 4, 0, 0, 0 },
        { 96000,   3, 20, 6000,  192,  0, 0, 0, 0, 0, 0 },
        { 192000,  2, 24, 10000, 4096, 1, 1, 8, 0, 0, 0 },
        { 44100,   2, 32, 9000,  1000, 0, 0, 0, 0, 0, 0 },
        { 44100,   2, 32, 9000,  4096, 1, 1, 5, 0, 0, 0 },
        { 37000,   1, 16, 5000,  256,  0, 0, 0, 1, 0, 0 },     /* rate in kHz in the header */
        { 44101,   2, 16, 5000,  512,  0, 1, 0, 2, 0, 0 },     /* rate in Hz */
        { 352800,  2, 24, 5000,  8192, 0, 1, 0, 3, 0, 0 },     /* rate in tens of Hz */
        { 22050,   8, 16, 4000,  16,   0, 0, 1, 0, 0, 0 },     /* the smallest block */
        { 22050,   1, 16, 70000, 32768, 0, 0, 0, 0, 0, 0 },
        { 22050,   1, 16, 70000, 65535, 0, 0, 0, 0, 0, 0 },    /* the largest block */
        { 16000,   2, 16, 9000,  4096, 0, 1, 0, 0, 1, 0 },     /* no MD5 stored */
        { 16000,   2, 16, 9000,  4096, 1, 1, 0, 0, 0, 1 },     /* length not stored */
        { 655350,  1, 16, 3000,  1024, 0, 0, 0, 3, 0, 0 },     /* the highest rate FLAC can carry */
    };
    int exact = 0;
    for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        const synth_t *sp = &cases[k];
        int32_t *pcm, *got;
        uint8_t *file;
        const size_t size = synth_flac(sp, &pcm, &file);
        nxaudio_decoder_t *dec = NULL;
        nxaudio_stream_info_t in;
        int64_t n;
        nxaudio_error_t err, oe;

        oe = nxaudio_decoder_open_memory(&dec, file, size);
        if (oe != NXAUDIO_SUCCESS) printf("  synthetic case %zu: open failed: %s\n", k, nxaudio_error_string(oe));
        CHECK(oe == NXAUDIO_SUCCESS);
        if (!dec) { free(pcm); free(file); continue; }
        CHECK(nxaudio_decoder_info(dec, &in) == NXAUDIO_SUCCESS);
        CHECK(in.sample_rate == sp->rate && in.channels == sp->channels && in.bits_per_sample == sp->bps);
        CHECK(in.total_frames == (sp->no_total ? 0 : sp->frames));
        got = decode_all(dec, &n, &err);
        if (err != NXAUDIO_SUCCESS || n != (int64_t)sp->frames)
            printf("  synthetic case %zu: %lld of %u frames, %s\n", k, (long long)n, sp->frames, nxaudio_error_string(err));
        CHECK(err == NXAUDIO_SUCCESS && n == (int64_t)sp->frames);
        if (n == (int64_t)sp->frames) {
            const int same = memcmp(got, pcm, (size_t)n * sp->channels * sizeof(int32_t)) == 0;
            CHECK(same);
            exact += same;
        }
        CHECK(nxaudio_decoder_verified(dec) == (sp->no_md5 ? 0 : 1));

        /* seeking, also with variable block sizes and without a stored length */
        {
            int ok = 1;
            int32_t buf[32 * 8];
            for (int t = 0; t < 40 && ok; t++) {
                const uint64_t target = rnd() % sp->frames;
                const size_t have = sp->frames - target < 32 ? (size_t)(sp->frames - target) : 32;
                if (nxaudio_decoder_seek(dec, target) != NXAUDIO_SUCCESS) { ok = 0; break; }
                if (nxaudio_decoder_read_s32(dec, buf, 32) != (int64_t)have ||
                    memcmp(buf, pcm + target * sp->channels, have * sp->channels * sizeof(int32_t)) != 0) ok = 0;
                if (!ok) printf("  synthetic case %zu: seek to %llu failed\n", k, (unsigned long long)target);
            }
            CHECK(ok);
        }
        nxaudio_decoder_close(dec);

        /* float output of deep files is clamped to [-1, 1) and scaled */
        if (sp->bps == 32 || sp->bps == 8) {
            nxaudio_pcm_t all;
            int ok = 1;
            CHECK(nxaudio_load_memory(file, size, &all) == NXAUDIO_SUCCESS);
            if (all.samples) {
                for (size_t i = 0; i < (size_t)all.frames * all.channels; i++) {
                    const float want = (float)((double)pcm[i] / (double)((int64_t)1 << (sp->bps - 1)));
                    if (all.samples[i] != want) ok = 0;
                }
                CHECK(ok);
                nxaudio_pcm_free(&all);
            }
        }
        free(got); free(pcm); free(file);
    }
    printf("  synthetic streams: %d of %zu exact (8, 12, 16, 20, 24, 32 bit)\n", exact, sizeof cases / sizeof cases[0]);
}

/* ============ damage ============ */
static void test_damage(void) {
    static const synth_t sp = { 44100, 2, 16, 20000, 1024, 0, 1, 0, 0, 0, 0 };
    int32_t *pcm, *got;
    uint8_t *file, *copy;
    const size_t size = synth_flac(&sp, &pcm, &file);
    int caught = 0, silent = 0, prefix_ok = 1;

    copy = malloc(size);
    /* one flipped bit anywhere in the audio frames */
    for (int t = 0; t < 400; t++) {
        const size_t at = 80 + rnd() % (size - 80);
        nxaudio_decoder_t *dec = NULL;
        int64_t n;
        nxaudio_error_t err;
        memcpy(copy, file, size);
        copy[at] ^= (uint8_t)(1u << (rnd() & 7));
        if (nxaudio_decoder_open_memory(&dec, copy, size) != NXAUDIO_SUCCESS) { caught++; continue; }
        got = decode_all(dec, &n, &err);
        if (err != NXAUDIO_SUCCESS) caught++;
        else if (nxaudio_decoder_verified(dec) != 1) caught++;
        else silent++;
        /* what was returned before the error is real: it is a prefix of the true samples */
        if (n > (int64_t)sp.frames || memcmp(got, pcm, (size_t)n * 2 * sizeof(int32_t)) != 0) prefix_ok = 0;
        free(got);
        nxaudio_decoder_close(dec);
    }
    printf("  400 single-bit errors: %d reported, %d not noticed\n", caught, silent);
    CHECK(silent == 0);
    CHECK(prefix_ok);

    /* a cut file: an error, and only true samples before it */
    for (size_t cut = 0; cut < size; cut += 1 + rnd() % 97) {
        nxaudio_decoder_t *dec = NULL;
        int64_t n;
        nxaudio_error_t err;
        if (nxaudio_decoder_open_memory(&dec, file, cut) != NXAUDIO_SUCCESS) continue;
        got = decode_all(dec, &n, &err);
        if (err == NXAUDIO_SUCCESS) silent++;
        if (n >= (int64_t)sp.frames || memcmp(got, pcm, (size_t)n * 2 * sizeof(int32_t)) != 0) prefix_ok = 0;
        free(got);
        nxaudio_decoder_close(dec);
    }
    CHECK(silent == 0);                                         /* every cut was reported */
    CHECK(prefix_ok);
    free(copy); free(pcm); free(file);

    /* front end */
    {
        nxaudio_decoder_t *dec = (nxaudio_decoder_t *)1;
        nxaudio_pcm_t pcm2;
        nxaudio_stream_info_t in;
        float fl[4];
        CHECK(nxaudio_decoder_open_memory(&dec, "fLaC", 4) != NXAUDIO_SUCCESS && dec == NULL);
        CHECK(nxaudio_decoder_open_memory(&dec, NULL, 4) == NXAUDIO_ERROR_INVALID);
        CHECK(nxaudio_decoder_open_memory(NULL, "x", 1) == NXAUDIO_ERROR_INVALID);
        CHECK(nxaudio_decoder_open_memory(&dec, "", 0) != NXAUDIO_SUCCESS);
        CHECK(nxaudio_decoder_open_file(&dec, "/nonexistent/x.flac") == NXAUDIO_ERROR_IO);
        CHECK(nxaudio_decoder_open_file(&dec, NULL) == NXAUDIO_ERROR_INVALID);
        CHECK(nxaudio_decoder_open(&dec, NULL) == NXAUDIO_ERROR_INVALID);
        CHECK(nxaudio_decoder_open_file(&dec, DATA "vorbis_unsupported.ogg") == NXAUDIO_ERROR_UNSUPPORTED && dec == NULL);
        CHECK(nxaudio_decoder_open_file(&dec, DATA "expected.txt") == NXAUDIO_ERROR_FORMAT && dec == NULL);
        CHECK(nxaudio_load_file(DATA "vorbis_unsupported.ogg", &pcm2) == NXAUDIO_ERROR_UNSUPPORTED && pcm2.samples == NULL);
        CHECK(nxaudio_load_file(NULL, &pcm2) == NXAUDIO_ERROR_INVALID);
        CHECK(nxaudio_load_memory("RIFF", 4, NULL) == NXAUDIO_ERROR_INVALID);
        CHECK(nxaudio_decoder_info(NULL, &in) == NXAUDIO_ERROR_INVALID);
        CHECK(nxaudio_decoder_read(NULL, fl, 1) == NXAUDIO_ERROR_INVALID);
        CHECK(nxaudio_decoder_seek(NULL, 0) == NXAUDIO_ERROR_INVALID);
        CHECK(nxaudio_decoder_tell(NULL) == 0 && nxaudio_decoder_verified(NULL) == 0);
        nxaudio_decoder_close(NULL);
        nxaudio_pcm_free(NULL);
        CHECK(nxaudio_decoder_open_file(&dec, DATA "f16_mono_8k_l0.flac") == NXAUDIO_SUCCESS);
        if (dec) {
            CHECK(nxaudio_decoder_read(dec, NULL, 1) == NXAUDIO_ERROR_INVALID);
            CHECK(nxaudio_decoder_read(dec, fl, 0) == 0);
            CHECK(nxaudio_decoder_info(dec, NULL) == NXAUDIO_ERROR_INVALID);
            nxaudio_decoder_close(dec);
        }
    }
}

int main(void) {
    nxa_alloc_stats_t st;
    test_fixtures();
    test_synth();
    test_damage();
    nxa_alloc_get_stats(&st);
    CHECK(st.live_blocks == 0 && st.live_bytes == 0);
    printf("nxaudio_flac_test: %d checks, %d failed -> %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    printf("RESULT: %s\n", g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
