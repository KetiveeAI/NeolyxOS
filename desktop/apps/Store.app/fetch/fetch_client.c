/*
 * NeolyxOS Store - starts store-fetch and follows it (see fetch_client.h)
 *
 * Freestanding: used by the Store (desktop toolkit) and by fetchtest.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "fetch_client.h"

/* ============ Reading its lines ============ */

static const char *after(const char *s, const char *word) {
    while (*word) if (*s++ != *word++) return 0;
    return s;
}

static const char *number(const char *s, uint64_t *out) {
    uint64_t v = 0;
    int n = 0;
    while (*s >= '0' && *s <= '9') {
        if (++n > 18) return 0;
        v = v * 10 + (uint64_t)(*s++ - '0');
    }
    *out = v;
    return n ? s : 0;
}

/* 0, or -1 when it does not fit or is empty */
static int copy(char *dst, int cap, const char *src) {
    int n = 0;
    for (; src[n]; n++) {
        if (n >= cap - 1) { dst[0] = '\0'; return -1; }
        dst[n] = src[n];
    }
    dst[n] = '\0';
    return n ? 0 : -1;
}

static void fail(fetch_client_t *f, const char *word) {
    f->state = FETCH_FAILED;
    f->path[0] = '\0';
    if (copy(f->word, (int)sizeof(f->word), word) != 0) (void)copy(f->word, (int)sizeof(f->word), "unknown");
}

void fetch_line(fetch_client_t *f, const char *line) {
    const char *p;
    uint64_t a, b;
    if (f->state != FETCH_RUNNING && f->state != FETCH_RETRYING) return;    /* it has already ended */
    if ((p = after(line, "progress ")) && (p = number(p, &a)) && *p == ' ' && (p = number(p + 1, &b)) && !*p) {
        if (b && a > b) return;
        f->state = FETCH_RUNNING;
        f->done = a;
        f->total = b;
    } else if ((p = after(line, "retry ")) && (p = number(p, &a)) && !*p && a <= 3600) {
        f->state = FETCH_RETRYING;
        f->retry_s = (uint32_t)a;
    } else if ((p = after(line, "done /"))) {
        if (copy(f->path, (int)sizeof(f->path), p - 1) == 0) f->state = FETCH_DONE;
        else fail(f, "unknown");
    } else if ((p = after(line, "failed "))) {
        fail(f, p);
    }
}

int fetch_active(const fetch_client_t *f) { return f->state == FETCH_RUNNING || f->state == FETCH_RETRYING; }

#ifndef FETCH_CLIENT_HOST_TEST

#include "nxsyscall.h"
#include "nxpty.h"

/* End with the program of the last download: close the pipe, and wait for it,
 * or it stays as a dead process. Safe to call when there is none; the fd only
 * means something together with a pid (a zeroed struct has fd 0). */
static void hang_up(fetch_client_t *f) {
    int32_t status;
    if (f->pid <= 0) return;
    if (f->fd >= 0) nx_close(f->fd);
    f->fd = -1;
    (void)nx_wait_ex(f->pid, &status, 0);
    f->pid = 0;
}

static void stop_now(fetch_client_t *f) {
    (void)syscall3(55 /* proc.kill */, f->pid, 1 /* now */, 0);
    hang_up(f);
}

int fetch_start(fetch_client_t *f, const char *const *args, int count) {
    if (!f || !args || count < 1 || count > FETCH_ARGS_MAX || fetch_active(f)) return -1;
    const char *argv[FETCH_ARGS_MAX + 2];
    int32_t fds[2] = { -1, -1 };
    argv[0] = FETCH_PROGRAM;
    for (int i = 0; i < count; i++) {
        if (!args[i]) return -1;
        argv[i + 1] = args[i];
    }
    argv[count + 1] = 0;

    /* Its last line may have been read before it ended, so that fetch_poll
     * was not called again. It has nothing left to do: do not wait for more. */
    if (f->pid > 0) stop_now(f);
    f->done = f->total = 0;
    f->retry_s = 0;
    f->path[0] = f->word[0] = '\0';
    f->len = f->skip = 0;
    f->pid = 0;
    f->fd = -1;
    /* Only our reads must not block; the program waits when the pipe is full */
    if (syscall2(16 /* pipe */, (int64_t)(uintptr_t)fds, 0) != 0) {
        fail(f, "start");
        return -1;
    }
    (void)nx_fd_ctl(fds[0], NX_FD_SET_STATUS, NX_O_NONBLOCK);
    nx_spawn_fd_t map = { 1, fds[1] };
    nx_spawn_args_t a = { 0 };
    a.size = sizeof(a);
    a.flags = NX_SPAWN_WAITABLE | NX_SPAWN_LOG_STDIO;
    a.path = (uint64_t)(uintptr_t)FETCH_PROGRAM;
    a.argv = (uint64_t)(uintptr_t)argv;
    a.fd_map = (uint64_t)(uintptr_t)&map;
    a.fd_count = 1;
    int pid = nx_spawn_ex(&a);
    nx_close(fds[1]);
    if (pid <= 0) {
        nx_close(fds[0]);
        fail(f, "start");
        return -1;
    }
    f->pid = pid;
    f->fd = fds[0];
    f->state = FETCH_RUNNING;
    return 0;
}

int fetch_poll(fetch_client_t *f) {
    char buf[512];
    int changed = 0;
    if (!f || f->fd < 0 || !f->pid) return 0;
    /* Bounded: a program that never stops talking must not hold the window */
    for (int round = 0; round < 16; round++) {
        int64_t n = nx_read(f->fd, buf, sizeof(buf));
        if (n == -11) return changed;                       /* -EAGAIN: nothing now */
        if (n <= 0 || n > (int64_t)sizeof(buf)) {           /* it ended */
            if (fetch_active(f)) fail(f, "ended");
            hang_up(f);
            return 1;
        }
        for (int64_t i = 0; i < n; i++) {
            if (buf[i] != '\n') {
                if (f->len < (int)sizeof(f->line) - 1) f->line[f->len++] = buf[i];
                else f->skip = 1;
                continue;
            }
            f->line[f->len] = '\0';
            if (!f->skip) fetch_line(f, f->line);
            f->len = f->skip = 0;
            changed = 1;
        }
    }
    return changed;
}

void fetch_stop(fetch_client_t *f) {
    if (!f || f->pid <= 0) return;
    stop_now(f);
    f->state = FETCH_IDLE;
}

#endif /* FETCH_CLIENT_HOST_TEST */
