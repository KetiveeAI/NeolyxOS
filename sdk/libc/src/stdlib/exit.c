/*
 * nxlibc - program termination: exit, atexit, quick_exit, _Exit, abort.
 *
 * exit() runs the exiting thread's thread_local destructors, then atexit
 * and __cxa_atexit handlers in reverse order of registration, flushes
 * and closes every stream, then ends the process. abort() writes a line
 * to the kernel debug log, does not flush streams (ISO C leaves that
 * open; unflushed data may belong to a damaged state), and ends the
 * process with status NXC_ABORT_STATUS (134).
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdlib.h>
#include <errno.h>
#include <nx/sys.h>
#include "../internal.h"

#define ATEXIT_MAX      32      /* quick_exit handlers; ISO C requires at least 32 */
#define EXIT_STATIC     64      /* exit handlers kept without the heap */
#define NXC_ABORT_STATUS 134

/*
 * exit handlers: atexit(fn) and __cxa_atexit(fn, arg, dso) share one list
 * and run in reverse order of registration, as C and C++ require (C++
 * registers every static object's destructor with __cxa_atexit, so a
 * program can have thousands). The first EXIT_STATIC entries live in a
 * static table; later ones come from the heap.
 */
struct exit_entry {
    void (*fn)(void *);         /* NULL once run or finalized */
    void *arg;
    void *dso;
    int   plain;                /* 1: atexit's void (*)(void) */
    struct exit_entry *next;    /* towards older entries */
};

static struct exit_entry g_exit_static[EXIT_STATIC];
static int g_exit_static_n;
static struct exit_entry *g_exit_top;   /* newest entry */

static void (*g_quick[ATEXIT_MAX])(void);
static int g_quick_n;
static int g_exiting;

/* The one DSO of a static NeolyxOS program; C++ passes &__dso_handle */
void *__dso_handle = &__dso_handle;

int __cxa_atexit(void (*fn)(void *), void *arg, void *dso);
void __cxa_finalize(void *dso);

static int exit_push(void (*fn)(void *), void *arg, void *dso, int plain) {
    struct exit_entry *e;
    if (g_exit_static_n < EXIT_STATIC) {
        e = &g_exit_static[g_exit_static_n++];
    } else {
        e = malloc(sizeof(*e));
        if (!e) {
            __nxc_log("nxlibc: no memory to register an exit handler\n");
            errno = ENOMEM;
            return -1;
        }
    }
    e->fn = fn;
    e->arg = arg;
    e->dso = dso;
    e->plain = plain;
    e->next = g_exit_top;
    g_exit_top = e;
    return 0;
}

int atexit(void (*fn)(void)) {
    if (!fn) {
        errno = EINVAL;
        return -1;
    }
    return exit_push((void (*)(void *))(void *)fn, NULL, NULL, 1);
}

int __cxa_atexit(void (*fn)(void *), void *arg, void *dso) {
    if (!fn) {
        errno = EINVAL;
        return -1;
    }
    return exit_push(fn, arg, dso, 0);
}

static void run_entry(struct exit_entry *e) {
    void (*fn)(void *) = e->fn;
    if (!fn) return;
    e->fn = NULL;
    if (e->plain) ((void (*)(void))(void *)fn)();
    else fn(e->arg);
}

/* Runs the handlers registered for dso (all of them when dso is NULL),
 * newest first. A handler may register more handlers; they run too. */
void __cxa_finalize(void *dso) {
    for (;;) {
        struct exit_entry *e = g_exit_top;
        while (e && (!e->fn || (dso && e->dso != dso))) e = e->next;
        if (!e) return;
        run_entry(e);
    }
}

int at_quick_exit(void (*fn)(void)) {
    if (!fn) {
        errno = EINVAL;
        return -1;
    }
    if (g_quick_n >= ATEXIT_MAX) {
        errno = ENOMEM;
        return -1;
    }
    g_quick[g_quick_n++] = fn;
    return 0;
}

void __nxc_run_atexit(void) {
    /* thread_local destructors of the exiting thread come first (C++) */
    __nxc_thread_at_process_exit();
    __cxa_finalize(NULL);
}

_Noreturn void exit(int status) {
    if (g_exiting) {
        /* exit() called from an atexit handler: ISO C undefined; finish
         * without running the handlers again */
        __nxc_log("nxlibc: exit() called again during exit; ending now\n");
        __nxc_stdio_flush_all();
        nxsys_exit(status);
    }
    g_exiting = 1;
    __nxc_run_atexit();
    __nxc_stdio_flush_all();
    nxsys_exit(status);
}

_Noreturn void quick_exit(int status) {
    while (g_quick_n > 0) {
        void (*fn)(void) = g_quick[--g_quick_n];
        fn();
    }
    nxsys_exit(status);
}

_Noreturn void _Exit(int status) {
    nxsys_exit(status);
}

_Noreturn void abort(void) {
    __nxc_log("nxlibc: abort() called; ending the process\n");
    nxsys_exit(NXC_ABORT_STATUS);
}
