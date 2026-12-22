/*
 * Hostile-input test for NXAudio: damaged and cut files must end in an
 * error or in fewer samples, never in a crash, a hang, a leak, a read or
 * write outside a buffer, or an allocation that grows with what the file
 * claims instead of what it holds.
 *
 * For small files of each format (FLAC, MP3, WAV, AIFF, AIFF-C):
 *   - cut at every byte length
 *   - 1000 to 3000 random mutants each (bit flips, byte runs, copied and removed ranges;
 *     half of them near the start, where the headers are)
 * Every case is opened, read to the end, seeked and read again, loaded
 * whole, and played through a mixer voice. After every case the library's
 * allocation counter must be back at zero and its peak below 12 MiB.
 * The MP3 packet interface gets 30000 hostile frames (random bytes behind a
 * valid header, real frames with random main data, real frames with
 * flipped bits).
 *
 * Run it with the sanitizers; that is what catches the memory errors:
 *
 *   gcc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -Inxaudio/include -Inxaudio/src tests/host/nxaudio_hostile_test.c \
 *       nxaudio/src/core/[a-z]*.c nxaudio/src/codecs/[a-z]*.c nxaudio/src/dsp/[a-z]*.c \
 *       nxaudio/src/out/[a-z]*.c -lm -o /tmp/nxaudio_hostile_test && /tmp/nxaudio_hostile_test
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
#define PEAK_LIMIT ((size_t)12 << 20)
#define FRAME_LIMIT 4000000u            /* no test file holds more than a few thousand frames */

static int g_checks, g_failed;
#define CHECK(cond) do {                                                      \
        g_checks++;                                                           \
        if (!(cond)) { g_failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

static uint32_t g_rng = 0x5eed1234u;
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
    if (n > f->size - f->pos) n = f->size - f->pos;
    memcpy(dst, f->p + f->pos, n);
    f->pos += n;
    return (int64_t)n;
}

static struct { long opened, refused, errors, frames, hangs, bad_values, leaks; size_t peak; } g;
static float g_buf[2048 * NXAUDIO_MAX_CHANNELS];

/* Read a decoder to its end. Returns the frames it gave. */
static uint64_t drain(nxaudio_decoder_t *dec, uint32_t ch) {
    uint64_t total = 0;
    int errors = 0;
    for (long guard = 0; guard < 200000; guard++) {
        const int64_t r = nxaudio_decoder_read(dec, g_buf, 1 + rnd() % 2048);
        /* MP3 goes on behind a damaged frame; other errors repeat. */
        if (r < 0) { g.errors++; if (++errors > 64) return total; continue; }
        if (r == 0) return total;
        errors = 0;
        for (int64_t i = 0; i < r * (int64_t)ch; i++) if (!(g_buf[i] == g_buf[i])) g.bad_values++;   /* NaN */
        total += (uint64_t)r;
        if (total > FRAME_LIMIT) break;
    }
    g.hangs++;
    return total;
}

