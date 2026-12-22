/*
 * NeolyxOS desktop - PTY, spawn_ex and wait_ex wrappers
 *
 * Thin wrappers over the S3 calls in docs/kernel/proposals/beta-process-abi.md
 * (sections 6 to 8) for the Terminal view: pty.open (60), pty.set_size (61),
 * pty.get_mode (64), spawn_ex (17), wait_ex (19), fd.ctl (18). Layouts come from the kernel's
 * public headers (kernel/include/core/nx_pty.h, nx_proc.h, nx_file.h).
 * Every wrapper returns the kernel result unchanged (>= 0, or -errno).
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_DESKTOP_NXPTY_H
#define NEOLYX_DESKTOP_NXPTY_H

#include <stdint.h>
#include "nxsyscall.h"
#include "nx_file.h"
#include "nx_proc.h"
#include "nx_pty.h"

#define SYS_SPAWN_EX_NR     17
#define SYS_FD_CTL_NR       18
#define SYS_WAIT_EX_NR      19
#define SYS_PTY_OPEN_NR     60
#define SYS_PTY_SET_SIZE_NR 61
#define SYS_PTY_GET_MODE_NR 64

static inline int nx_pty_open(int32_t fds[2], uint32_t flags) {
    return (int)syscall2(SYS_PTY_OPEN_NR, (int64_t)fds, (int64_t)flags);
}

static inline int nx_pty_set_size(int fd, const nx_pty_size_t *size) {
    return (int)syscall2(SYS_PTY_SET_SIZE_NR, (int64_t)fd, (int64_t)size);
}

/* NX_PTY_* mode bits, or -errno */
static inline int64_t nx_pty_get_mode(int fd) {
    return syscall1(SYS_PTY_GET_MODE_NR, (int64_t)fd);
}

static inline int nx_spawn_ex(const nx_spawn_args_t *args) {
    return (int)syscall1(SYS_SPAWN_EX_NR, (int64_t)args);
}

static inline int nx_wait_ex(int pid, int32_t *status, uint32_t flags) {
    return (int)syscall3(SYS_WAIT_EX_NR, (int64_t)pid, (int64_t)status, (int64_t)flags);
}

static inline int64_t nx_fd_ctl(int fd, uint32_t cmd, uint64_t arg) {
    return syscall3(SYS_FD_CTL_NR, (int64_t)fd, (int64_t)cmd, (int64_t)arg);
}

#endif /* NEOLYX_DESKTOP_NXPTY_H */
