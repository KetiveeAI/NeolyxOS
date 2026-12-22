/*
 * NeolyxOS - kernel file system log helpers
 *
 * Two kinds of lines:
 *   - Errors and the file-access audit (open, create, delete, rename, SIP
 *     refusals) are always logged. Paths go through fs_log_path(), which
 *     hides personal file names (see fs/log_path.h).
 *   - Per-lookup debug lines (FS_DBG) are built in only with
 *         make -C kernel clean && make -C kernel KCFLAGS=-DVFS_DEBUG=1
 *     They print full file names: never ship or share logs of such a build.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_FS_LOG_H
#define NEOLYX_FS_LOG_H

#include <stdint.h>
#include "fs/log_path.h"

#ifndef VFS_DEBUG
#define VFS_DEBUG 0
#endif

extern void serial_puts(const char *s);

#define FS_DBG(s) do { if (VFS_DEBUG) serial_puts(s); } while (0)

/* Log a path without personal file names. */
static inline void fs_log_path(const char *path) {
    char buf[LOG_PATH_MAX];
    serial_puts(log_path_format(path, buf, (int)sizeof(buf)));
}

/* Log a bare file name, whose folder is not known here: only its length. */
static inline void fs_log_name(const char *name) {
    char buf[24];
    int n = 0;
    while (name && name[n]) n++;
    buf[log_path_hide(buf, 0, (int)sizeof(buf), n)] = '\0';
    serial_puts(buf);
}

static inline void fs_log_u64(uint64_t v) {
    char buf[21];
    int i = 20;
    buf[i] = '\0';
    do { buf[--i] = (char)('0' + v % 10); v /= 10; } while (v);
    serial_puts(&buf[i]);
}

#endif /* NEOLYX_FS_LOG_H */