static void one_case(const uint8_t *data, size_t size, int forward_only) {
    nxaudio_decoder_t *dec = NULL;
    nxaudio_stream_info_t in;
    nxaudio_pcm_t pcm;
    nxa_alloc_stats_t st;
    nxaudio_error_t e;
    fwd_t fw = { data, size, 0 };
    nxaudio_reader_t rd = { &fw, fwd_read, NULL, NULL, NULL };

    nxa_alloc_reset_peak();
    e = forward_only ? nxaudio_decoder_open(&dec, &rd) : nxaudio_decoder_open_memory(&dec, data, size);
    if (e != NXAUDIO_SUCCESS) {
        g.refused++;
        if (dec != NULL) g.bad_values++;
    } else {
        g.opened++;
        if (nxaudio_decoder_info(dec, &in) != NXAUDIO_SUCCESS || in.channels < 1 || in.channels > NXAUDIO_MAX_CHANNELS ||
            in.sample_rate < 1 || in.sample_rate > NXAUDIO_MAX_SAMPLE_RATE) {
            g.bad_values++;
        } else {
            g.frames += (long)drain(dec, in.channels);
            if (!forward_only) {
                /* seek around, also past the end, and read again */
                for (int t = 0; t < 4; t++) {
                    const uint64_t target = t == 3 ? UINT64_MAX / 2 : rnd() % 6000;
                    if (nxaudio_decoder_seek(dec, target) == NXAUDIO_SUCCESS) {
                        const int64_t r = nxaudio_decoder_read(dec, g_buf, 700);
                        if (r > 700) g.bad_values++;
                    }
                }
                if ((rnd() & 3) == 0 && nxaudio_decoder_seek(dec, 0) == NXAUDIO_SUCCESS) (void)drain(dec, in.channels);
            }
        }
        nxaudio_decoder_close(dec);
    }

    if (!forward_only) {
        /* whole-file load */
        e = nxaudio_load_memory(data, size, &pcm);
        if (e == NXAUDIO_SUCCESS) {
            if (!pcm.samples || pcm.frames == 0 || pcm.frames > FRAME_LIMIT) g.bad_values++;
            nxaudio_pcm_free(&pcm);
        } else if (pcm.samples != NULL) {
            g.bad_values++;
        }
        /* through the mixer, resampled */
        if ((rnd() & 3) == 0 && nxaudio_decoder_open_memory(&dec, data, size) == NXAUDIO_SUCCESS) {
            nxaudio_mixer_config_t mc = { 48000, 2, 4 };
            nxaudio_mixer_t *m = NULL;
            if (nxaudio_mixer_create(&m, &mc) == NXAUDIO_SUCCESS) {
                const nxaudio_voice_t v = nxaudio_mixer_add_decoder(m, dec, 1);
                if (v >= 0) {
                    (void)nxaudio_voice_play(m, v);
                    for (int k = 0; k < 40; k++) {
                        if (nxaudio_mixer_render(m, g_buf, 1024) != NXAUDIO_SUCCESS) g.bad_values++;
                        for (int i = 0; i < 2048; i++) if (!(g_buf[i] >= -1.0f && g_buf[i] <= 1.0f)) g.bad_values++;
                    }
                } else {
                    nxaudio_decoder_close(dec);
                }
                nxaudio_mixer_destroy(m);
            } else {
                nxaudio_decoder_close(dec);
            }
        }
    }

    nxa_alloc_get_stats(&st);
    if (st.live_blocks != 0 || st.live_bytes != 0) g.leaks++;
    if (st.peak_bytes > g.peak) g.peak = st.peak_bytes;
}

static void mutate(uint8_t *d, size_t *size, size_t cap, const uint8_t *orig, size_t osize) {
    const int kinds = 1 + (int)(rnd() % 3);
    memcpy(d, orig, osize);
    *size = osize;
    for (int k = 0; k < kinds; k++) {
        const size_t span = (rnd() & 1) ? (*size < 96 ? *size : 96) : *size;     /* half of them in the headers */
        const size_t at = span ? rnd() % span : 0;
        switch (rnd() % 7) {
        case 0: d[at] ^= (uint8_t)(1u << (rnd() & 7)); break;
        case 1: d[at] = (uint8_t)rnd(); break;
        case 2: d[at] = (rnd() & 1) ? 0xFF : 0x00; break;
        case 3: {   /* a run of one value */
            size_t n = 1 + rnd() % 16;
            const uint8_t v = (uint8_t)((rnd() & 1) ? 0xFF : rnd());
            for (size_t i = at; i < *size && n; i++, n--) d[i] = v;
            break;
        }
        case 4: {   /* random bytes */
            size_t n = 1 + rnd() % 8;
            for (size_t i = at; i < *size && n; i++, n--) d[i] = (uint8_t)rnd();
            break;
        }
        case 5: {   /* remove a range */
            size_t n = 1 + rnd() % 64;
            if (at + n > *size) n = *size - at;
            memmove(d + at, d + at + n, *size - at - n);
            *size -= n;
            break;
        }
        default: {  /* repeat a range */
            size_t n = 1 + rnd() % 64;
            if (at + n > *size) n = *size - at;
            if (*size + n <= cap) {
                memmove(d + at + n, d + at, *size - at);
                *size += n;
            }
            break;
        }
        }
    }
}

