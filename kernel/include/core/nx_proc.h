/*
 * NeolyxOS process ABI (public): start, wait, list, end, priority, counters
 * Spec: docs/kernel/proposals/beta-process-abi.md, sections 7 and 9
 * (approved by the owner 2026-11-01).
 *
 * Syscalls (S3 block):
 *   17 spawn_ex   int32_t spawn_ex(const nx_spawn_args_t *args)   (audited)
 *   19 wait_ex    int32_t wait_ex(int32_t pid, int32_t *status, uint32_t flags)
 *   51 uname        int uname(nx_uname_t *buf)
 *   52 sys.stats    int sys_stats(nx_sys_stats_t *buf, uint32_t size)
 *   53 proc.list    int32_t proc_list(nx_proc_entry_t *buf, uint32_t max, uint32_t entry_size)
 *   54 proc.info    int proc_info(uint32_t pid, nx_proc_entry_t *buf, uint32_t entry_size)
 *   55 proc.kill    int proc_kill(uint32_t pid, uint32_t mode, uint32_t grace_ms)  (audited)
 *   56 proc.setprio int proc_setprio(uint32_t pid, uint32_t level)                 (audited)
 *
 * Test NX_ABI_FLAG_PROC in nx_abi_info_t.flags (syscall 0) before relying
 * on 51-56.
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

/* abi.query flag: uname, sys.stats and proc.* (51-56) are available */
#define NX_ABI_FLAG_PROC     0x0100u

/* spawn_ex flags */
#define NX_SPAWN_WAITABLE    0x1u  /* same as SPAWN_WAITABLE: keep the child for wait/wait_ex */
#define NX_SPAWN_NEW_JOB     0x2u  /* the child starts a new job: job id = child's pid */
#define NX_SPAWN_LOG_STDIO   0x4u  /* unmapped fd 0 = null, unmapped fd 1 and 2 = kernel log */
#define NX_SPAWN_GRANT_PROC_ADMIN 0x8u /* the child may end and lower any non-system process.
                                        * Only a system caller may set it (-EPERM); never
                                        * inherited, dropped by exec, logged on every use */
#define NX_SPAWN_FG          0x10u /* the child's job becomes the foreground job of the PTY
                                    * open at pty_fd, before the child can run. Needs the
                                    * v2 struct (-EINVAL). A failed spawn changes nothing */
#define NX_SPAWN_FLAGS_ALL   0x1Fu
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
    /* v1 ends here (56 bytes); callers built with it keep working */
    int32_t  pty_fd;          /* NX_SPAWN_FG: an open PTY fd of the caller; else ignored */
    uint32_t reserved;        /* 0 */
} nx_spawn_args_t;            /* v2: 64 bytes */

#define NX_SPAWN_ARGS_V1_SIZE 56u
#define NX_SPAWN_ARGS_V2_SIZE 64u

_Static_assert(sizeof(nx_spawn_fd_t) == 8, "nx_spawn_fd_t is 8 bytes");
_Static_assert(sizeof(nx_spawn_args_t) == NX_SPAWN_ARGS_V2_SIZE, "nx_spawn_args_t v2 is 64 bytes");
_Static_assert(__builtin_offsetof(nx_spawn_args_t, pty_fd) == NX_SPAWN_ARGS_V1_SIZE, "v1 is the first 56 bytes");

/* wait_ex flags */
#define NX_WAIT_NOHANG       0x1u

/* Exit statuses the kernel sets (besides the code passed to exit) */
#define NX_STATUS_HANGUP     129   /* PTY master closed */
#define NX_STATUS_INTERRUPT  130   /* Ctrl-C */
#define NX_STATUS_KILLED     137   /* proc.kill KILL */
#define NX_STATUS_TERM       143   /* TERM deadline passed */
/* 128 + vector after a CPU exception */

/* ============ uname (51) ============ */

typedef struct {
    uint32_t size;            /* in: bytes the caller has; out: bytes the kernel filled */
    uint32_t version;         /* 1 */
    char sysname[32];         /* "NeolyxOS" */
    char release[32];         /* e.g. "1.0.0" */
    char build[64];           /* build id */
    char machine[16];         /* "x86_64" */
    char nodename[64];        /* host name */
} nx_uname_t;                 /* v1: 216 bytes; all strings NUL-terminated */

#define NX_UNAME_V1_SIZE     216u

/* ============ sys.stats (52) ============ */

