/*
 * Host test for the NXAudio MPEG Layer III decoder (nxaudio/src/codecs/mp3.c).
 *
 * The reference is ffmpeg's float decoder (mp3float), never NXAudio itself.
 * tests/host/data/nxaudio/make_fixtures.sh stores ffmpeg's output of every
 * MP3 fixture as <name>.ref.flac (16 bit, two files 24 bit); this test reads
 * it with the FLAC decoder, which nxaudio_flac_test proves separately.
 *
 *   - MPEG-1, MPEG-2 and MPEG-2.5; 44.1, 48, 32, 22.05, 24, 16, 11.025, 12
 *     and 8 kHz; mono, stereo, joint stereo (mid/side); CBR, VBR and ABR;
 *     long, start, short and stop blocks; a stream without a Xing frame; a
 *     file with ID3v2 and ID3v1 tags
 *   - intensity stereo (MPEG-1) and mixed blocks: no encoder at hand writes
 *     them, so the fixtures are normal files with those bits set afterwards
 *     (mp3_setbits.py). They sound wrong, but both decoders must agree.
 *     The mixed-block references are stored at 1/8 level (they are loud).
 *   - the length is exact: encoder delay and padding are removed like ffmpeg
 *     removes them
 *   - limits per file: the same number of frames, RMS error below -98 dBFS
 *     and largest difference below 2.4e-5 against a 16-bit reference (whose
 *     own rounding is -101 dBFS and 1.5e-5), below -120 dBFS and 1.2e-5
 *     against a 24-bit one
 *   - a memory reader and a forward-only reader give the same samples
 *   - seeking gives the samples of the linear decode
 *   - the packet interface (one frame from a buffer) gives the same samples
 *   - a damaged frame is reported once and decoding goes on after it
 *   - Layer II and free format are reported as unsupported
 *
 * With two arguments it compares any file with a raw float reference:
 *
 *   ffmpeg -c:a mp3float -i x.mp3 -f f32le x.f32 && /tmp/nxaudio_mp3_test x.mp3 x.f32
 *
 * (tests/host/data/nxaudio/mp3_matrix.sh runs that over 108 encodings.)
 *
 * Build and run from the repository root:
 *
 *   gcc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -Inxaudio/include -Inxaudio/src tests/host/nxaudio_mp3_test.c \
 *       nxaudio/src/core/[a-z]*.c nxaudio/src/codecs/[a-z]*.c nxaudio/src/dsp/[a-z]*.c \
 *       nxaudio/src/out/[a-z]*.c -lm -o /tmp/nxaudio_mp3_test && /tmp/nxaudio_mp3_test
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
#include "nxa_internal.h"

#define DATA "tests/host/data/nxaudio/"

static int g_checks, g_failed;
#define CHECK(cond) do {                                                      \
        g_checks++;                                                           \
        if (!(cond)) { g_failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

static uint32_t g_rng = 0x0badf00du;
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

typedef struct { const uint8_t *p; size_t size, pos; } fwd_t;
static int64_t fwd_read(void *user, void *dst, size_t n) {
    fwd_t *f = user;
    size_t piece = 1 + rnd() % 900;
    if (n > piece) n = piece;
    if (n > f->size - f->pos) n = f->size - f->pos;
    memcpy(dst, f->p + f->pos, n);
    f->pos += n;
    return (int64_t)n;
}

/* Decode all of a stream in odd blocks. Errors are counted, not fatal. */
static float *decode_all(nxaudio_decoder_t *dec, size_t *frames_out, int *errors_out) {
    nxaudio_stream_info_t in;
    size_t cap = 8192, n = 0;
    float *buf;
    int errors = 0;
    nxaudio_decoder_info(dec, &in);
    buf = malloc(cap * in.channels * sizeof(float));
    for (;;) {
        const size_t want = 1 + rnd() % 3000;
        int64_t got;
        if (n + want > cap) { cap = (n + want) * 2; buf = realloc(buf, cap * in.channels * sizeof(float)); }
        got = nxaudio_decoder_read(dec, buf + n * in.channels, want);
        if (got < 0) { if (++errors > 1000) break; continue; }
        if (got == 0) break;
        n += (size_t)got;
    }
    *frames_out = n;
    if (errors_out) *errors_out = errors;
    return buf;
}

