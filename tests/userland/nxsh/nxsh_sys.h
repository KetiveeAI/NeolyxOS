/*
 * NeolyxOS shell (nxsh) - process, pipe and terminal calls
 *
 * Client side of the S3 calls in docs/kernel/proposals/beta-process-abi.md
 * that nxlibc does not wrap yet: dup2 (15), pipe (16), spawn_ex (17),
 * fd.ctl (18), wait_ex (19), pty.get_size to pty.set_fg (62-65). Layouts copy the proposal
 * (sections 6 to 8) exactly. Every wrapper returns the kernel's result
 * unchanged: a value >= 0, or a negative errno. A kernel without the call
 * returns -ENOSYS (38), and nxsh then says which feature is missing instead
 * of guessing.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_NXSH_SYS_H
#define NEOLYX_NXSH_SYS_H

#include <stdint.h>
#include <nx/sys.h>

#define NXSH_SYS_DUP2       15
#define NXSH_SYS_PIPE       16
#define NXSH_SYS_SPAWN_EX   17
#define NXSH_SYS_FD_CTL     18
#define NXSH_SYS_WAIT_EX    19
#define NXSH_SYS_PTY_GET_SIZE 62
#define NXSH_SYS_PTY_SET_MODE 63
#define NXSH_SYS_PTY_GET_MODE 64
#define NXSH_SYS_PTY_SET_FG 65

/* open (20) flags beyond nxlibc's */
#define NXSH_O_CLOEXEC      0x1000u

/* fd.ctl (18) */
#define NXSH_FD_GET_TYPE    5u
#define NXSH_FD_SET_FLAGS   2u
#define NXSH_FD_CLOEXEC     0x1u
#define NXSH_FD_TYPE_PTY_SLAVE 6u

/* spawn_ex (17), section 7 */
#define NXSH_SPAWN_WAITABLE  0x1u
#define NXSH_SPAWN_NEW_JOB   0x2u
#define NXSH_SPAWN_LOG_STDIO 0x4u
#define NXSH_SPAWN_FG        0x10u      /* v2: the job is pty_fd's foreground job from the start */
#define NXSH_SPAWN_FD_MAX    16

typedef struct {
    int32_t child_fd;
    int32_t parent_fd;
} nxsh_spawn_fd_t;

typedef struct {
    uint32_t size;
    uint32_t flags;
    uint64_t path;
    uint64_t argv;
    uint64_t envp;
    uint64_t fd_map;
    uint32_t fd_count;
    uint32_t job;
    uint64_t cwd;
    int32_t  pty_fd;
    uint32_t reserved;
} nxsh_spawn_args_t;

_Static_assert(sizeof(nxsh_spawn_args_t) == 64, "spawn_ex args v2 are 64 bytes");

/* PTY modes and size (62-64), section 8 */
#define NXSH_PTY_ECHO        0x01u
#define NXSH_PTY_CANON       0x02u
#define NXSH_PTY_ISIG        0x04u
#define NXSH_PTY_ONLCR       0x08u
#define NXSH_PTY_ICRNL       0x10u

typedef struct {
    uint16_t rows, cols, xpixel, ypixel;
} nxsh_pty_size_t;

/* wait_ex (19) */
#define NXSH_WAIT_NOHANG 0x1u

static inline long nxsh_dup2(int fd, int new_fd) {
    return nxsys_call(NXSH_SYS_DUP2, fd, new_fd, 0, 0, 0);
}
static inline long nxsh_pipe(int32_t fds[2], uint32_t flags) {
    return nxsys_call(NXSH_SYS_PIPE, (long)(uintptr_t)fds, (long)flags, 0, 0, 0);
}
static inline long nxsh_spawn_ex(const nxsh_spawn_args_t *a) {
    return nxsys_call(NXSH_SYS_SPAWN_EX, (long)(uintptr_t)a, 0, 0, 0, 0);
}
static inline long nxsh_fd_ctl(int fd, uint32_t cmd, uint64_t arg) {
    return nxsys_call(NXSH_SYS_FD_CTL, fd, (long)cmd, (long)arg, 0, 0);
}
static inline long nxsh_wait_ex(int pid, int32_t *status, uint32_t flags) {
    return nxsys_call(NXSH_SYS_WAIT_EX, pid, (long)(uintptr_t)status, (long)flags, 0, 0);
}
static inline long nxsh_pty_get_size(int fd, nxsh_pty_size_t *size) {
    return nxsys_call(NXSH_SYS_PTY_GET_SIZE, fd, (long)(uintptr_t)size, 0, 0, 0);
}
static inline long nxsh_pty_set_mode(int fd, uint32_t mode) {
    return nxsys_call(NXSH_SYS_PTY_SET_MODE, fd, (long)mode, 0, 0, 0);
}
static inline long nxsh_pty_get_mode(int fd) {
    return nxsys_call(NXSH_SYS_PTY_GET_MODE, fd, 0, 0, 0, 0);
}
static inline long nxsh_pty_set_fg(int fd, uint32_t job) {
    return nxsys_call(NXSH_SYS_PTY_SET_FG, fd, (long)job, 0, 0, 0);
}

#endif /* NEOLYX_NXSH_SYS_H */