#define NX_SYS_STATS_MAX_CPUS 16

/* The *_ms values are cumulative: a client takes the difference of two
 * samples. busy_ms + idle_ms = uptime_ms * cpu_count. */
typedef struct {
    uint32_t size;            /* bytes the kernel filled */
    uint32_t version;         /* 1 */
    uint32_t cpu_count;
    uint32_t proc_count;      /* processes proc.list reports */
    uint32_t thread_count;
    uint32_t reserved;
    uint64_t uptime_ms;
    uint64_t busy_ms;         /* non-idle core time, all cores */
    uint64_t idle_ms;         /* idle core time, all cores */
    uint64_t mem_total;       /* bytes */
    uint64_t mem_free;        /* bytes */
    uint64_t core_busy_ms[NX_SYS_STATS_MAX_CPUS];
    uint32_t open_files;      /* open files in the system */
    uint32_t pipes;           /* live pipes */
    uint32_t ptys;            /* live PTY pairs */
    uint32_t reserved2;
    uint64_t mmap_bytes;      /* bytes mapped by mmap, all processes */
} nx_sys_stats_t;             /* v1: 216 bytes */

#define NX_SYS_STATS_V1_SIZE 216u

/* ============ proc.list (53), proc.info (54) ============ */

#define NX_PROC_NAME_MAX     64

/* nx_proc_entry_t.state */
#define NX_PROC_STATE_CREATED   0u
#define NX_PROC_STATE_READY     1u
#define NX_PROC_STATE_RUNNING   2u
#define NX_PROC_STATE_BLOCKED   3u
#define NX_PROC_STATE_SLEEPING  4u
#define NX_PROC_STATE_ZOMBIE    5u    /* ended, not yet collected by its parent */

/* nx_proc_entry_t.flags */
#define NX_PROC_F_KERNEL        0x0001u
#define NX_PROC_F_USER          0x0002u
#define NX_PROC_F_SYSTEM        0x0004u  /* protected: cannot be ended */
#define NX_PROC_F_DETACHED      0x0008u
#define NX_PROC_F_TERM_PENDING  0x0010u  /* proc.kill TERM: save and exit now */

typedef struct {
    uint32_t pid;             /* 0 = the idle process */
    uint32_t ppid;
    uint32_t state;           /* NX_PROC_STATE_* */
    uint32_t flags;           /* NX_PROC_F_* */
    uint32_t priority;        /* informational: 64 system, 112 foreground, 144 background */
    uint32_t threads;         /* 1 until threads share a process */
    uint32_t uid;             /* 0 until the kernel has users */
    uint32_t job;
    uint64_t cpu_time_ms;
    uint64_t start_ms;        /* since boot; pid + start_ms names one process */
    uint64_t resident_bytes;  /* user pages (mmap included) + kernel stack */
    char     name[NX_PROC_NAME_MAX];   /* NUL-terminated */
} nx_proc_entry_t;            /* v1: 120 bytes */

#define NX_PROC_ENTRY_V1_SIZE  120u
#define NX_PROC_ENTRY_SIZE_MAX 4096u  /* largest entry_size accepted */
#define NX_PROC_LIST_MAX       256u   /* largest max accepted */

/* ============ proc.kill (55) ============ */

#define NX_PROC_KILL_TERM    0u       /* ask: ends at the latest after grace_ms */
#define NX_PROC_KILL_KILL    1u       /* now; grace_ms must be 0 */
#define NX_PROC_KILL_JOB     0x100u   /* or-ed in: pid is a job id; returns the number ended */

#define NX_PROC_GRACE_DEFAULT_MS 3000u    /* used for grace_ms 0 */
#define NX_PROC_GRACE_MAX_MS     60000u

/* ============ proc.setprio (56) ============ */

#define NX_PRIO_NORMAL       0u       /* the class follows focus (proc.set_class) */
#define NX_PRIO_LOW          1u       /* background queue, whatever the focus */

_Static_assert(sizeof(nx_uname_t) == NX_UNAME_V1_SIZE, "nx_uname_t v1 is 216 bytes");
_Static_assert(sizeof(nx_sys_stats_t) == NX_SYS_STATS_V1_SIZE, "nx_sys_stats_t v1 is 216 bytes");
_Static_assert(sizeof(nx_proc_entry_t) == NX_PROC_ENTRY_V1_SIZE, "nx_proc_entry_t v1 is 120 bytes");

#endif /* NEOLYX_NX_PROC_H */