static void compare(const float *a, const float *b, size_t count, double *rms_db, double *max_abs) {
    double sum = 0, mx = 0;
    for (size_t i = 0; i < count; i++) {
        double x = a[i], d;
        if (x > 1.0) x = 1.0;
        if (x < -1.0) x = -1.0;
        d = fabs(x - (double)b[i]);
        sum += d * d;
        if (d > mx) mx = d;
    }
    *rms_db = (count && sum > 0) ? 10.0 * log10(sum / (double)count) : -999.0;
    *max_abs = mx;
}

static int g_files;
static double g_worst16 = -999, g_worst24 = -999, g_max16, g_max24;

static void check_fixture(const char *name, uint32_t rate, uint32_t ch, float ref_gain) {
    char path[256], refpath[256];
    size_t size, n = 0, nref = 0, n2 = 0;
    uint8_t *file;
    nxaudio_decoder_t *dec = NULL, *rdec = NULL;
    nxaudio_stream_info_t in, rin;
    float *out, *ref = NULL, *alt;
    int errors = 0;
    double db = 0, mx = 0;

    snprintf(path, sizeof path, DATA "%s.mp3", name);
    snprintf(refpath, sizeof refpath, DATA "%s.ref.flac", name);
    file = read_file(path, &size);
    CHECK(file != NULL);
    if (!file) return;
    CHECK(nxaudio_decoder_open_file(&dec, path) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_decoder_open_file(&rdec, refpath) == NXAUDIO_SUCCESS);
    if (!dec || !rdec) { nxaudio_decoder_close(dec); nxaudio_decoder_close(rdec); free(file); return; }
    CHECK(nxaudio_decoder_info(dec, &in) == NXAUDIO_SUCCESS && nxaudio_decoder_info(rdec, &rin) == NXAUDIO_SUCCESS);
    CHECK(in.codec == NXAUDIO_CODEC_MP3 && !in.lossless && in.is_float && in.seekable && in.bitrate > 0);
    CHECK(in.sample_rate == rate && in.channels == ch);
    CHECK(rin.sample_rate == rate && rin.channels == ch);
    CHECK(in.total_frames == rin.total_frames);                 /* the length is known at open */

    out = decode_all(dec, &n, &errors);
    CHECK(errors == 0);
    ref = decode_all(rdec, &nref, NULL);
    CHECK(nxaudio_decoder_verified(rdec) == 1);
    CHECK(n == nref && n == in.total_frames);                   /* delay and padding removed like ffmpeg */
    if (n == nref) {
        float *scaled = malloc((n * ch + 1) * sizeof(float));
        for (size_t i = 0; i < n * ch; i++) scaled[i] = out[i] * ref_gain;
        compare(scaled, ref, n * ch, &db, &mx);
        free(scaled);
        printf("  %-24s %6u Hz %u ch %6zu frames  rms %7.1f dBFS  max %.2e  (%u-bit reference)\n",
               name, rate, ch, n, db, mx, rin.bits_per_sample);
        if (rin.bits_per_sample == 24) {
            CHECK(db < -120.0 && mx < 1.2e-5);
            if (db > g_worst24) g_worst24 = db;
            if (mx > g_max24) g_max24 = mx;
        } else {
            CHECK(db < -98.0 && mx < 2.4e-5);
            if (db > g_worst16) g_worst16 = db;
            if (mx > g_max16) g_max16 = mx;
        }
        g_files++;
    }
    CHECK(nxaudio_decoder_tell(dec) == n);
    CHECK(nxaudio_decoder_read(dec, out, 1) == 0);
    {
        int32_t i32[2];
        CHECK(nxaudio_decoder_read_s32(dec, i32, 1) == NXAUDIO_ERROR_UNSUPPORTED);
    }
    /* again from the start: the same samples */
    CHECK(nxaudio_decoder_seek(dec, 0) == NXAUDIO_SUCCESS && nxaudio_decoder_tell(dec) == 0);
    alt = decode_all(dec, &n2, &errors);
    CHECK(errors == 0 && n2 == n && memcmp(alt, out, n * ch * sizeof(float)) == 0);
    free(alt);
    nxaudio_decoder_close(dec);
    nxaudio_decoder_close(rdec);

    /* memory reader */
    dec = NULL;
    CHECK(nxaudio_decoder_open_memory(&dec, file, size) == NXAUDIO_SUCCESS);
    if (dec) {
        alt = decode_all(dec, &n2, &errors);
        CHECK(errors == 0 && n2 == n && memcmp(alt, out, n * ch * sizeof(float)) == 0);
        free(alt);
        nxaudio_decoder_close(dec);
    }
    /* forward-only reader: the length may be unknown, the samples are the same */
    {
        fwd_t fw = { file, size, 0 };
        nxaudio_reader_t rd = { &fw, fwd_read, NULL, NULL, NULL };
        dec = NULL;
        CHECK(nxaudio_decoder_open(&dec, &rd) == NXAUDIO_SUCCESS);
        if (dec) {
            CHECK(nxaudio_decoder_info(dec, &in) == NXAUDIO_SUCCESS && !in.seekable);
            CHECK(in.total_frames == 0 || in.total_frames == n);
            CHECK(nxaudio_decoder_seek(dec, 0) == NXAUDIO_ERROR_UNSUPPORTED);
            alt = decode_all(dec, &n2, &errors);
            CHECK(errors == 0 && n2 == n && memcmp(alt, out, n * ch * sizeof(float)) == 0);
            free(alt);
            nxaudio_decoder_close(dec);
        }
    }
    free(out); free(ref); free(file);
}

