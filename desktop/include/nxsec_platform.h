/*
 * NeolyxOS - platform seam for the app policy store and the password vault
 *
 * nxpolicy.c is pure logic: it makes no system calls. Everything it
 * needs from the system goes through the functions below. The desktop implements them in
 * lib/nxsec_platform.c (file I/O under /System/Config, the debug log,
 * the clocks); the host tests in tests/host implement them in memory.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#ifndef NXSEC_PLATFORM_H
#define NXSEC_PLATFORM_H

#include <stddef.h>
#include <stdint.h>

#define NXSEC_IO_OK          0
#define NXSEC_IO_NOT_FOUND  (-1)   /* the file does not exist */
#define NXSEC_IO_ERROR      (-2)   /* open, read, write, verify or rename failed */
#define NXSEC_IO_TOO_LARGE  (-3)   /* the file is larger than cap */

/*
 * Read the whole file at path into buf (at most cap bytes) and set *len.
 * A file larger than cap is an error (NXSEC_IO_TOO_LARGE), never a
 * silent cut.
 */
int nxsec_file_read(const char *path, void *buf, size_t cap, size_t *len);

/*
 * Replace the file at path with len bytes from buf, so that a failure
 * part-way leaves either the old file or the new one readable (the
 * desktop writes "<path>.new", reads it back, then renames it over the
 * old file). Returns NXSEC_IO_OK only after the new content was read
 * back and matched.
 */
int nxsec_file_write(const char *path, const void *buf, size_t len);

/* One line for the system log, without a trailing newline. Callers
 * never pass secrets. */
void nxsec_log(const char *line);

/* Fill out[0..n) from the kernel's random generator (random.get, 57).
 * Returns 0, or -1 when the kernel could not supply them (out is then
 * zeroed). Desktop only: the pure modules never call it, so host tests
 * that link them need not provide it. */
int nxsec_random(uint8_t *out, size_t n);

/* Milliseconds since boot (monotonic). */
uint64_t nxsec_uptime_ms(void);

#endif /* NXSEC_PLATFORM_H */
