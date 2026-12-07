/*
 * NeolyxOS process start and wait ABI (public)
 * Spec: docs/kernel/proposals/beta-process-abi.md, section 7
 * (approved by the owner 2026-11-01; implementation approved 2026-12-07).
 *
 * Syscalls (S3 block):
 *   17 spawn_ex   int32_t spawn_ex(const nx_spawn_args_t *args)   (audited)
 *   19 wait_ex    int32_t wait_ex(int32_t pid, int32_t *status, uint32_t flags)
 *
 * Fixed-width types and no kernel includes, so nxlibc, the desktop and the
 * shell can use this header as is. Layouts here are frozen once 1.0 ships.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_NX_PROC_H
#define NEOLYX_NX_PROC_H

#include <stdint.h>

/* spawn_ex flags */
#define NX_SPAWN_WAITABLE    0x1u  /* same as SPAWN_WAITABLE: keep the child for wait/wait_ex */
#define NX_SPAWN_NEW_JOB     0x2u  /* the child starts a new job: job id = child's pid */
#define NX_SPAWN_LOG_STDIO   0x4u  /* unmapped fd 0 = null, unmapped fd 1 and 2 = kernel log */
#define NX_SPAWN_FLAGS_ALL   0x7u
#define NX_SPAWN_FD_MAX      16    /* fd map entries */

/* Argument limits shared by spawn_ex (section 4.4) */
#define NX_SPAWN_ARGV_MAX    256   /* argv entries */
#define NX_SPAWN_ENVP_MAX    256   /* envp entries */
#define NX_SPAWN_STR_MAX     4096  /* bytes in one string, with its NUL */
#define NX_SPAWN_STRS_TOTAL  65536 /* bytes in all strings, with their NULs */

typedef struct {
    int32_t child_fd;         /* 0..63, each at most once */
    int32_t parent_fd;        /* an open fd of the caller */
} nx_spawn_fd_t;

typedef struct {
    uint32_t size;            /* sizeof(nx_spawn_args_t) the caller was built with */
    uint32_t flags;           /* NX_SPAWN_* */
    uint64_t path;            /* user pointer: program path */
    uint64_t argv;            /* user pointer: NULL-terminated string array, or 0 */
    uint64_t envp;            /* user pointer: NULL-terminated "KEY=VALUE" array, or 0 */
    uint64_t fd_map;          /* user pointer: nx_spawn_fd_t[fd_count], or 0 */
    uint32_t fd_count;        /* 0..NX_SPAWN_FD_MAX */
    uint32_t job;             /* 0 = caller's job; else a job id. 0 with NEW_JOB */
    uint64_t cwd;             /* user pointer: working directory, or 0 = caller's */
} nx_spawn_args_t;            /* v1: 56 bytes */

#define NX_SPAWN_ARGS_V1_SIZE 56u

_Static_assert(sizeof(nx_spawn_fd_t) == 8, "nx_spawn_fd_t is 8 bytes");
_Static_assert(sizeof(nx_spawn_args_t) == NX_SPAWN_ARGS_V1_SIZE, "nx_spawn_args_t v1 is 56 bytes");

/* wait_ex flags */
#define NX_WAIT_NOHANG       0x1u

/* Exit statuses the kernel sets (besides the code passed to exit) */
#define NX_STATUS_HANGUP     129   /* PTY master closed */
#define NX_STATUS_INTERRUPT  130   /* Ctrl-C */
#define NX_STATUS_KILLED     137   /* proc.kill KILL */
#define NX_STATUS_TERM       143   /* TERM deadline passed */
/* 128 + vector after a CPU exception */

#endif /* NEOLYX_NX_PROC_H */
