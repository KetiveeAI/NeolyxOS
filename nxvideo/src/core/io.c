/*
 * NXVideo - built-in readers: a caller-owned memory buffer and a C FILE
 *
 * Both follow the nxvideo_reader_t contract (nxvideo_io.h): reads return
 * the byte count (0 at the end), seeking past the end is allowed and the
 * next read then returns 0.
 *
 * The FILE reader is the only place in the engine that uses <stdio.h>.
 * Builds without a C library FILE (the NeolyxOS kernel-side tools, some
 * embedded targets) define NXVIDEO_NO_STDIO and get NXVIDEO_ERROR_UNSUPPORTED.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "../nxv_internal.h"

/* ---- memory ---- */

typedef struct {
    const uint8_t *data;
    size_t         size;
    uint64_t       pos;     /* may be past size after a seek */
} nxv_mem_reader_t;

static int64_t mem_read(void *user, void *buf, size_t size) {
    nxv_mem_reader_t *m = (nxv_mem_reader_t *)user;
    size_t avail, n;
    if (!m || (!buf && size)) return NXVIDEO_ERROR_INVALID;
    if (m->pos >= m->size) return 0;
    avail = m->size - (size_t)m->pos;
    n = size < avail ? size : avail;
    /* Keep the result representable as a positive int64_t. */
    if ((uint64_t)n > (uint64_t)INT64_MAX) n = (size_t)INT64_MAX;
    if (n) memcpy(buf, m->data + m->pos, n);
    m->pos += n;
    return (int64_t)n;
}

static int mem_seek(void *user, uint64_t offset) {
    nxv_mem_reader_t *m = (nxv_mem_reader_t *)user;
    if (!m) return NXVIDEO_ERROR_INVALID;
    m->pos = offset;
    return NXVIDEO_SUCCESS;
}

static int64_t mem_size(void *user) {
    nxv_mem_reader_t *m = (nxv_mem_reader_t *)user;
    if (!m) return -1;
    if ((uint64_t)m->size > (uint64_t)INT64_MAX) return -1;
    return (int64_t)m->size;
}

static void mem_close(void *user) {
    free(user);
}

nxvideo_error_t nxvideo_reader_open_memory(nxvideo_reader_t *reader, const void *data, size_t size) {
    nxv_mem_reader_t *m;
    if (!reader) return NXVIDEO_ERROR_INVALID;
    memset(reader, 0, sizeof *reader);
    if (!data && size) return NXVIDEO_ERROR_INVALID;
    m = (nxv_mem_reader_t *)calloc(1, sizeof *m);
    if (!m) return NXVIDEO_ERROR_NO_MEMORY;
    m->data = (const uint8_t *)data;
    m->size = data ? size : 0;
    m->pos = 0;
    reader->user = m;
    reader->read = mem_read;
    reader->seek = mem_seek;
    reader->size = mem_size;
    reader->close = mem_close;
    return NXVIDEO_SUCCESS;
}

/* ---- C FILE ---- */

#ifndef NXVIDEO_NO_STDIO
#include <stdio.h>
#include <limits.h>

typedef struct {
    FILE    *f;
    int64_t  size;          /* -1 when the stream cannot tell */
} nxv_file_reader_t;

static int64_t file_read(void *user, void *buf, size_t size) {
    nxv_file_reader_t *fr = (nxv_file_reader_t *)user;
    size_t n;
    if (!fr || !fr->f || (!buf && size)) return NXVIDEO_ERROR_INVALID;
    if (size == 0) return 0;
    if ((uint64_t)size > (uint64_t)INT64_MAX) size = (size_t)INT64_MAX;
    n = fread(buf, 1, size, fr->f);
    if (n < size && ferror(fr->f)) {
        clearerr(fr->f);
        return NXVIDEO_ERROR_IO;
    }
    return (int64_t)n;
}

/* fseek() takes a long, which is 32 bits on some targets: larger offsets
 * are reached in LONG_MAX steps from the start. */
static int file_seek(void *user, uint64_t offset) {
    nxv_file_reader_t *fr = (nxv_file_reader_t *)user;
    uint64_t left = offset;
    int whence = SEEK_SET;
    if (!fr || !fr->f) return NXVIDEO_ERROR_INVALID;
    if (offset > (uint64_t)INT64_MAX) return NXVIDEO_ERROR_INVALID;
    clearerr(fr->f);
    do {
        long step = left > (uint64_t)LONG_MAX ? LONG_MAX : (long)left;
        if (fseek(fr->f, step, whence) != 0) return NXVIDEO_ERROR_IO;
        left -= (uint64_t)step;
        whence = SEEK_CUR;
    } while (left > 0);
    return NXVIDEO_SUCCESS;
}

static int64_t file_size(void *user) {
    nxv_file_reader_t *fr = (nxv_file_reader_t *)user;
    return fr ? fr->size : -1;
}

static void file_close(void *user) {
    nxv_file_reader_t *fr = (nxv_file_reader_t *)user;
    if (!fr) return;
    if (fr->f) fclose(fr->f);
    free(fr);
}

nxvideo_error_t nxvideo_reader_open_file(nxvideo_reader_t *reader, const char *path) {
    nxv_file_reader_t *fr;
    long end;
    if (!reader) return NXVIDEO_ERROR_INVALID;
    memset(reader, 0, sizeof *reader);
    if (!path || !path[0]) return NXVIDEO_ERROR_INVALID;
    fr = (nxv_file_reader_t *)calloc(1, sizeof *fr);
    if (!fr) return NXVIDEO_ERROR_NO_MEMORY;
    fr->f = fopen(path, "rb");
    if (!fr->f) { free(fr); return NXVIDEO_ERROR_IO; }
    /* The size is read once. A stream that cannot seek (a pipe) reports
     * -1 and the demuxers work without it. */
    fr->size = -1;
    if (fseek(fr->f, 0, SEEK_END) == 0) {
        end = ftell(fr->f);
        if (end >= 0) fr->size = (int64_t)end;
    }
    if (fseek(fr->f, 0, SEEK_SET) != 0) fr->size = -1;
    clearerr(fr->f);
    reader->user = fr;
    reader->read = file_read;
    reader->seek = file_seek;
    reader->size = file_size;
    reader->close = file_close;
    return NXVIDEO_SUCCESS;
}

#else /* NXVIDEO_NO_STDIO */

nxvideo_error_t nxvideo_reader_open_file(nxvideo_reader_t *reader, const char *path) {
    (void)path;
    if (reader) memset(reader, 0, sizeof *reader);
    return NXVIDEO_ERROR_UNSUPPORTED;
}

#endif /* NXVIDEO_NO_STDIO */
