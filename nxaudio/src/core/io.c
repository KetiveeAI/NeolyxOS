/*
 * NXAudio - readers (file, memory) and the buffered byte source
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxa_internal.h"

#ifndef NXAUDIO_NO_STDIO
#include <stdio.h>

/* ============ FILE reader ============ */
static int64_t file_read(void *user, void *buf, size_t size) {
    FILE *f = (FILE *)user;
    size_t n;
    if (!f || !buf) return NXAUDIO_ERROR_INVALID;
    if (size == 0) return 0;
    n = fread(buf, 1, size, f);
    if (n == 0 && ferror(f)) return NXAUDIO_ERROR_IO;
    return (int64_t)n;
}

static int file_seek(void *user, uint64_t offset) {
    FILE *f = (FILE *)user;
    if (!f) return NXAUDIO_ERROR_INVALID;
    /* fseek takes a long: refuse what does not fit instead of wrapping. */
    if (offset > (uint64_t)0x7fffffff) return NXAUDIO_ERROR_LIMIT;
    if (fseek(f, (long)offset, SEEK_SET) != 0) return NXAUDIO_ERROR_IO;
    return 0;
}

static int64_t file_size(void *user) {
    FILE *f = (FILE *)user;
    long cur, end;
    if (!f) return -1;
    cur = ftell(f);
    if (cur < 0) return -1;
    if (fseek(f, 0, SEEK_END) != 0) return -1;
    end = ftell(f);
    if (fseek(f, cur, SEEK_SET) != 0) return -1;
    return end < 0 ? -1 : (int64_t)end;
}

static void file_close(void *user) {
    if (user) fclose((FILE *)user);
}

nxaudio_error_t nxaudio_reader_open_file(nxaudio_reader_t *reader, const char *path) {
    FILE *f;
    if (!reader || !path || !path[0]) return NXAUDIO_ERROR_INVALID;
    memset(reader, 0, sizeof *reader);
    f = fopen(path, "rb");
    if (!f) return NXAUDIO_ERROR_IO;
    reader->user = f;
    reader->read = file_read;
    reader->seek = file_seek;
    reader->size = file_size;
    reader->close = file_close;
    return NXAUDIO_SUCCESS;
}
#endif /* NXAUDIO_NO_STDIO */

/* ============ Memory reader ============ */
typedef struct {
    const uint8_t *data;
    size_t size;
    uint64_t pos;
} mem_reader_t;

static int64_t mem_read(void *user, void *buf, size_t size) {
    mem_reader_t *m = (mem_reader_t *)user;
    size_t left;
    if (!m || !buf) return NXAUDIO_ERROR_INVALID;
    if (m->pos >= m->size) return 0;
    left = m->size - (size_t)m->pos;
    if (size > left) size = left;
    memcpy(buf, m->data + m->pos, size);
    m->pos += size;
    return (int64_t)size;
}

static int mem_seek(void *user, uint64_t offset) {
    mem_reader_t *m = (mem_reader_t *)user;
    if (!m) return NXAUDIO_ERROR_INVALID;
    m->pos = offset;
    return 0;
}

static int64_t mem_size(void *user) {
    mem_reader_t *m = (mem_reader_t *)user;
    return m ? (int64_t)m->size : -1;
}

static void mem_close(void *user) {
    nxa_free(user);
}

nxaudio_error_t nxaudio_reader_open_memory(nxaudio_reader_t *reader, const void *data, size_t size) {
    mem_reader_t *m;
    if (!reader || (!data && size) || size > (size_t)INT64_MAX) return NXAUDIO_ERROR_INVALID;
    memset(reader, 0, sizeof *reader);
    m = (mem_reader_t *)nxa_calloc(1, sizeof *m);
    if (!m) return NXAUDIO_ERROR_NO_MEMORY;
    m->data = (const uint8_t *)data;
    m->size = size;
    reader->user = m;
    reader->read = mem_read;
    reader->seek = mem_seek;
    reader->size = mem_size;
    reader->close = mem_close;
    return NXAUDIO_SUCCESS;
}

