/*
 * nxlibc host test: threads (nx/thread.h, src/thread).
 *
 * Covers create/join/detach, results, errno per thread, mutex FIFO
 * hand-off, recursive mutexes, error returns on misuse, condition
 * variables (signal, broadcast, timed wait), timed mutex lock, sleep,
 * once, thread-specific storage with destructors, nxthread_atexit,
 * emulated TLS (__emutls_get_address), many threads, stale handles, and
 * a producer/consumer queue stress run.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <nx/thread.h>
#include <errno.h>
#include <stdlib.h>
#include <stdint.h>
#include "libc_test.h"

/* ---- create / join / results / errno ---- */

static void *ret_arg_plus_one(void *arg) {
    return (void *)((uintptr_t)arg + 1);
}

static void *errno_thread(void *arg) {
    errno = (int)(uintptr_t)arg;
    nxthread_yield();
    nxthread_yield();
    return (void *)(uintptr_t)errno;
}

static void test_basic(void) {
    nxthread_t t;
    void *r = NULL;
    CHECK_INT(nxthread_create(&t, ret_arg_plus_one, (void *)41, 0), 0);
    CHECK(nxthread_id(t) >= 2);
    CHECK_INT(nxthread_id(nxthread_self()), 1);
    CHECK_INT(nxthread_join(t, &r), 0);
    CHECK_INT((uintptr_t)r, 42);
    /* joined: the handle is stale now */
    CHECK_INT(nxthread_join(t, &r), -ESRCH);
    CHECK_INT(nxthread_detach(t), -ESRCH);
    CHECK_INT(nxthread_join(nxthread_self(), NULL), -EDEADLK);
    CHECK_INT(nxthread_create(NULL, ret_arg_plus_one, NULL, 0), -EINVAL);
    CHECK_INT(nxthread_create(&t, NULL, NULL, 0), -EINVAL);
    CHECK_INT(nxthread_create(&t, ret_arg_plus_one, NULL, 100), -EINVAL);
    CHECK_INT(nxthread_create(&t, ret_arg_plus_one, NULL, NXTHREAD_STACK_MAX + 16), -EINVAL);
    CHECK_INT(nxthread_join(NULL, NULL), -EINVAL);
    CHECK_INT(nxthread_join((nxthread_t)(uintptr_t)0x1234, NULL), -ESRCH);

    /* errno is per thread */
    nxthread_t a, b;
    errno = 7;
    CHECK_INT(nxthread_create(&a, errno_thread, (void *)11, 0), 0);
    CHECK_INT(nxthread_create(&b, errno_thread, (void *)22, 0), 0);
    void *ra, *rb;
    CHECK_INT(nxthread_join(a, &ra), 0);
    CHECK_INT(nxthread_join(b, &rb), 0);
    CHECK_INT((uintptr_t)ra, 11);
    CHECK_INT((uintptr_t)rb, 22);
    CHECK_INT(errno, 7);
}

/* ---- detach ---- */

static int g_detached_ran;
static void *detached_fn(void *arg) {
    (void)arg;
    g_detached_ran++;
    return NULL;
}

static void test_detach(void) {
    nxthread_t t;
    CHECK_INT(nxthread_create(&t, detached_fn, NULL, 0), 0);
    CHECK_INT(nxthread_detach(t), 0);
    CHECK_INT(nxthread_detach(t), -EINVAL);
    nxthread_sleep_ms(5);
    CHECK_INT(g_detached_ran, 1);
    /* freed after it ended */
    CHECK_INT(nxthread_join(t, NULL), -ESRCH);
    /* detach after it ended frees immediately */
    CHECK_INT(nxthread_create(&t, detached_fn, NULL, 0), 0);
    nxthread_yield();
    CHECK_INT(g_detached_ran, 2);
    CHECK_INT(nxthread_detach(t), 0);
    CHECK_INT(nxthread_join(t, NULL), -ESRCH);
}

/* ---- mutexes ---- */

static nxmutex_t g_m = NXMUTEX_INIT;
static int g_order[8];
static int g_order_n;

static void *lock_and_record(void *arg) {
    nxmutex_lock(&g_m);
    g_order[g_order_n++] = (int)(uintptr_t)arg;
    nxmutex_unlock(&g_m);
    return NULL;
}

