/*
 * NXVideo - reader: where the bytes of a media file come from
 *
 * The engine never opens files or sockets itself. It reads through four
 * callbacks, so the same demuxers work on a file, on a buffer the browser
 * filled from the network, or on anything else an app wraps.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXVIDEO_IO_H
#define NXVIDEO_IO_H

#include "nxvideo_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nxvideo_reader {
    void *user;

    /* Read up to size bytes at the current position and advance it.
     * Returns the number of bytes read; fewer than size only at the end of
     * the data; 0 at the end. A negative nxvideo_error_t on failure. */
    int64_t (*read)(void *user, void *buf, size_t size);

    /* Move to an absolute byte offset. 0, or a negative nxvideo_error_t.
     * Seeking past the end is allowed; the next read returns 0. */
    int (*seek)(void *user, uint64_t offset);

    /* Total size in bytes, or -1 when it is not known. */
    int64_t (*size)(void *user);

    /* Release user. May be NULL. */
    void (*close)(void *user);
} nxvideo_reader_t;

/* A file, read with the C library's FILE (fopen "rb"). NXVIDEO_ERROR_IO
 * when it cannot be opened. */
nxvideo_error_t nxvideo_reader_open_file(nxvideo_reader_t *reader, const char *path);

/* A buffer the caller keeps alive and unchanged until the reader is closed.
 * Nothing is copied. */
nxvideo_error_t nxvideo_reader_open_memory(nxvideo_reader_t *reader, const void *data, size_t size);

/* Calls reader->close (if any) and clears *reader. */
void nxvideo_reader_close(nxvideo_reader_t *reader);

#ifdef __cplusplus
}
#endif

#endif /* NXVIDEO_IO_H */
