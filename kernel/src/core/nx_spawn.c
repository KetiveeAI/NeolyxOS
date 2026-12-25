/*
 * NeolyxOS spawn_ex (17) and wait_ex (19)
 *
 * Spec: docs/kernel/proposals/beta-process-abi.md, section 7
 * (approved by the owner 2026-11-01; implementation approved 2026-12-07).
 *
 * spawn_ex starts a program with an fd map, argv, envp, a working directory
 * and a job. Every check happens before the child exists: on any error no
 * process is created and no reference is left behind.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "core/nx_proc.h"
#include "core/nx_procinfo.h"
#include "core/nx_stream.h"
#include "core/nx_file.h"
#include "core/process.h"
#include "core/syscall.h"
#include "fs/vfs.h"
#include "mm/kheap.h"

extern void serial_puts(const char *s);

static void log_dec(int64_t v) {
    char buf[22];
    int i = 21;
    int neg = v < 0;
    uint64_t u = neg ? (uint64_t)(-(v + 1)) + 1u : (uint64_t)v;
    buf[i] = '\0';
    if (u == 0) buf[--i] = '0';
    while (u > 0 && i > 1) { buf[--i] = (char)('0' + (u % 10)); u /= 10; }
    if (neg) buf[--i] = '-';
    serial_puts(&buf[i]);
}

/* Strings copied in from user memory: one buffer, NX_SPAWN_STRS_TOTAL bytes. */
typedef struct {
    char    *buf;
    uint32_t used;
} strpool_t;

/*
 * Copy a NULL-terminated user string array into the pool.
 * @return count, or -EFAULT / -E2BIG
 */
static int copy_strv(uint64_t uvec, strpool_t *pool, const char **out, int max) {
    int n = 0;
    if (uvec == 0) return 0;
    for (;;) {
        uint64_t up;
        if (syscall_copy_from_user(&up, (const void *)(uvec + (uint64_t)n * 8), sizeof(up)) != 0) {
            return -EFAULT;
        }
        if (up == 0) break;
        if (n >= max) return -E2BIG;
        uint32_t left = NX_SPAWN_STRS_TOTAL - pool->used;
        uint32_t cap = left < NX_SPAWN_STR_MAX ? left : NX_SPAWN_STR_MAX;
        if (cap == 0) return -E2BIG;
        int len = syscall_strncpy_from_user(pool->buf + pool->used, (const char *)up, cap);
        if (len < 0) return (len == -ENAMETOOLONG) ? -E2BIG : len;
        out[n++] = pool->buf + pool->used;
        pool->used += (uint32_t)len + 1;
    }
    out[n] = NULL;
    return n;
}

static int proc_alive(const process_t *p) {
    return p && p->state != PROC_STATE_ZOMBIE && p->state != PROC_STATE_DEAD;
}

/* 1 when job is the job of a live child of proc (section 7.1). */
static int job_of_child(const process_t *proc, uint32_t job) {
    for (uint32_t pid = 1; pid < MAX_PROCESSES; pid++) {
        process_t *c = process_get(pid);
        if (proc_alive(c) && c->ppid == proc->pid && c->job == job) return 1;
    }
    return 0;
}

