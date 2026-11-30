/*
 * nxlibc - <nx/thread.h>: threads, mutexes, condition variables, once,
 * thread-specific storage.
 *
 * This is the threading API NeolyxOS programs (and the C++ runtime,
 * sdk/cxx) build on. It is NeolyxOS's own API, not POSIX threads.
 *
 * Implementation today: user-level threads inside one process
 * (src/thread/). The kernel has no thread syscalls yet (numbers 70-89 are
 * unallocated, docs/kernel/syscall-registry.md), so:
 *
 *   - Threads are cooperative. A thread runs until it blocks in this API
 *     (lock, wait, join, sleep) or calls nxthread_yield(). A loop that never
 *     calls into this API keeps every other thread of the process waiting.
 *   - A blocking kernel call (file read, nxsys_obj_wait, network receive)
 *     stops every thread of the process until it returns. Prefer timed
 *     waits in event loops (for example nxw_wait_event with a timeout,
 *     then nxthread_yield()).
 *   - Only one thread runs at a time, so data races cannot tear memory, but
 *     programs must still lock correctly: the API keeps its contract when
 *     kernel threads replace this implementation.
 *   - errno is per thread (saved and restored at every switch).
 *
 * The functions, types and the contract below stay the same when kernel
 * threads arrive; only the scheduling properties above change.
 *
 * Return values: 0 on success, a negative NeolyxOS errno on failure (the
 * convention of nxsys_* and libnxwindow). errno is not changed. Misuse that
 * would corrupt state (unlocking a mutex another thread holds, destroying a
 * locked mutex, joining yourself) returns an error and is logged with an
 * "nxthread:" prefix to the kernel debug log.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXLIBC_NX_THREAD_H
#define NXLIBC_NX_THREAD_H

#include <nx/cdefs.h>

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NXTHREAD_API_MAJOR 1
#define NXTHREAD_API_MINOR 0

/* ---- Threads ---- */

typedef struct nxthread nxthread;   /* opaque */
typedef nxthread *nxthread_t;

#define NXTHREAD_STACK_DEFAULT  (512u * 1024u)  /* bytes */
#define NXTHREAD_STACK_MIN      (16u * 1024u)
#define NXTHREAD_STACK_MAX      (64u * 1024u * 1024u)
#define NXTHREAD_MAX            256u            /* live threads per process, main included */

typedef void *(*nxthread_fn)(void *arg);

/* Starts fn(arg) in a new thread. stack_size 0 means NXTHREAD_STACK_DEFAULT;
 * other values are rounded up to 16 bytes and must lie in
 * [NXTHREAD_STACK_MIN, NXTHREAD_STACK_MAX]. The new thread is runnable; it
 * first runs when the caller blocks or yields.
 * -EINVAL (out or fn NULL, bad stack size), -EAGAIN (NXTHREAD_MAX reached),
 * -ENOMEM. */
int nxthread_create(nxthread_t *out, nxthread_fn fn, void *arg, size_t stack_size);

/* Waits for t to end and stores its result in *result (may be NULL). Each
 * thread is joined or detached exactly once.
 * -EINVAL (t NULL, not joinable, already being joined), -EDEADLK (t is the
 * calling thread), -ESRCH (t is not a live thread of this process). */
int nxthread_join(nxthread_t t, void **result);

/* t's resources are released when it ends; it can no longer be joined.
 * -EINVAL, -ESRCH as for join. */
int nxthread_detach(nxthread_t t);

/* Ends the calling thread with result. Thread-specific storage
 * destructors and thread_local destructors run first. Called from the main
 * thread it ends the whole process with exit(0), as returning from main
 * does. */
__NXC_NORETURN void nxthread_exit(void *result);

nxthread_t nxthread_self(void);

/* A process-unique, never reused thread number; the main thread is 1. */
uint64_t nxthread_id(nxthread_t t);

/* Lets other runnable threads run. */
void nxthread_yield(void);

/* Sleeps at least ms milliseconds; other threads run meanwhile. */
void nxthread_sleep_ms(uint64_t ms);

/* Threads that can run in parallel: 1 until there are kernel threads. */
unsigned nxthread_hardware_concurrency(void);

