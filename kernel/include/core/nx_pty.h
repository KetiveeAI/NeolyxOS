/*
 * NeolyxOS pseudo-terminal ABI (public)
 * Spec: docs/kernel/proposals/beta-process-abi.md, section 8
 * (approved by the owner 2026-11-01; implementation approved 2026-12-07).
 *
 * Syscalls (S3 block):
 *   60 pty.open      int pty_open(int32_t fds[2], uint32_t flags)
 *   61 pty.set_size  int pty_set_size(int32_t fd, const nx_pty_size_t *size)
 *   62 pty.get_size  int pty_get_size(int32_t fd, nx_pty_size_t *size)
 *   63 pty.set_mode  int pty_set_mode(int32_t fd, uint32_t mode)
 *   64 pty.get_mode  int64_t pty_get_mode(int32_t fd)
 *   65 pty.set_fg    int pty_set_fg(int32_t fd, uint32_t job)
 *
 * Model: Terminal holds the master; the shell and its jobs get the slave as
 * fds 0-2 through spawn_ex. PTY ends are ordinary fds: read (22), write (23)
 * and close (21) work on them; seek is -ESPIPE; pty.* on another fd is
 * -ENOTTY. Test NX_ABI_FLAG_PTY in abi.query before relying on them.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_NX_PTY_H
#define NEOLYX_NX_PTY_H

#include <stdint.h>

/* abi.query flag: 60-65 are available */
#define NX_ABI_FLAG_PTY   0x0080u

#define NX_PTY_MAX        32      /* PTY pairs in the system */
#define NX_PTY_PROC_MAX   8       /* PTY pairs a process may create */
#define NX_PTY_BUF        4096    /* bytes per direction */
#define NX_PTY_LINE_MAX   1024    /* canonical line length */

/* Mode bits (pty.set_mode / pty.get_mode). Default: all set. */
#define NX_PTY_ECHO       0x01u   /* echo input to the master */
#define NX_PTY_CANON      0x02u   /* line editing; reads return whole lines */
#define NX_PTY_ISIG       0x04u   /* Ctrl-C ends the foreground job */
#define NX_PTY_ONLCR      0x08u   /* output: "\n" -> "\r\n" */
#define NX_PTY_ICRNL      0x10u   /* input: "\r" -> "\n" */
#define NX_PTY_MODE_ALL   0x1Fu

/* Size limits */
#define NX_PTY_ROWS_DEFAULT 24
#define NX_PTY_COLS_DEFAULT 80
#define NX_PTY_DIM_MAX      1000

typedef struct {
    uint16_t rows;
    uint16_t cols;
    uint16_t xpixel;          /* 0 if unknown */
    uint16_t ypixel;          /* 0 if unknown */
} nx_pty_size_t;              /* 8 bytes */

_Static_assert(sizeof(nx_pty_size_t) == 8, "nx_pty_size_t is 8 bytes");

#endif /* NEOLYX_NX_PTY_H */