static void test_mutex(void) {
    CHECK_INT(nxmutex_lock(&g_m), 0);
    CHECK_INT(nxmutex_lock(&g_m), -EDEADLK);
    CHECK_INT(nxmutex_trylock(&g_m), -EBUSY);
    nxthread_t t[4];
    for (int i = 0; i < 4; i++) CHECK_INT(nxthread_create(&t[i], lock_and_record, (void *)(uintptr_t)(i + 1), 0), 0);
    nxthread_yield();           /* all four block on the mutex, in order */
    CHECK_INT(g_order_n, 0);
    CHECK_INT(nxmutex_destroy(&g_m), -EBUSY);
    CHECK_INT(nxmutex_unlock(&g_m), 0);
    for (int i = 0; i < 4; i++) CHECK_INT(nxthread_join(t[i], NULL), 0);
    CHECK_INT(g_order_n, 4);
    for (int i = 0; i < 4; i++) CHECK_INT(g_order[i], i + 1);   /* FIFO hand-off */
    CHECK_INT(nxmutex_unlock(&g_m), -EPERM);
    CHECK_INT(nxmutex_destroy(&g_m), 0);

    nxmutex_t r = NXMUTEX_RECURSIVE_INIT;
    CHECK_INT(nxmutex_lock(&r), 0);
    CHECK_INT(nxmutex_lock(&r), 0);
    CHECK_INT(nxmutex_trylock(&r), 0);
    CHECK_INT(nxmutex_unlock(&r), 0);
    CHECK_INT(nxmutex_unlock(&r), 0);
    CHECK_INT(nxmutex_unlock(&r), 0);
    CHECK_INT(nxmutex_unlock(&r), -EPERM);

    nxmutex_t bad;
    CHECK_INT(nxmutex_init(&bad, 9), -EINVAL);
    bad.kind = 77;              /* garbage is refused, not used */
    CHECK_INT(nxmutex_lock(&bad), -EINVAL);
    CHECK_INT(nxmutex_lock(NULL), -EINVAL);
}

/* ---- timed lock ---- */

static nxmutex_t g_held = NXMUTEX_INIT;
static void *hold_for_a_while(void *arg) {
    (void)arg;
    nxmutex_lock(&g_held);
    nxthread_sleep_ms(60);
    nxmutex_unlock(&g_held);
    return NULL;
}

static void test_timedlock(void) {
    nxthread_t t;
    CHECK_INT(nxthread_create(&t, hold_for_a_while, NULL, 0), 0);
    nxthread_yield();
    uint64_t t0 = nxthread_now_ms();
    CHECK_INT(nxmutex_timedlock(&g_held, t0 + 20), -ETIMEDOUT);
    uint64_t waited = nxthread_now_ms() - t0;
    CHECK(waited >= 20 && waited < 55);
    CHECK_INT(nxmutex_timedlock(&g_held, nxthread_now_ms() + 2000), 0);
    CHECK(nxthread_now_ms() - t0 >= 55);
    CHECK_INT(nxmutex_unlock(&g_held), 0);
    CHECK_INT(nxthread_join(t, NULL), 0);
}

/* ---- condition variables ---- */

static nxmutex_t g_cm = NXMUTEX_INIT;
static nxcond_t  g_cv = NXCOND_INIT;
static int g_ready, g_woken;

static void *cond_waiter(void *arg) {
    (void)arg;
    nxmutex_lock(&g_cm);
    while (!g_ready) nxcond_wait(&g_cv, &g_cm);
    g_woken++;
    nxmutex_unlock(&g_cm);
    return NULL;
}

static void test_cond(void) {
    nxthread_t t[3];
    for (int i = 0; i < 3; i++) CHECK_INT(nxthread_create(&t[i], cond_waiter, NULL, 0), 0);
    nxthread_yield();
    CHECK_INT(nxcond_destroy(&g_cv), -EBUSY);
    nxmutex_lock(&g_cm);
    g_ready = 1;
    CHECK_INT(nxcond_signal(&g_cv), 0);
    nxmutex_unlock(&g_cm);
    nxthread_yield();
    nxthread_yield();
    CHECK_INT(g_woken, 1);
    nxmutex_lock(&g_cm);
    CHECK_INT(nxcond_broadcast(&g_cv), 0);
    nxmutex_unlock(&g_cm);
    for (int i = 0; i < 3; i++) CHECK_INT(nxthread_join(t[i], NULL), 0);
    CHECK_INT(g_woken, 3);

    /* timed wait: times out with the mutex held again */
    nxmutex_lock(&g_cm);
    uint64_t t0 = nxthread_now_ms();
    CHECK_INT(nxcond_timedwait(&g_cv, &g_cm, t0 + 25), -ETIMEDOUT);
    CHECK(nxthread_now_ms() - t0 >= 25);
    CHECK_INT(nxmutex_trylock(&g_cm), -EBUSY);      /* still ours */
    CHECK_INT(nxmutex_unlock(&g_cm), 0);
    /* waiting without the mutex is refused */
    CHECK_INT(nxcond_wait(&g_cv, &g_cm), -EPERM);
    CHECK_INT(nxcond_destroy(&g_cv), 0);

    /* recursive mutex depth survives a wait */
    nxmutex_t r = NXMUTEX_RECURSIVE_INIT;
    nxmutex_lock(&r);
    nxmutex_lock(&r);
    CHECK_INT(nxcond_timedwait(&g_cv, &r, nxthread_now_ms() + 2), -ETIMEDOUT);
    CHECK_INT(nxmutex_unlock(&r), 0);
    CHECK_INT(nxmutex_unlock(&r), 0);
    CHECK_INT(nxmutex_unlock(&r), -EPERM);
}