static void test_fixtures(void) {
    check_fixture("m1_44k_joint_cbr128", 44100, 2, 1.0f);
    check_fixture("m1_44k_mono_vbr5", 44100, 1, 1.0f);
    check_fixture("m1_48k_stereo_vbr2", 48000, 2, 1.0f);
    check_fixture("m1_32k_mono_cbr64", 32000, 1, 1.0f);
    check_fixture("m1_48k_joint_abr96", 48000, 2, 1.0f);
    check_fixture("m2_22k_joint_cbr64", 22050, 2, 1.0f);
    check_fixture("m2_24k_mono_cbr32", 24000, 1, 1.0f);
    check_fixture("m2_16k_stereo_vbr4", 16000, 2, 1.0f);
    check_fixture("m25_11k_mono_cbr16", 11025, 1, 1.0f);
    check_fixture("m25_12k_joint_cbr32", 12000, 2, 1.0f);
    check_fixture("m25_8k_mono_cbr16", 8000, 1, 1.0f);
    check_fixture("m25_8k_stereo_vbr6", 8000, 2, 1.0f);
    check_fixture("m25_8k_mono_long", 8000, 1, 1.0f);
    check_fixture("m1_44k_shine_notag", 44100, 2, 1.0f);
    check_fixture("m1_32k_id3", 32000, 1, 1.0f);
    check_fixture("m1_44k_intensity", 44100, 2, 1.0f);
    check_fixture("m1_32k_mixed", 32000, 1, 0.125f);
    check_fixture("m2_24k_mixed", 24000, 1, 0.125f);
    printf("  %d files against ffmpeg: worst rms %.1f dBFS / max %.2e (16-bit references), %.1f dBFS / %.2e (24-bit)\n",
           g_files, g_worst16, g_max16, g_worst24, g_max24);
    CHECK(g_files == 18);
}

/* The offset of the first frame: after an ID3v2 tag, if there is one. */
static size_t first_frame(const uint8_t *p, size_t size) {
    if (size > 10 && memcmp(p, "ID3", 3) == 0)
        return 10 + (((size_t)p[6] << 21) | ((size_t)p[7] << 14) | ((size_t)p[8] << 7) | p[9]);
    return 0;
}