/* int32_t spawn_ex(const nx_spawn_args_t *args) - audited */
int64_t sys_spawn_ex_impl(uint64_t uargs, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    process_t *proc = process_current();
    if (!proc) return -EPERM;

    /* Versioned struct: read size first, then min(size, v2) bytes */
    uint32_t size = 0;
    if (syscall_copy_from_user(&size, (const void *)uargs, sizeof(size)) != 0) return -EFAULT;
    if (size < NX_SPAWN_ARGS_V1_SIZE) return -EINVAL;
    int v2 = size >= NX_SPAWN_ARGS_V2_SIZE;
    nx_spawn_args_t a;
    a.pty_fd = -1;
    a.reserved = 0;
    if (syscall_copy_from_user(&a, (const void *)uargs,
                               v2 ? NX_SPAWN_ARGS_V2_SIZE : NX_SPAWN_ARGS_V1_SIZE) != 0) {
        return -EFAULT;
    }

    if (a.flags & ~(uint32_t)NX_SPAWN_FLAGS_ALL) return -EINVAL;
    if (((a.flags & NX_SPAWN_FG) && !v2) || a.reserved != 0) return -EINVAL;
    if (a.fd_count > NX_SPAWN_FD_MAX) return -EINVAL;
    if (a.fd_count && !a.fd_map) return -EINVAL;
    if ((a.flags & NX_SPAWN_NEW_JOB) && a.job != 0) return -EINVAL;
    if ((a.flags & NX_SPAWN_GRANT_PROC_ADMIN) && !(proc->flags & PROC_FLAG_SYSTEM)) {
        if (nx_proc_refusal_log(proc)) {
            serial_puts("[SPAWN_EX] DENIED PID ");
            log_dec(proc->pid);
            serial_puts(": only a system process may grant process control (-EPERM)\n");
        }
        return -EPERM;
    }

    char path[NX_PATH_MAX];
    int rc = nx_path_from_user(proc, (const char *)a.path, path);
    if (rc < 0) return rc;

    char cwd[NX_PATH_MAX];
    int have_cwd = 0;
    if (a.cwd) {
        rc = nx_path_from_user(proc, (const char *)a.cwd, cwd);
        if (rc < 0) return rc;
        vfs_node_t node;
        int vr = vfs_stat(cwd, &node);
        if (vr != VFS_OK) return nx_errno_from_vfs(vr);
        if (node.type != VFS_DIRECTORY) return -ENOTDIR;
        have_cwd = 1;
    }

    if (a.job && !job_of_child(proc, a.job)) {
        serial_puts("[SPAWN_EX] DENIED PID ");
        log_dec(proc->pid);
        serial_puts(": job ");
        log_dec(a.job);
        serial_puts(" is not the job of one of its children (-EPERM)\n");
        return -EPERM;
    }

    nx_file_t *fg_pty = NULL;
    if (a.flags & NX_SPAWN_FG) {
        fg_pty = nx_fd_get(proc, a.pty_fd);
        if (!fg_pty) return -EBADF;
        rc = nx_pty_fg_check(fg_pty);
        if (rc < 0) return rc;
    }

    /* The fd map: each child fd once, each parent fd open */
    nx_spawn_fd_t map[NX_SPAWN_FD_MAX];
    if (a.fd_count &&
        syscall_copy_from_user(map, (const void *)a.fd_map, a.fd_count * sizeof(nx_spawn_fd_t)) != 0) {
        return -EFAULT;
    }

    process_spawn_opts_t *opts = (process_spawn_opts_t *)kzalloc(sizeof(process_spawn_opts_t));
    strpool_t pool = { (char *)kmalloc(NX_SPAWN_STRS_TOTAL), 0 };
    const char **argv = (const char **)kmalloc((NX_SPAWN_ARGV_MAX + 1) * sizeof(char *));
    const char **envp = (const char **)kmalloc((NX_SPAWN_ENVP_MAX + 1) * sizeof(char *));
    nx_file_t *made_null = NULL, *made_log = NULL;
    int64_t result;

    if (!opts || !pool.buf || !argv || !envp) { result = -ENOMEM; goto out; }

    for (uint32_t i = 0; i < a.fd_count; i++) {
        int32_t cfd = map[i].child_fd;
        if (cfd < 0 || cfd >= NX_FD_MAX || opts->fds[cfd]) { result = -EINVAL; goto out; }
        nx_file_t *f = nx_fd_get(proc, map[i].parent_fd);
        if (!f) { result = -EBADF; goto out; }
        opts->fds[cfd] = f;
    }

    int argc = copy_strv(a.argv, &pool, argv, NX_SPAWN_ARGV_MAX);
    if (argc < 0) { result = argc; goto out; }
    int envc = copy_strv(a.envp, &pool, envp, NX_SPAWN_ENVP_MAX);
    if (envc < 0) { result = envc; goto out; }

    if (a.flags & NX_SPAWN_LOG_STDIO) {
        if (!opts->fds[0]) {
            made_null = nx_null_file_create();
            if (!made_null) { result = -ENOMEM; goto out; }
            opts->fds[0] = made_null;
        }
        if (!opts->fds[1] || !opts->fds[2]) {
            made_log = nx_log_file_create();
            if (!made_log) { result = -ENOMEM; goto out; }
            if (!opts->fds[1]) opts->fds[1] = made_log;
            if (!opts->fds[2]) opts->fds[2] = made_log;
            opts->log_file = made_log;
        }
    }

    opts->envc = envc;
    opts->envp = envp;
    opts->max_args = NX_SPAWN_ARGV_MAX;
    opts->max_len = NX_SPAWN_STR_MAX;
    opts->new_job = (a.flags & NX_SPAWN_NEW_JOB) ? 1 : 0;
    opts->job = a.job;
    opts->proc_admin = (a.flags & NX_SPAWN_GRANT_PROC_ADMIN) ? 1 : 0;
    opts->cwd = have_cwd ? cwd : NULL;
    opts->fg_pty = fg_pty;

    uint32_t pflags = (a.flags & NX_SPAWN_WAITABLE) ? 0 : PROC_FLAG_DETACHED;
    result = process_spawn_file_ex(path, argc, argc ? argv : NULL, pflags, opts);

    serial_puts("[SPAWN_EX] PID ");
    log_dec(proc->pid);
    serial_puts(" '");
    serial_puts(path);
    if (result > 0) {
        process_t *c = process_get((uint32_t)result);
        serial_puts("' -> PID ");
        log_dec(result);
        serial_puts(" job ");
        log_dec(c ? c->job : 0);
        serial_puts(" fds ");
        log_dec(a.fd_count);
        if (a.flags & NX_SPAWN_LOG_STDIO) serial_puts(" log-stdio");
        if (a.flags & NX_SPAWN_GRANT_PROC_ADMIN) serial_puts(" GRANT proc-admin");
        if (a.flags & NX_SPAWN_FG) serial_puts(" foreground");
        serial_puts("\n");
    } else {
        serial_puts("' refused (");
        log_dec(result);
        serial_puts(")\n");
    }
    /* System calls do not sleep here, so the child has not run yet */
    if (result > 0 && fg_pty) nx_pty_fg_started(fg_pty);

out:
    /* The child holds its own references; drop the ones made here */
    if (made_null) nx_file_unref(made_null);
    if (made_log) nx_file_unref(made_log);
    if (opts) kfree(opts);
    if (pool.buf) kfree(pool.buf);
    if (argv) kfree(argv);
    if (envp) kfree(envp);
    return result;
}

/* int32_t wait_ex(int32_t pid, int32_t *status, uint32_t flags) */
int64_t sys_wait_ex_impl(uint64_t pid, uint64_t ustatus, uint64_t flags, uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    int32_t p = (int32_t)pid;
    if (flags & ~(uint64_t)NX_WAIT_NOHANG) return -EINVAL;
    if (p == 0 || p < -1) return -EINVAL;
    if (ustatus && syscall_validate_ptr((void *)ustatus, sizeof(int32_t), 1) != 0) return -EFAULT;

    int status = 0;
    int32_t r = process_wait_ex(p, &status, (flags & NX_WAIT_NOHANG) ? 1 : 0);
    if (r > 0 && ustatus) {
        int32_t s32 = status;
        if (syscall_copy_to_user((void *)ustatus, &s32, sizeof(s32)) != 0) return -EFAULT;
    }
    return r;
}