static void attack(const char *name, int mutants) {
    char path[256];
    size_t size, msize;
    uint8_t *file, *copy;
    const long opened0 = g.opened, refused0 = g.refused, frames0 = g.frames;

    snprintf(path, sizeof path, DATA "%s", name);
    file = read_file(path, &size);
    CHECK(file != NULL);
    if (!file) return;
    copy = malloc(size + 256);

    /* every cut; the copy has no spare bytes behind it, so ASan sees any overread */
    for (size_t cut = 0; cut <= size; cut++) {
        uint8_t *exact = malloc(cut ? cut : 1);
        memcpy(exact, file, cut);
        one_case(exact, cut, 0);
        if ((cut & 7) == 0) one_case(exact, cut, 1);
        free(exact);
    }
    for (int k = 0; k < mutants; k++) {
        uint8_t *exact;
        mutate(copy, &msize, size + 256, file, size);
        exact = malloc(msize ? msize : 1);
        memcpy(exact, copy, msize);
        one_case(exact, msize, (k % 5) == 4);
        free(exact);
    }
    printf("  %-24s %5zu bytes: %zu cuts and %d mutants -> %ld opened, %ld refused, %ld frames decoded\n",
           name, size, size + 1, mutants, g.opened - opened0, g.refused - refused0, g.frames - frames0);
    free(copy);
    free(file);
}

/* The packet decoder, fed directly:
 *   - random bytes behind a real Layer III header
 *   - real frames whose main data is replaced by random bytes (the side
 *     information stays valid, so the Huffman, stereo and transform code
 *     runs on nonsense)
 *   - real frames with a few flipped bits */
