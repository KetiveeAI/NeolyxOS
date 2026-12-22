/*
 * NXAudio - reader: where the bytes of an audio file come from
 *
 * The decoders never open files themselves. They read through these
 * callbacks, so the same code works on a file, on a buffer the browser
 * filled from the network, or on anything else an app wraps. The layout
 * matches nxvideo_reader_t.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXAUDIO_IO_H
#define NXAUDIO_IO_H

#include "nxaudio_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nxaudio_reader {
    void *user;

    /* Read up to size bytes at the current position and advance it.
     * Returns the number of bytes read; fewer than size only at the end of
     * the data; 0 at the end. A negative nxaudio_error_t on failure. */
    int64_t (*read)(void *user, void *buf, size_t size);

    /* Move to an absolute byte offset. 0, or a negative nxaudio_error_t.
     * Seeking past the end is allowed; the next read returns 0.
     * May be NULL for a source that cannot seek: such a source can be
     * decoded from start to end, but not searched. */
    int (*seek)(void *user, uint64_t offset);

    /* Total size in bytes, or -1 when it is not known. May be NULL. */
    int64_t (*size)(void *user);

    /* Release user. May be NULL. */
    void (*close)(void *user);
} nxaudio_reader_t;

/* A file, read with the C library's FILE (fopen "rb"). NXAUDIO_ERROR_IO
 * when it cannot be opened. Not built with -DNXAUDIO_NO_STDIO. */
nxaudio_error_t nxaudio_reader_open_file(nxaudio_reader_t *reader, const char *path);

/* A buffer the caller keeps alive and unchanged until the reader is closed.
 * Nothing is copied. */
nxaudio_error_t nxaudio_reader_open_memory(nxaudio_reader_t *reader, const void *data, size_t size);

/* Calls reader->close (if any) and clears *reader. */
void nxaudio_reader_close(nxaudio_reader_t *reader);

#ifdef __cplusplus
}
#endif

#endif /* NXAUDIO_IO_H */