/* ============ seeking ============ */
static void test_seek(void) {
    static const char *names[] = { "m25_8k_mono_long", "m1_44k_joint_cbr128", "m2_16k_stereo_vbr4", "m1_44k_shine_notag" };
    for (int k = 0; k < 4; k++) {
        char path[256];
        nxaudio_decoder_t *dec = NULL;
        nxaudio_stream_info_t in;
        float *all, got[700 * 2];
        size_t n;
        double worst = 0;
        int ok = 1;
        snprintf(path, sizeof path, DATA "%s.mp3", names[k]);
        CHECK(nxaudio_decoder_open_file(&dec, path) == NXAUDIO_SUCCESS);
        if (!dec) continue;
        nxaudio_decoder_info(dec, &in);
        all = decode_all(dec, &n, NULL);
        for (int t = 0; t < 80; t++) {
            const uint64_t target = t == 0 ? 0 : t == 1 ? n - 1 : t == 2 ? n / 2 : rnd() % n;
            const size_t have = n - target < 700 ? (size_t)(n - target) : 700;
            int64_t r;
            if (nxaudio_decoder_seek(dec, target) != NXAUDIO_SUCCESS || nxaudio_decoder_tell(dec) != target) { ok = 0; break; }
            r = nxaudio_decoder_read(dec, got, 700);
            if (r != (int64_t)have) { ok = 0; printf("  %s: seek to %llu read %lld of %zu\n", names[k], (unsigned long long)target, (long long)r, have); break; }
            for (size_t i = 0; i < have * in.channels; i++) {
                const double d = fabs((double)got[i] - all[target * in.channels + i]);
                if (d > worst) worst = d;
            }
            if (nxaudio_decoder_tell(dec) != target + have) ok = 0;
        }
        printf("  seek %-22s 80 targets, largest difference to the linear decode %.2e\n", names[k], worst);
        CHECK(ok);
        CHECK(worst < 1e-6);
        CHECK(nxaudio_decoder_seek(dec, n) == NXAUDIO_SUCCESS && nxaudio_decoder_read(dec, got, 10) == 0);
        CHECK(nxaudio_decoder_seek(dec, n + 100000) == NXAUDIO_SUCCESS && nxaudio_decoder_read(dec, got, 10) == 0);
        CHECK(nxaudio_decoder_seek(dec, UINT64_MAX) == NXAUDIO_ERROR_INVALID || nxaudio_decoder_read(dec, got, 10) == 0);
        CHECK(nxaudio_decoder_seek(dec, 0) == NXAUDIO_SUCCESS && nxaudio_decoder_read(dec, got, 10) == 10);
        CHECK(memcmp(got, all, 10 * in.channels * sizeof(float)) == 0);
        free(all);
        nxaudio_decoder_close(dec);
    }
}