void nxaudio_reader_close(nxaudio_reader_t *reader) {
    if (!reader) return;
    if (reader->close) reader->close(reader->user);
    memset(reader, 0, sizeof *reader);
}

/* ============ Buffered source ============ */
void nxa_src_init(nxa_src_t *s, const nxaudio_reader_t *rd) {
    s->rd = *rd;
    s->base = 0;
    s->pos = s->len = 0;
    s->eof = 0;
    s->io_error = 0;
}

int nxa_src_fill(nxa_src_t *s) {
    int64_t n;
    size_t keep;
    if (s->pos < s->len) return 1;
    if (s->eof || s->io_error) return 0;
    /* The last NXA_SRC_KEEP bytes stay in the buffer, so a decoder can step
     * back that far on a reader that cannot seek (MP3 looks one frame ahead
     * before it accepts a frame header). */
    keep = s->len < NXA_SRC_KEEP ? s->len : NXA_SRC_KEEP;
    memmove(s->buf, s->buf + s->len - keep, keep);
    s->base += s->len - keep;
    s->pos = s->len = keep;
    n = s->rd.read(s->rd.user, s->buf + keep, NXA_SRC_BUF - keep);
    if (n < 0 || (size_t)n > NXA_SRC_BUF - keep) { s->io_error = 1; return 0; }
    if (n == 0) { s->eof = 1; return 0; }
    s->len = keep + (size_t)n;
    return 1;
}

size_t nxa_src_read(nxa_src_t *s, void *dst, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    size_t done = 0;
    while (done < n) {
        size_t have;
        if (s->pos >= s->len && !nxa_src_fill(s)) break;
        have = s->len - s->pos;
        if (have > n - done) have = n - done;
        memcpy(d + done, s->buf + s->pos, have);
        s->pos += have;
        done += have;
    }
    return done;
}

int nxa_src_can_seek(const nxa_src_t *s) {
    return s->rd.seek != NULL;
}

int64_t nxa_src_size(nxa_src_t *s) {
    int64_t n;
    if (!s->rd.size) return -1;
    n = s->rd.size(s->rd.user);
    return n < 0 ? -1 : n;
}

int nxa_src_seek(nxa_src_t *s, uint64_t offset) {
    if (s->io_error) return NXAUDIO_ERROR_IO;
    if (offset >= s->base && offset <= s->base + s->len) {
        s->pos = (size_t)(offset - s->base);
        return 0;
    }
    if (!s->rd.seek) return NXAUDIO_ERROR_UNSUPPORTED;
    if (s->rd.seek(s->rd.user, offset) != 0) { s->io_error = 1; return NXAUDIO_ERROR_IO; }
    s->base = offset;
    s->pos = s->len = 0;
    s->eof = 0;
    return 0;
}

int nxa_src_skip(nxa_src_t *s, uint64_t n) {
    uint64_t target = nxa_src_tell(s);
    if (n > UINT64_MAX - target) return NXAUDIO_ERROR_LIMIT;
    target += n;
    if (target <= s->base + s->len || s->rd.seek) return nxa_src_seek(s, target) == 0 ? 0 : NXAUDIO_ERROR_IO;
    while (n > 0) {
        size_t have;
        if (s->pos >= s->len && !nxa_src_fill(s)) return s->io_error ? NXAUDIO_ERROR_IO : 0;
        have = s->len - s->pos;
        if ((uint64_t)have > n) have = (size_t)n;
        s->pos += have;
        n -= have;
    }
    return 0;
}

uint32_t nxa_id3v2_size(const uint8_t *p) {
    uint32_t n;
    if (p[0] != 'I' || p[1] != 'D' || p[2] != '3') return 0;
    if (p[3] == 0xff || p[4] == 0xff) return 0;
    if ((p[6] | p[7] | p[8] | p[9]) & 0x80) return 0;
    n = ((uint32_t)p[6] << 21) | ((uint32_t)p[7] << 14) | ((uint32_t)p[8] << 7) | p[9];
    n += 10;
    if (p[5] & 0x10) n += 10;   /* footer */
    return n;
}