static void attack_packets(void) {
    static const uint8_t headers[][4] = {
        { 0xFF, 0xFB, 0x90, 0x00 },     /* MPEG-1 128k 44.1k stereo */
        { 0xFF, 0xFB, 0x90, 0x60 },     /* joint stereo, intensity + mid/side */
        { 0xFF, 0xFB, 0x50, 0xC0 },     /* mono */
        { 0xFF, 0xFA, 0x90, 0x50 },     /* with CRC, joint, intensity */
        { 0xFF, 0xF3, 0x80, 0x60 },     /* MPEG-2 64k 22.05k joint */
        { 0xFF, 0xF3, 0x84, 0xC0 },     /* MPEG-2 24k mono */
        { 0xFF, 0xE3, 0x48, 0x50 },     /* MPEG-2.5 8k joint, intensity */
        { 0xFF, 0xE3, 0x48, 0xC0 },     /* MPEG-2.5 8k mono */
    };
    static const char *sources[] = { "m1_44k_joint_cbr128.mp3", "m1_44k_intensity.mp3", "m1_32k_mixed.mp3",
                                     "m2_22k_joint_cbr64.mp3", "m2_24k_mixed.mp3", "m25_8k_stereo_vbr6.mp3",
                                     "m25_12k_joint_cbr32.mp3", "m1_48k_stereo_vbr2.mp3" };
    enum { MAX_REAL = 256 };
    static uint8_t real[MAX_REAL][NXAUDIO_MP3_MAX_FRAME_BYTES];
    static uint32_t real_len[MAX_REAL];
    int nreal = 0;
    nxaudio_mp3_t *mp3 = NULL;
    uint8_t frame[NXAUDIO_MP3_MAX_FRAME_BYTES];
    float pcm[NXAUDIO_MP3_MAX_FRAME_SAMPLES * 2];
    long decoded = 0, failed = 0, nonfinite = 0, starved = 0;
    nxa_alloc_stats_t st;

    for (int k = 0; k < 8; k++) {
        char path[256];
        size_t size, at = 0;
        uint8_t *file;
        nxaudio_mp3_frame_info_t fi;
        snprintf(path, sizeof path, DATA "%s", sources[k]);
        file = read_file(path, &size);
        CHECK(file != NULL);
        if (!file) continue;
        if (size > 10 && memcmp(file, "ID3", 3) == 0)
            at = 10 + (((size_t)file[6] << 21) | ((size_t)file[7] << 14) | ((size_t)file[8] << 7) | file[9]);
        while (at + 4 <= size && nreal < MAX_REAL &&
               nxaudio_mp3_parse_header(file + at, size - at, &fi) == NXAUDIO_SUCCESS && at + fi.frame_bytes <= size) {
            memcpy(real[nreal], file + at, fi.frame_bytes);
            real_len[nreal++] = fi.frame_bytes;
            at += fi.frame_bytes;
        }
        free(file);
    }
    CHECK(nreal > 40);
    CHECK(nxaudio_mp3_create(&mp3) == NXAUDIO_SUCCESS);
    if (!mp3 || nreal == 0) { nxaudio_mp3_destroy(mp3); return; }

    for (int k = 0; k < 30000; k++) {
        nxaudio_mp3_frame_info_t fi;
        uint32_t len;
        int r;
        if (k % 3 == 0) {
            memcpy(frame, headers[rnd() % 8], 4);
            CHECK(nxaudio_mp3_parse_header(frame, 4, &fi) == NXAUDIO_SUCCESS && fi.frame_bytes <= sizeof frame);
            len = fi.frame_bytes;
            for (uint32_t i = 4; i < len; i++) frame[i] = (uint8_t)rnd();
        } else {
            const int pick = (int)(rnd() % (uint32_t)nreal);
            len = real_len[pick];
            memcpy(frame, real[pick], len);
            if (k % 3 == 1) {
                /* keep header and side information (at most 4 + 2 + 32 bytes) */
                const uint32_t from = 38 + rnd() % 8;
                for (uint32_t i = from; i < len; i++) frame[i] = (k & 8) ? (uint8_t)rnd() : (uint8_t)((k & 16) ? 0xFF : 0x00);
            } else {
                for (int f = 1 + (int)(rnd() % 6); f > 0; f--) frame[4 + rnd() % (len - 4)] ^= (uint8_t)(1u << (rnd() & 7));
            }
        }
        r = nxaudio_mp3_decode_frame(mp3, frame, len, pcm, &fi);
        if (r > 0) {
            decoded++;
            if (r != (int)fi.samples) g.bad_values++;
            for (int i = 0; i < r * (int)fi.channels; i++) if (!isfinite(pcm[i])) { nonfinite++; break; }
        } else if (r == 0) {
            starved++;
        } else {
            failed++;
            if (r != NXAUDIO_ERROR_CORRUPT && r != NXAUDIO_ERROR_UNSUPPORTED) g.bad_values++;
        }
    }
    printf("  mp3 packets: 30000 hostile frames -> %ld decoded, %ld refused, %ld waiting for earlier data, %ld non-finite\n",
           decoded, failed, starved, nonfinite);
    CHECK(decoded > 5000);
    CHECK(nonfinite == 0);
    nxaudio_mp3_destroy(mp3);
    nxa_alloc_get_stats(&st);
    CHECK(st.live_blocks == 0);
}

int main(void) {
    attack("f16_stereo_32k_rs.flac", 3000);
    attack("f16_stereo_22k_noise.flac", 1000);
    attack("m25_11k_mono_cbr16.mp3", 1500);
    attack("m1_32k_id3.mp3", 500);
    attack("m25_12k_joint_cbr32.mp3", 300);
    attack("p_s16_stereo.wav", 3000);
    attack("p_f32_stereo.wav", 1000);
    attack("p_s24_mono.aif", 3000);
    attack("p_fl32_mono.aifc", 1000);
    attack_packets();
    printf("  totals: %ld opened, %ld refused, %ld read errors, %ld frames; largest allocation peak %zu bytes\n",
           g.opened, g.refused, g.errors, g.frames, g.peak);
    CHECK(g.hangs == 0);
    CHECK(g.leaks == 0);
    CHECK(g.bad_values == 0);
    CHECK(g.peak < PEAK_LIMIT);
    CHECK(g.opened > 5000 && g.refused > 500);
    printf("nxaudio_hostile_test: %d checks, %d failed -> %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    printf("RESULT: %s\n", g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