/* ---- once ---- */

static int g_once_runs;
static nxonce_t g_once = NXONCE_INIT;
static void once_body(void) {
    g_once_runs++;
    nxthread_yield();           /* others arrive while it runs */
}
static void *once_caller(void *arg) {
    (void)arg;
    nxonce(&g_once, once_body);
    return (void *)(uintptr_t)g_once_runs;
}

static void test_once(void) {
    nxthread_t t[4];
    for (int i = 0; i < 4; i++) CHECK_INT(nxthread_create(&t[i], once_caller, NULL, 0), 0);
    nxonce(&g_once, once_body);
    for (int i = 0; i < 4; i++) {
        void *r;
        CHECK_INT(nxthread_join(t[i], &r), 0);
        CHECK_INT((uintptr_t)r, 1);
    }
    CHECK_INT(g_once_runs, 1);
}

/* ---- thread-specific storage, thread exit destructors ---- */

static int g_key_dtor_calls;
static int g_atexit_calls;
static nxtls_key_t g_key;

static void key_dtor(void *v) {
    g_key_dtor_calls += (int)(uintptr_t)v;
}
static void thread_dtor(void *obj) {
    g_atexit_calls += *(int *)obj;
}
static void *tls_thread(void *arg) {
    static int five = 5;
    nxtls_set(g_key, arg);
    nxthread_atexit(thread_dtor, &five);
    nxthread_yield();
    return nxtls_get(g_key);
}
static void *exit_early(void *arg) {
    nxtls_set(g_key, (void *)100);
    nxthread_exit(arg);
}

static void test_tls(void) {
    CHECK_INT(nxtls_key_create(&g_key, key_dtor), 0);
    CHECK(nxtls_get(g_key) == NULL);
    CHECK_INT(nxtls_set(g_key, (void *)9), 0);
    nxthread_t a, b;
    CHECK_INT(nxthread_create(&a, tls_thread, (void *)1, 0), 0);
    CHECK_INT(nxthread_create(&b, tls_thread, (void *)2, 0), 0);
    void *ra, *rb;
    CHECK_INT(nxthread_join(a, &ra), 0);
    CHECK_INT(nxthread_join(b, &rb), 0);
    CHECK_INT((uintptr_t)ra, 1);
    CHECK_INT((uintptr_t)rb, 2);
    CHECK_INT(g_key_dtor_calls, 3);
    CHECK_INT(g_atexit_calls, 10);
    CHECK_INT((uintptr_t)nxtls_get(g_key), 9);      /* main's value untouched */
    CHECK_INT(nxthread_create(&a, exit_early, (void *)77, 0), 0);
    CHECK_INT(nxthread_join(a, &ra), 0);
    CHECK_INT((uintptr_t)ra, 77);
    CHECK_INT(g_key_dtor_calls, 103);
    CHECK_INT(nxtls_key_delete(g_key), 0);
    CHECK_INT(nxtls_key_delete(g_key), -EINVAL);
    CHECK_INT(nxtls_set(g_key, NULL), -EINVAL);
    CHECK_INT(nxtls_set(NXTLS_KEYS_MAX, NULL), -EINVAL);
}

/* ---- emulated TLS (what g++ -femulated-tls generates) ---- */

struct emutls_object { size_t size; size_t align; uintptr_t offset; void *templ; };
void *__emutls_get_address(struct emutls_object *obj);

static long g_tls_templ = 1000;
static struct emutls_object g_tls_var = { sizeof(long), 8, 0, &g_tls_templ };
static struct emutls_object g_tls_zero = { 64, 64, 0, NULL };

static void *emutls_thread(void *arg) {
    long *p = __emutls_get_address(&g_tls_var);
    long start = *p;
    *p += (long)(uintptr_t)arg;
    nxthread_yield();
    long *z = __emutls_get_address(&g_tls_zero);
    int zero = ((uintptr_t)z % 64 == 0);
    for (int i = 0; i < 8; i++) zero &= (z[i] == 0);
    if (!zero) return (void *)-1;
    return (void *)(uintptr_t)(*(long *)__emutls_get_address(&g_tls_var) == start + (long)(uintptr_t)arg ? start : -2);
}