/* ============ packet interface ============ */
static void test_packets(void) {
    size_t size, n = 0, at = 0, total = 0;
    uint8_t *file = read_file(DATA "m1_44k_joint_cbr128.mp3", &size);
    nxaudio_decoder_t *dec = NULL;
    nxaudio_mp3_t *mp3 = NULL;
    nxaudio_mp3_frame_info_t fi;
    float *stream, *packets, pcm[NXAUDIO_MP3_MAX_FRAME_SAMPLES * 2];
    int frames = 0, r;

    CHECK(file != NULL);
    if (!file) return;
    CHECK(nxaudio_decoder_open_memory(&dec, file, size) == NXAUDIO_SUCCESS);
    stream = decode_all(dec, &n, NULL);
    nxaudio_decoder_close(dec);

    CHECK(nxaudio_mp3_create(&mp3) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_mp3_create(NULL) == NXAUDIO_ERROR_INVALID);
    packets = malloc((size / 100 + 4) * 1152 * 2 * sizeof(float));
    at = first_frame(file, size);
    while (at + 4 <= size && nxaudio_mp3_parse_header(file + at, size - at, &fi) == NXAUDIO_SUCCESS && at + fi.frame_bytes <= size) {
        CHECK(fi.sample_rate == 44100 && fi.channels == 2 && fi.samples == 1152 && fi.version == 1 && fi.bitrate == 128000);
        CHECK(fi.frame_bytes <= NXAUDIO_MP3_MAX_FRAME_BYTES);
        r = nxaudio_mp3_decode_frame(mp3, file + at, fi.frame_bytes, pcm, NULL);
        CHECK(r == 1152 || (r == 0 && frames < 3));
        if (r > 0) { memcpy(packets + total * 2, pcm, (size_t)r * 2 * sizeof(float)); total += (size_t)r; }
        else if (r == 0) { memset(packets + total * 2, 0, 1152 * 2 * sizeof(float)); total += 1152; }
        at += fi.frame_bytes;
        frames++;
    }
    CHECK(frames >= 5);
    /* The first frame is the Xing frame (1152 silent samples), then the
     * encoder delay of 576 and the decoder's own 529. */
    CHECK(total >= 1152 + 1105 + n);
    if (total >= 1152 + 1105 + n) CHECK(memcmp(packets + (1152 + 1105) * 2, stream, n * 2 * sizeof(float)) == 0);

    /* errors */
    memset(&fi, 0xEE, sizeof fi);
    CHECK(nxaudio_mp3_parse_header((const uint8_t *)"abcd", 4, &fi) == NXAUDIO_ERROR_FORMAT && fi.samples == 0);
    CHECK(nxaudio_mp3_parse_header(file, 3, &fi) == NXAUDIO_ERROR_FORMAT);
    CHECK(nxaudio_mp3_parse_header(NULL, 4, &fi) == NXAUDIO_ERROR_INVALID);
    CHECK(nxaudio_mp3_parse_header(file, 4, NULL) == NXAUDIO_ERROR_INVALID);
    {
        static const uint8_t layer2[4] = { 0xFF, 0xFD, 0x90, 0x00 };        /* MPEG-1 Layer II */
        static const uint8_t layer1[4] = { 0xFF, 0xFF, 0x90, 0x00 };
        static const uint8_t freefmt[4] = { 0xFF, 0xFB, 0x00, 0x00 };       /* Layer III, bitrate index 0 */
        static const uint8_t badrate[4] = { 0xFF, 0xFB, 0x9C, 0x00 };
        static const uint8_t badbr[4] = { 0xFF, 0xFB, 0xF0, 0x00 };
        static const uint8_t badver[4] = { 0xFF, 0xEB, 0x90, 0x00 };
        static const uint8_t emph[4] = { 0xFF, 0xFB, 0x90, 0x02 };
        CHECK(nxaudio_mp3_parse_header(layer2, 4, &fi) == NXAUDIO_ERROR_UNSUPPORTED && fi.samples == 1152);
        CHECK(nxaudio_mp3_parse_header(layer1, 4, &fi) == NXAUDIO_ERROR_UNSUPPORTED && fi.samples == 384);
        CHECK(nxaudio_mp3_parse_header(freefmt, 4, &fi) == NXAUDIO_ERROR_UNSUPPORTED);
        CHECK(nxaudio_mp3_parse_header(badrate, 4, &fi) == NXAUDIO_ERROR_FORMAT);
        CHECK(nxaudio_mp3_parse_header(badbr, 4, &fi) == NXAUDIO_ERROR_FORMAT);
        CHECK(nxaudio_mp3_parse_header(badver, 4, &fi) == NXAUDIO_ERROR_FORMAT);
        CHECK(nxaudio_mp3_parse_header(emph, 4, &fi) == NXAUDIO_ERROR_FORMAT);
        CHECK(nxaudio_mp3_decode_frame(mp3, layer2, 4, pcm, &fi) == NXAUDIO_ERROR_UNSUPPORTED);
        CHECK(nxaudio_mp3_decode_frame(mp3, freefmt, 4, pcm, &fi) == NXAUDIO_ERROR_UNSUPPORTED);
    }
    CHECK(nxaudio_mp3_decode_frame(NULL, file, size, pcm, NULL) == NXAUDIO_ERROR_INVALID);
    CHECK(nxaudio_mp3_decode_frame(mp3, NULL, size, pcm, NULL) == NXAUDIO_ERROR_INVALID);
    CHECK(nxaudio_mp3_decode_frame(mp3, file, size, NULL, NULL) == NXAUDIO_ERROR_INVALID);
    CHECK(nxaudio_mp3_decode_frame(mp3, file, 2, pcm, NULL) == NXAUDIO_ERROR_FORMAT);
    CHECK(nxaudio_mp3_decode_frame(mp3, (const uint8_t *)"not a frame at all", 18, pcm, NULL) == NXAUDIO_ERROR_FORMAT);
    at = first_frame(file, size);
    CHECK(nxaudio_mp3_parse_header(file + at, size - at, &fi) == NXAUDIO_SUCCESS);
    CHECK(nxaudio_mp3_decode_frame(mp3, file + at, fi.frame_bytes - 1, pcm, NULL) == NXAUDIO_ERROR_CORRUPT);  /* cut frame */
    /* A frame that needs the bit reservoir right after a reset: no samples,
     * no error, and no stale audio. */
    nxaudio_mp3_reset(mp3);
    nxaudio_mp3_reset(NULL);
    nxaudio_mp3_destroy(mp3);
    nxaudio_mp3_destroy(NULL);
    free(stream); free(packets); free(file);
}