/* Milliseconds since boot (monotonic; the clock behind every timed wait). */
uint64_t nxthread_now_ms(void);

/* ---- Mutexes ---- */

/* Zero-initialised storage (or NXMUTEX_INIT) is a valid, unlocked,
 * non-recursive mutex. Do not copy a mutex. */
typedef struct nxmutex {
    uint32_t  kind;             /* NXMUTEX_PLAIN or NXMUTEX_RECURSIVE */
    uint32_t  count;            /* recursion depth while locked */
    nxthread *owner;            /* NULL when unlocked */
    nxthread *wait_head;        /* threads waiting to lock, FIFO */
    nxthread *wait_tail;
    uint64_t  reserved[2];
} nxmutex_t;

#define NXMUTEX_PLAIN       0u
#define NXMUTEX_RECURSIVE   1u
#define NXMUTEX_INIT            { NXMUTEX_PLAIN, 0, 0, 0, 0, { 0, 0 } }
#define NXMUTEX_RECURSIVE_INIT  { NXMUTEX_RECURSIVE, 0, 0, 0, 0, { 0, 0 } }

int nxmutex_init(nxmutex_t *m, uint32_t kind);     /* -EINVAL */
int nxmutex_destroy(nxmutex_t *m);                 /* -EBUSY when locked or waited on */
int nxmutex_lock(nxmutex_t *m);                    /* -EDEADLK: plain mutex already held by the caller */
int nxmutex_trylock(nxmutex_t *m);                 /* -EBUSY when held */
/* Waits until deadline_ms (nxthread_now_ms clock). -ETIMEDOUT. */
int nxmutex_timedlock(nxmutex_t *m, uint64_t deadline_ms);
int nxmutex_unlock(nxmutex_t *m);                  /* -EPERM: not held by the caller */

/* ---- Condition variables ---- */

/* Zero-initialised storage (or NXCOND_INIT) is valid. */
typedef struct nxcond {
    nxthread *wait_head;
    nxthread *wait_tail;
    uint64_t  reserved[2];
} nxcond_t;

#define NXCOND_INIT { 0, 0, { 0, 0 } }

int nxcond_init(nxcond_t *c);
int nxcond_destroy(nxcond_t *c);                   /* -EBUSY when waited on */
/* Unlocks m, waits for a signal, locks m again. m must be held by the
 * caller (-EPERM). Spurious wake-ups are allowed: wait in a loop. */
int nxcond_wait(nxcond_t *c, nxmutex_t *m);
/* As nxcond_wait, giving up at deadline_ms (nxthread_now_ms clock) with
 * -ETIMEDOUT; m is locked again in every case. */
int nxcond_timedwait(nxcond_t *c, nxmutex_t *m, uint64_t deadline_ms);
int nxcond_signal(nxcond_t *c);
int nxcond_broadcast(nxcond_t *c);

/* ---- Once ---- */

typedef struct nxonce { uint32_t state; uint32_t reserved; } nxonce_t;
#define NXONCE_INIT { 0, 0 }

/* Runs fn exactly once per nxonce_t; concurrent callers wait until it has
 * returned. -EINVAL (NULL arguments). */
int nxonce(nxonce_t *once, void (*fn)(void));

/* ---- Thread-specific storage ---- */

typedef uint32_t nxtls_key_t;
#define NXTLS_KEYS_MAX 128u

/* dtor (may be NULL) runs at thread exit for every non-NULL value, up to
 * 4 rounds. -EAGAIN when all keys are in use. */
int   nxtls_key_create(nxtls_key_t *key, void (*dtor)(void *));
int   nxtls_key_delete(nxtls_key_t key);           /* -EINVAL */
void *nxtls_get(nxtls_key_t key);                  /* NULL for a bad key */
int   nxtls_set(nxtls_key_t key, const void *value); /* -EINVAL, -ENOMEM */

/* Runs dtor(obj) when the calling thread ends (the main thread: at exit,
 * before atexit handlers registered earlier). Used for C++ thread_local
 * destructors (__cxa_thread_atexit). -ENOMEM. */
int nxthread_atexit(void (*dtor)(void *), void *obj);

#ifdef __cplusplus
}
#endif

#endif /* NXLIBC_NX_THREAD_H */