static void test_emutls(void) {
    long *mine = __emutls_get_address(&g_tls_var);
    CHECK_INT(*mine, 1000);
    *mine = 5;
    nxthread_t t[3];
    for (int i = 0; i < 3; i++) CHECK_INT(nxthread_create(&t[i], emutls_thread, (void *)(uintptr_t)(i + 1), 0), 0);
    for (int i = 0; i < 3; i++) {
        void *r;
        CHECK_INT(nxthread_join(t[i], &r), 0);
        CHECK_INT((intptr_t)r, 1000);   /* each thread starts from the template */
    }
    CHECK_INT(*(long *)__emutls_get_address(&g_tls_var), 5);
    CHECK(__emutls_get_address(&g_tls_var) == mine);
}

/* ---- many threads, limit ---- */

static void *spin_yield(void *arg) {
    for (int i = 0; i < 10; i++) nxthread_yield();
    return arg;
}

static void test_many(void) {
    static nxthread_t t[NXTHREAD_MAX];
    int made = 0, rc = 0;
    while (made < (int)NXTHREAD_MAX) {
        rc = nxthread_create(&t[made], spin_yield, (void *)(uintptr_t)made, NXTHREAD_STACK_MIN);
        if (rc != 0) break;
        made++;
    }
    CHECK_INT(made, NXTHREAD_MAX - 1);   /* the main thread counts */
    CHECK_INT(rc, -EAGAIN);
    int ok = 1;
    for (int i = 0; i < made; i++) {
        void *r;
        if (nxthread_join(t[i], &r) != 0 || (uintptr_t)r != (uintptr_t)i) ok = 0;
    }
    CHECK(ok);
}

/* ---- producer / consumer stress ---- */

#define QCAP 8
static int g_q[QCAP], g_qh, g_qn;
static nxmutex_t g_qm = NXMUTEX_INIT;
static nxcond_t g_not_full = NXCOND_INIT, g_not_empty = NXCOND_INIT;
static long g_consumed_sum;

static void *producer(void *arg) {
    int base = (int)(uintptr_t)arg;
    for (int i = 1; i <= 1000; i++) {
        nxmutex_lock(&g_qm);
        while (g_qn == QCAP) nxcond_wait(&g_not_full, &g_qm);
        g_q[(g_qh + g_qn) % QCAP] = base + i;
        g_qn++;
        nxcond_signal(&g_not_empty);
        nxmutex_unlock(&g_qm);
        if (i % 7 == 0) nxthread_yield();
    }
    return NULL;
}

static void *consumer(void *arg) {
    (void)arg;
    for (int i = 0; i < 1500; i++) {
        nxmutex_lock(&g_qm);
        while (g_qn == 0) nxcond_wait(&g_not_empty, &g_qm);
        g_consumed_sum += g_q[g_qh];
        g_qh = (g_qh + 1) % QCAP;
        g_qn--;
        nxcond_signal(&g_not_full);
        nxmutex_unlock(&g_qm);
    }
    return NULL;
}

static void test_stress(void) {
    nxthread_t p[3], c[2];
    for (int i = 0; i < 3; i++) CHECK_INT(nxthread_create(&p[i], producer, (void *)(uintptr_t)(i * 10000), 0), 0);
    for (int i = 0; i < 2; i++) CHECK_INT(nxthread_create(&c[i], consumer, NULL, 0), 0);
    for (int i = 0; i < 3; i++) CHECK_INT(nxthread_join(p[i], NULL), 0);
    for (int i = 0; i < 2; i++) CHECK_INT(nxthread_join(c[i], NULL), 0);
    /* sum of base+i for i=1..1000, three bases */
    long want = 3L * 500500 + 1000L * (0 + 10000 + 20000);
    CHECK_INT(g_consumed_sum, want);
    CHECK_INT(g_qn, 0);
}

/* ---- sleep ---- */

static void test_sleep(void) {
    uint64_t t0 = nxthread_now_ms();
    nxthread_sleep_ms(30);
    uint64_t d = nxthread_now_ms() - t0;
    CHECK(d >= 30 && d < 500);
    CHECK_INT(nxthread_hardware_concurrency(), 1);
}

int main(void) {
    test_basic();
    test_detach();
    test_mutex();
    test_timedlock();
    test_cond();
    test_once();
    test_tls();
    test_emutls();
    test_many();
    test_stress();
    test_sleep();
    return t_finish("libc_thread_test");
}