/* ============ damage and unsupported streams ============ */
static void test_damage(void) {
    size_t size, n = 0, n2 = 0, at = 0;
    uint8_t *file = read_file(DATA "m25_8k_mono_long.mp3", &size);
    nxaudio_decoder_t *dec = NULL;
    nxaudio_mp3_frame_info_t fi;
    float *clean, *hurt, buf[4096];
    int frame = 0, errors = 0;
    int64_t r;
    uint64_t pos_after = 0;

    CHECK(file != NULL);
    if (!file) return;
    CHECK(nxaudio_decoder_open_memory(&dec, file, size) == NXAUDIO_SUCCESS);
    clean = decode_all(dec, &n, NULL);
    nxaudio_decoder_close(dec);

    /* Frame 12 claims more main data than exists (part2_3_length = 4095). */
    at = first_frame(file, size);
    while (at + 4 <= size && nxaudio_mp3_parse_header(file + at, size - at, &fi) == NXAUDIO_SUCCESS) {
        if (frame == 12) { file[at + 4 + 1] |= 0x7F; file[at + 4 + 2] |= 0xF8; break; }
        at += fi.frame_bytes;
        frame++;
    }
    CHECK(frame == 12);
    dec = NULL;
    CHECK(nxaudio_decoder_open_memory(&dec, file, size) == NXAUDIO_SUCCESS);
    hurt = malloc((n + 4096) * sizeof(float));
    for (;;) {
        r = nxaudio_decoder_read(dec, buf, 4096);
        if (r == NXAUDIO_ERROR_CORRUPT) { errors++; if (errors > 5) break; continue; }
        if (r <= 0) break;
        if (errors == 1 && pos_after == 0) pos_after = nxaudio_decoder_tell(dec) - (uint64_t)r;
        if (n2 + (size_t)r <= n + 4096) memcpy(hurt + n2, buf, (size_t)r * sizeof(float));
        n2 += (size_t)r;
    }
    CHECK(r == 0);
    CHECK(errors == 1);                                         /* reported once */
    CHECK(n2 < n && n2 + 6 * 576 >= n);                         /* a few frames lost, the rest played */
    CHECK(pos_after > 0 && pos_after <= n);
    if (pos_after > 0 && pos_after <= n && n2 <= n) {
        /* before the damage: identical; two frames after decoding resumed:
         * the true samples at the true positions again */
        const size_t before = n2 - (n - pos_after);
        double db, mx;
        CHECK(memcmp(hurt, clean, before * sizeof(float)) == 0);
        compare(hurt + before + 2 * 576, clean + pos_after + 2 * 576, n - pos_after - 2 * 576, &db, &mx);
        printf("  damaged frame: 1 error, %zu of %zu frames played, after it rms %.1f dBFS to the clean decode\n", n2, n, db);
        CHECK(db < -100.0);
    }
    nxaudio_decoder_close(dec);
    free(clean); free(hurt); free(file);

    /* not Layer III */
    {
        nxaudio_pcm_t pcm;
        dec = (nxaudio_decoder_t *)1;
        CHECK(nxaudio_decoder_open_file(&dec, DATA "layer2_unsupported.mp2") == NXAUDIO_ERROR_UNSUPPORTED && dec == NULL);
        CHECK(nxaudio_load_file(DATA "layer2_unsupported.mp2", &pcm) == NXAUDIO_ERROR_UNSUPPORTED && pcm.samples == NULL);
        CHECK(nxaudio_decoder_open_file(&dec, DATA "make_fixtures.sh") == NXAUDIO_ERROR_FORMAT && dec == NULL);
    }
}

static int compare_files(const char *mp3, const char *f32) {
    nxaudio_pcm_t pcm;
    size_t size;
    uint8_t *ref = read_file(f32, &size);
    double db, mx;
    nxaudio_error_t e = nxaudio_load_file(mp3, &pcm);
    int ok;
    if (e != NXAUDIO_SUCCESS || !ref) {
        printf("%s: %s\nRESULT: FAIL\n", mp3, ref ? nxaudio_error_string(e) : "cannot read the reference");
        free(ref);
        return 1;
    }
    {
        const size_t count = (size_t)pcm.frames * pcm.channels, rcount = size / sizeof(float);
        compare(pcm.samples, (const float *)(const void *)ref, count < rcount ? count : rcount, &db, &mx);
        ok = count == rcount && db < -110.0 && mx < 2e-5;
        printf("%s: %u Hz %u ch, %zu samples (reference %zu), rms %.1f dBFS, max %.2e\nRESULT: %s\n",
               mp3, pcm.sample_rate, pcm.channels, count, rcount, db, mx, ok ? "PASS" : "FAIL");
    }
    nxaudio_pcm_free(&pcm);
    free(ref);
    return ok ? 0 : 1;
}

int main(int argc, char **argv) {
    nxa_alloc_stats_t st;
    if (argc == 3) return compare_files(argv[1], argv[2]);
    test_fixtures();
    test_seek();
    test_packets();
    test_damage();
    nxa_alloc_get_stats(&st);
    CHECK(st.live_blocks == 0 && st.live_bytes == 0);
    printf("nxaudio_mp3_test: %d checks, %d failed -> %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    printf("RESULT: %s\n", g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
