/*
 * h264dec - host test tool for the NXH264 decoder
 *
 * Decodes an Annex B elementary stream (.h264 / .264) and writes the frames
 * in display order as raw planar 4:2:0 (I420), for comparison with another
 * decoder. Host only: this file uses stdio, the decoder library does not.
 *
 * Build (from the repository root):
 *   gcc -std=c11 -O2 -Wall -Wextra -Werror -o h264dec \
 *       nxvideo/src/codecs/h264/tests/h264dec.c nxvideo/src/codecs/h264/h264_*.c
 *
 * Use:
 *   h264dec in.h264 [out.yuv] [-v] [-bench N]
 *     -v        one line per frame (size, poc, type, flags)
 *     -bench N  decode the stream N times without writing, for timing
 *
 * Exit status: 0 ok, 1 usage / io, 2 decode error, 3 unsupported stream.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "../nxh264.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *read_file(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    uint8_t *buf;
    long n;
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0 || (n = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    buf = (uint8_t *)malloc((size_t)n + 1);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *size = (size_t)n;
    return buf;
}

/* Position of the next 00 00 01 at or after pos, or size. */
static size_t next_start(const uint8_t *d, size_t size, size_t pos) {
    while (pos + 3 <= size) {
        if (d[pos] == 0 && d[pos + 1] == 0 && d[pos + 2] == 1) return pos;
        pos++;
    }
    return size;
}

/* End of the access unit that starts at `pos` (a start code position):
 * the next unit that opens a new access unit (7.4.1.2.3) after a slice. */
static size_t next_au(const uint8_t *d, size_t size, size_t pos) {
    int seen_vcl = 0;
    size_t p = pos;
    while (p < size) {
        size_t nal = p + 3, nx;
        int type;
        if (nal >= size) return size;       /* a start code with nothing behind it */
        type = d[nal] & 31;
        if (seen_vcl) {
            if (type == 6 || type == 7 || type == 8 || type == 9 || (type >= 14 && type <= 18)) break;
            /* a slice with first_mb_in_slice == 0 (ue(v) "1") starts a new picture */
            if ((type == 1 || type == 5) && nal + 1 < size && (d[nal + 1] & 0x80)) break;
        }
        if (type == 1 || type == 5) seen_vcl = 1;
        nx = next_start(d, size, nal);
        /* include the extra zero of a four-byte start code in the next unit */
        p = nx;
    }
    if (p >= size) return size;
    while (p > pos && d[p - 1] == 0) p--;
    return p;
}

static int write_frame(FILE *out, const nxh264_frame_t *f) {
    for (int c = 0; c < 3; c++) {
        int w = c ? (f->width + 1) / 2 : f->width, h = c ? (f->height + 1) / 2 : f->height;
        for (int y = 0; y < h; y++)
            if (fwrite(f->plane[c] + (size_t)y * (size_t)f->stride[c], 1, (size_t)w, out) != (size_t)w) return -1;
    }
    return 0;
}

static int drain(nxh264_t *dec, FILE *out, int verbose, long *frames) {
    nxh264_frame_t f;
    while (nxh264_get_frame(dec, &f) == NXH264_OK) {
        if (verbose)
            printf("frame %ld: %dx%d pts %lld poc %d %c%s%s\n", *frames, f.width, f.height, (long long)f.pts, f.poc,
                   f.slice_type, f.keyframe ? " key" : "", f.corrupt ? " CORRUPT" : "");
        if (out && write_frame(out, &f) != 0) return -1;
        (*frames)++;
    }
    return 0;
}

int main(int argc, char **argv) {
    const char *in = NULL, *outp = NULL;
    int verbose = 0, bench = 0, status = 0;
    uint8_t *data;
    size_t size = 0;
    FILE *out = NULL;
    long frames = 0, errors = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-v") == 0) verbose = 1;
        else if (strcmp(argv[i], "-bench") == 0 && i + 1 < argc) bench = atoi(argv[++i]);
        else if (!in) in = argv[i];
        else if (!outp) outp = argv[i];
    }
    if (!in) {
        fprintf(stderr, "usage: h264dec in.h264 [out.yuv] [-v] [-bench N]\n");
        return 1;
    }
    data = read_file(in, &size);
    if (!data) {
        fprintf(stderr, "h264dec: cannot read %s\n", in);
        return 1;
    }
    if (outp && !bench) {
        out = fopen(outp, "wb");
        if (!out) {
            fprintf(stderr, "h264dec: cannot write %s\n", outp);
            free(data);
            return 1;
        }
    }

    for (int run = 0; run < (bench > 0 ? bench : 1) && status == 0; run++) {
        nxh264_t *dec = NULL;
        size_t pos = next_start(data, size, 0);
        long long pts = 0;
        if (nxh264_create(NULL, &dec) != NXH264_OK) {
            fprintf(stderr, "h264dec: cannot create decoder\n");
            status = 1;
            break;
        }
        while (pos < size) {
            size_t end = next_au(data, size, pos);
            int rc = nxh264_decode(dec, data + pos, end - pos, pts++);
            if (rc == NXH264_ERR_UNSUPPORTED) {
                fprintf(stderr, "h264dec: unsupported: %s\n", nxh264_unsupported_reason(dec));
                status = 3;
                break;
            }
            if (rc != NXH264_OK) {
                errors++;
                if (verbose) printf("access unit at %zu: %s\n", pos, nxh264_strerror(rc));
            }
            if (drain(dec, out, verbose, &frames) != 0) {
                status = 1;
                break;
            }
            pos = next_start(data, size, end);
        }
        if (status == 0) {
            nxh264_flush(dec);
            if (drain(dec, out, verbose, &frames) != 0) status = 1;
        }
        nxh264_destroy(dec);
    }
    if (out && fclose(out) != 0) status = 1;
    free(data);
    if (status == 0 && errors) status = 2;
    fprintf(stderr, "h264dec: %ld frames, %ld access units with errors\n", frames, errors);
    return status;
}
