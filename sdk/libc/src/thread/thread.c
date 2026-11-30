/*
 * nxlibc - threads (nx/thread.h), implemented in user space.
 *
 * NeolyxOS has no kernel threads yet, so every thread of a process runs on
 * the process's single kernel thread and switches cooperatively:
 *
 *   - Each thread has its own stack (heap-allocated) and a saved stack
 *     pointer. __nxc_ctx_switch (switch.S) swaps callee-saved registers and
 *     the floating-point control state.
 *   - The scheduler runs only when the current thread blocks, yields,
 *     sleeps or ends. It takes the first thread of a FIFO run queue. When no
 *     thread is runnable it sleeps in the kernel until the earliest timed
 *     wait expires; when no thread is runnable and none has a deadline,
 *     every thread is blocked forever: the process is deadlocked, which is
 *     logged before abort().
 *   - Mutex unlock hands the mutex directly to the first waiter (FIFO), so
 *     waiters cannot starve.
 *   - errno is saved and restored at every switch.
 *   - C++ thread_local (compiled with -femulated-tls) is served by
 *     __emutls_get_address below: one lazily allocated block per variable
 *     and thread.
 *
 * Thread handles are checked against the list of live threads before they
 * are used, so a stale or foreign handle gives -ESRCH, never a wild access.
 *
 * Nothing here is reentrant against signals or interrupts: NeolyxOS
 * delivers neither to user space.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <nx/thread.h>
#include <nx/sys.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "../internal.h"

#define NXT_MAGIC        0x4E585448u   /* "NXTH" */
#define NXT_CANARY       0x5354434Bu   /* "STCK" */
#define NXT_CANARY_WORDS 16            /* 64 bytes at the bottom of each stack */

enum { T_RUNNING = 1, T_RUNNABLE, T_BLOCKED, T_DONE };
enum { W_NONE = 0, W_MUTEX, W_COND, W_JOIN, W_SLEEP };

struct emutls_slot;

struct nxthread {
    uint32_t     magic;
    uint32_t     state;
    uint64_t     id;
    void        *sp;                /* saved stack pointer while not running */
    uint8_t     *stack;             /* NULL for the main thread */
    size_t       stack_size;
    nxthread_fn  fn;
    void        *arg;
    void        *result;
    nxthread    *next;              /* run queue or one wait queue */
    nxthread    *all_next;          /* list of every live thread */
    void        *wait_obj;
    uint32_t     wait_kind;
    int          timed_out;
    uint64_t     deadline;          /* 0: none */
    int          detached;
    nxthread    *joiner;
    int          saved_errno;
    void        *tls[NXTLS_KEYS_MAX];
    void       **emutls;            /* per-variable blocks, index = object offset - 1 */
    size_t       emutls_n;
    struct thread_dtor *dtors;      /* nxthread_atexit, newest first */
};

struct thread_dtor {
    void (*fn)(void *);
    void *obj;
    struct thread_dtor *next;
};

static nxthread  g_main;
static nxthread *g_cur;
static nxthread *g_all;
static nxthread *g_rq_head, *g_rq_tail;
static nxthread *g_reap;            /* ended detached thread, freed after the switch */
static uint32_t  g_live;
static uint64_t  g_next_id = 2;

void __nxc_ctx_switch(void **save_sp, void *new_sp) NXC_HIDDEN;
void __nxc_thread_trampoline(void) NXC_HIDDEN;
_Noreturn void __nxc_thread_main(nxthread *t) NXC_HIDDEN;

/* ------------------------------------------------------------------ */
/* Diagnostics                                                         */

static void tlog(const char *msg) {
    __nxc_log("nxthread: ");
    __nxc_log(msg);
    __nxc_log("\n");
}

static void tlog_id(const char *msg, uint64_t id) {
    char line[160];
    size_t n = __nxc_strlcpy(line, "nxthread: ", sizeof(line));
    if (n < sizeof(line)) n += __nxc_strlcpy(line + n, msg, sizeof(line) - n);
    char d[24];
    int k = 0;
    do { d[k++] = (char)('0' + id % 10); id /= 10; } while (id && k < 22);
    if (n + 1 < sizeof(line)) line[n++] = ' ';
    while (k > 0 && n + 2 < sizeof(line)) line[n++] = d[--k];
    line[n++] = '\n';
    line[n] = '\0';
    __nxc_log(line);
}

/* ------------------------------------------------------------------ */
/* Bookkeeping                                                         */

static void ensure_init(void) {
    if (g_cur) return;
    g_main.magic = NXT_MAGIC;
    g_main.state = T_RUNNING;
    g_main.id = 1;
    g_main.all_next = NULL;
    g_all = &g_main;
    g_live = 1;
    g_cur = &g_main;
}

static int is_live(const nxthread *t) {
    for (nxthread *p = g_all; p; p = p->all_next) {
        if (p == t) return p->magic == NXT_MAGIC;
    }
    return 0;
}

static void rq_push(nxthread *t) {
    t->state = T_RUNNABLE;
    t->next = NULL;
    if (g_rq_tail) g_rq_tail->next = t; else g_rq_head = t;
    g_rq_tail = t;
}

static nxthread *rq_pop(void) {
    nxthread *t = g_rq_head;
    if (!t) return NULL;
    g_rq_head = t->next;
    if (!g_rq_head) g_rq_tail = NULL;
    t->next = NULL;
    return t;
}

/* Wait queues (mutex and condition variable) are singly linked FIFOs */
static void wq_push(nxthread **head, nxthread **tail, nxthread *t) {
    t->next = NULL;
    if (*tail) (*tail)->next = t; else *head = t;
    *tail = t;
}

static nxthread *wq_pop(nxthread **head, nxthread **tail) {
    nxthread *t = *head;
    if (!t) return NULL;
    *head = t->next;
    if (!*head) *tail = NULL;
    t->next = NULL;
    return t;
}

static void wq_remove(nxthread **head, nxthread **tail, nxthread *t) {
    nxthread *prev = NULL;
    for (nxthread *p = *head; p; prev = p, p = p->next) {
        if (p != t) continue;
        if (prev) prev->next = p->next; else *head = p->next;
        if (*tail == p) *tail = prev;
        p->next = NULL;
        return;
    }
}

static void make_runnable(nxthread *t) {
    t->wait_obj = NULL;
    t->wait_kind = W_NONE;
    t->deadline = 0;
    rq_push(t);
}

static void free_thread(nxthread *t) {
    nxthread **pp = &g_all;
    while (*pp && *pp != t) pp = &(*pp)->all_next;
    if (*pp) *pp = t->all_next;
    t->magic = 0;
    if (g_live > 0) g_live--;
    if (t != &g_main) {
        free(t->stack);
        free(t);
    }
}

static void check_canary(const nxthread *t) {
    if (!t->stack) return;
    const uint32_t *c = (const uint32_t *)t->stack;
    for (int i = 0; i < NXT_CANARY_WORDS; i++) {
        if (c[i] != NXT_CANARY) {
            tlog_id("stack overflow detected in thread", t->id);
            __nxc_fatal("nxthread: a thread overran its stack; raise the stack size given to nxthread_create\n");
        }
    }
}

/* ------------------------------------------------------------------ */
/* Scheduler                                                           */

/* Timed waits that have expired become runnable with timed_out set */
static void wake_expired(uint64_t now) {
    for (nxthread *t = g_all; t; t = t->all_next) {
        if (t->state != T_BLOCKED || t->deadline == 0 || now < t->deadline) continue;
        if (t->wait_kind == W_MUTEX) {
            nxmutex_t *m = (nxmutex_t *)t->wait_obj;
            wq_remove(&m->wait_head, &m->wait_tail, t);
        } else if (t->wait_kind == W_COND) {
            nxcond_t *c = (nxcond_t *)t->wait_obj;
            wq_remove(&c->wait_head, &c->wait_tail, t);
        }
        t->timed_out = 1;
        make_runnable(t);
    }
}

/* Work after a switch, on the new thread's stack: free a detached thread
 * that has ended (its stack is no longer in use) and restore errno. */
static void after_switch(void) {
    if (g_reap && g_reap != g_cur) {
        nxthread *r = g_reap;
        g_reap = NULL;
        free_thread(r);
    }
    errno = g_cur->saved_errno;
}

static void switch_to(nxthread *next) {
    nxthread *prev = g_cur;
    if (next == prev) {
        prev->state = T_RUNNING;
        return;
    }
    prev->saved_errno = errno;
    check_canary(prev);
    next->state = T_RUNNING;
    g_cur = next;
    __nxc_ctx_switch(&prev->sp, next->sp);
    /* Running as prev again */
    after_switch();
}

/* The current thread has queued itself (yield), blocked or ended; run the
 * next runnable thread. Returns when the current thread runs again. */
static void schedule(void) {
    for (;;) {
        uint64_t now = nxsys_time();
        wake_expired(now);
        nxthread *next = rq_pop();
        if (next) {
            switch_to(next);
            return;
        }
        uint64_t earliest = 0;
        for (nxthread *t = g_all; t; t = t->all_next) {
            if (t->state == T_BLOCKED && t->deadline && (!earliest || t->deadline < earliest)) {
                earliest = t->deadline;
            }
        }
        if (!earliest) {
            tlog("every thread of the process is blocked with no timeout: deadlock");
            for (nxthread *t = g_all; t; t = t->all_next) {
                static const char *const kinds[] = { "running", "mutex", "condition variable", "join", "sleep" };
                tlog_id(t->wait_kind <= W_SLEEP ? kinds[t->wait_kind] : "?", t->id);
            }
            abort();
        }
        uint64_t wait = earliest > now ? earliest - now : 0;
        if (wait > 1000) wait = 1000;
        if (wait > 0) nxsys_sleep((uint32_t)wait);
    }
}

static void block_current(void *obj, uint32_t kind, uint64_t deadline) {
    g_cur->state = T_BLOCKED;
    g_cur->wait_obj = obj;
    g_cur->wait_kind = kind;
    g_cur->deadline = deadline;
    g_cur->timed_out = 0;
    schedule();
}

/* ------------------------------------------------------------------ */
/* Thread exit                                                         */

static void run_thread_dtors(nxthread *t);

_Noreturn static void finish_current(void *result) {
    nxthread *self = g_cur;
    run_thread_dtors(self);
    self->result = result;
    self->state = T_DONE;
    if (self->joiner) {
        nxthread *j = self->joiner;
        if (is_live(j) && j->state == T_BLOCKED && j->wait_kind == W_JOIN) make_runnable(j);
    }
    if (self->detached) g_reap = self;
    schedule();
    /* A finished thread is never queued again */
    __nxc_fatal("nxthread: internal error: an ended thread was scheduled\n");
}

_Noreturn void __nxc_thread_main(nxthread *t) {
    after_switch();
    void *r = t->fn(t->arg);
    finish_current(r);
}

/* ------------------------------------------------------------------ */
/* Threads                                                             */

int nxthread_create(nxthread_t *out, nxthread_fn fn, void *arg, size_t stack_size) {
    if (!out || !fn) return -EINVAL;
    ensure_init();
    if (stack_size == 0) stack_size = NXTHREAD_STACK_DEFAULT;
    if (stack_size < NXTHREAD_STACK_MIN || stack_size > NXTHREAD_STACK_MAX) return -EINVAL;
    stack_size = (stack_size + 15u) & ~(size_t)15u;
    if (g_live >= NXTHREAD_MAX) {
        tlog("thread limit reached (NXTHREAD_MAX)");
        return -EAGAIN;
    }
    nxthread *t = calloc(1, sizeof(*t));
    if (!t) return -ENOMEM;
    t->stack = malloc(stack_size);
    if (!t->stack) {
        free(t);
        return -ENOMEM;
    }
    t->stack_size = stack_size;
    uint32_t *c = (uint32_t *)t->stack;
    for (int i = 0; i < NXT_CANARY_WORDS; i++) c[i] = NXT_CANARY;

    /* First frame, as __nxc_ctx_switch expects it (see switch.S) */
    uintptr_t top = ((uintptr_t)t->stack + stack_size) & ~(uintptr_t)15u;
    uint64_t *f = (uint64_t *)(top - 64);
    f[0] = 0x1F80u | ((uint64_t)0x037Fu << 32);       /* MXCSR, x87 control word */
    f[1] = 0;                                          /* r15 */
    f[2] = 0;                                          /* r14 */
    f[3] = 0;                                          /* r13 */
    f[4] = (uint64_t)(uintptr_t)t;                     /* r12: the thread */
    f[5] = 0;                                          /* rbx */
    f[6] = 0;                                          /* rbp */
    f[7] = (uint64_t)(uintptr_t)__nxc_thread_trampoline;
    t->sp = f;

    t->magic = NXT_MAGIC;
    t->id = g_next_id++;
    t->fn = fn;
    t->arg = arg;
    t->all_next = g_all;
    g_all = t;
    g_live++;
    rq_push(t);
    *out = t;
    return 0;
}

int nxthread_join(nxthread_t t, void **result) {
    ensure_init();
    if (!t) return -EINVAL;
    if (!is_live(t)) return -ESRCH;
    if (t == g_cur) {
        tlog_id("a thread tried to join itself:", t->id);
        return -EDEADLK;
    }
    if (t->detached || t->joiner || t == &g_main) return -EINVAL;
    t->joiner = g_cur;
    while (t->state != T_DONE) block_current(t, W_JOIN, 0);
    if (result) *result = t->result;
    free_thread(t);
    return 0;
}

int nxthread_detach(nxthread_t t) {
    ensure_init();
    if (!t) return -EINVAL;
    if (!is_live(t)) return -ESRCH;
    if (t->detached || t->joiner || t == &g_main) return -EINVAL;
    if (t->state == T_DONE) {
        free_thread(t);
        return 0;
    }
    t->detached = 1;
    return 0;
}

_Noreturn void nxthread_exit(void *result) {
    ensure_init();
    if (g_cur == &g_main) exit(0);
    finish_current(result);
}

nxthread_t nxthread_self(void) {
    ensure_init();
    return g_cur;
}

uint64_t nxthread_id(nxthread_t t) {
    ensure_init();
    if (!t || !is_live(t)) return 0;
    return t->id;
}

void nxthread_yield(void) {
    ensure_init();
    if (!g_rq_head) {
        /* Nobody else is runnable: still let expired sleepers in */
        wake_expired(nxsys_time());
        if (!g_rq_head) return;
    }
    rq_push(g_cur);
    schedule();
}

void nxthread_sleep_ms(uint64_t ms) {
    ensure_init();
    if (ms == 0) {
        nxthread_yield();
        return;
    }
    uint64_t deadline = nxsys_time() + ms;
    while (nxsys_time() < deadline) block_current(NULL, W_SLEEP, deadline);
}

unsigned nxthread_hardware_concurrency(void) {
    return 1;
}

uint64_t nxthread_now_ms(void) {
    return nxsys_time();
}

/* ------------------------------------------------------------------ */
/* Mutexes                                                             */

int nxmutex_init(nxmutex_t *m, uint32_t kind) {
    if (!m || (kind != NXMUTEX_PLAIN && kind != NXMUTEX_RECURSIVE)) return -EINVAL;
    memset(m, 0, sizeof(*m));
    m->kind = kind;
    return 0;
}

int nxmutex_destroy(nxmutex_t *m) {
    if (!m) return -EINVAL;
    if (m->owner || m->wait_head) {
        tlog("nxmutex_destroy on a locked or waited-on mutex");
        return -EBUSY;
    }
    return 0;
}

static int mutex_valid(const nxmutex_t *m) {
    return m && (m->kind == NXMUTEX_PLAIN || m->kind == NXMUTEX_RECURSIVE);
}

static int mutex_lock_until(nxmutex_t *m, uint64_t deadline, int try_only) {
    if (!mutex_valid(m)) return -EINVAL;
    ensure_init();
    if (!m->owner) {
        m->owner = g_cur;
        m->count = 1;
        return 0;
    }
    if (m->owner == g_cur) {
        if (m->kind == NXMUTEX_RECURSIVE) {
            if (m->count == UINT32_MAX) return -EAGAIN;
            m->count++;
            return 0;
        }
        if (try_only) return -EBUSY;
        tlog_id("thread locked a plain mutex it already holds:", g_cur->id);
        return -EDEADLK;
    }
    if (try_only) return -EBUSY;
    if (deadline && nxsys_time() >= deadline) return -ETIMEDOUT;
    wq_push(&m->wait_head, &m->wait_tail, g_cur);
    block_current(m, W_MUTEX, deadline);
    /* Woken by unlock (ownership handed over) or by the deadline */
    if (m->owner == g_cur) return 0;
    return -ETIMEDOUT;
}

int nxmutex_lock(nxmutex_t *m) {
    return mutex_lock_until(m, 0, 0);
}

int nxmutex_trylock(nxmutex_t *m) {
    return mutex_lock_until(m, 0, 1);
}

int nxmutex_timedlock(nxmutex_t *m, uint64_t deadline_ms) {
    return mutex_lock_until(m, deadline_ms ? deadline_ms : 1, 0);
}

/* Gives the mutex to the first waiter, or leaves it unlocked */
static void mutex_release(nxmutex_t *m) {
    nxthread *w = wq_pop(&m->wait_head, &m->wait_tail);
    if (w) {
        m->owner = w;
        m->count = 1;
        make_runnable(w);
    } else {
        m->owner = NULL;
        m->count = 0;
    }
}

int nxmutex_unlock(nxmutex_t *m) {
    if (!mutex_valid(m)) return -EINVAL;
    ensure_init();
    if (m->owner != g_cur) {
        tlog_id("thread unlocked a mutex it does not hold:", g_cur->id);
        return -EPERM;
    }
    if (m->count > 1) {
        m->count--;
        return 0;
    }
    mutex_release(m);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Condition variables                                                 */

int nxcond_init(nxcond_t *c) {
    if (!c) return -EINVAL;
    memset(c, 0, sizeof(*c));
    return 0;
}

int nxcond_destroy(nxcond_t *c) {
    if (!c) return -EINVAL;
    if (c->wait_head) {
        tlog("nxcond_destroy on a condition variable that has waiters");
        return -EBUSY;
    }
    return 0;
}

static int cond_wait_until(nxcond_t *c, nxmutex_t *m, uint64_t deadline) {
    if (!c || !mutex_valid(m)) return -EINVAL;
    ensure_init();
    if (m->owner != g_cur) {
        tlog_id("nxcond_wait without holding the mutex, thread", g_cur->id);
        return -EPERM;
    }
    if (deadline && nxsys_time() >= deadline) return -ETIMEDOUT;
    uint32_t depth = m->count;
    wq_push(&c->wait_head, &c->wait_tail, g_cur);
    mutex_release(m);
    block_current(c, W_COND, deadline);
    int timed_out = g_cur->timed_out;
    /* Take the mutex back; the wait for it has no deadline */
    int rc;
    do { rc = mutex_lock_until(m, 0, 0); } while (rc == -ETIMEDOUT);
    if (rc != 0) return rc;
    m->count = depth;
    return timed_out ? -ETIMEDOUT : 0;
}

int nxcond_wait(nxcond_t *c, nxmutex_t *m) {
    return cond_wait_until(c, m, 0);
}

int nxcond_timedwait(nxcond_t *c, nxmutex_t *m, uint64_t deadline_ms) {
    return cond_wait_until(c, m, deadline_ms ? deadline_ms : 1);
}

int nxcond_signal(nxcond_t *c) {
    if (!c) return -EINVAL;
    nxthread *w = wq_pop(&c->wait_head, &c->wait_tail);
    if (w) make_runnable(w);
    return 0;
}

int nxcond_broadcast(nxcond_t *c) {
    if (!c) return -EINVAL;
    nxthread *w;
    while ((w = wq_pop(&c->wait_head, &c->wait_tail)) != NULL) make_runnable(w);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Once                                                                */

static nxmutex_t g_once_lock = NXMUTEX_INIT;
static nxcond_t  g_once_cond = NXCOND_INIT;

int nxonce(nxonce_t *once, void (*fn)(void)) {
    if (!once || !fn) return -EINVAL;
    if (once->state == 2) return 0;
    nxmutex_lock(&g_once_lock);
    while (once->state == 1) nxcond_wait(&g_once_cond, &g_once_lock);
    if (once->state == 2) {
        nxmutex_unlock(&g_once_lock);
        return 0;
    }
    once->state = 1;
    nxmutex_unlock(&g_once_lock);
    fn();
    nxmutex_lock(&g_once_lock);
    once->state = 2;
    nxcond_broadcast(&g_once_cond);
    nxmutex_unlock(&g_once_lock);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Thread-specific storage                                             */

static uint8_t g_key_used[NXTLS_KEYS_MAX];
static void  (*g_key_dtor[NXTLS_KEYS_MAX])(void *);

int nxtls_key_create(nxtls_key_t *key, void (*dtor)(void *)) {
    if (!key) return -EINVAL;
    ensure_init();
    for (uint32_t i = 0; i < NXTLS_KEYS_MAX; i++) {
        if (g_key_used[i]) continue;
        g_key_used[i] = 1;
        g_key_dtor[i] = dtor;
        for (nxthread *t = g_all; t; t = t->all_next) t->tls[i] = NULL;
        *key = i;
        return 0;
    }
    tlog("all thread-specific storage keys are in use");
    return -EAGAIN;
}

int nxtls_key_delete(nxtls_key_t key) {
    if (key >= NXTLS_KEYS_MAX || !g_key_used[key]) return -EINVAL;
    ensure_init();
    g_key_used[key] = 0;
    g_key_dtor[key] = NULL;
    for (nxthread *t = g_all; t; t = t->all_next) t->tls[key] = NULL;
    return 0;
}

void *nxtls_get(nxtls_key_t key) {
    if (key >= NXTLS_KEYS_MAX || !g_key_used[key]) return NULL;
    ensure_init();
    return g_cur->tls[key];
}

int nxtls_set(nxtls_key_t key, const void *value) {
    if (key >= NXTLS_KEYS_MAX || !g_key_used[key]) return -EINVAL;
    ensure_init();
    g_cur->tls[key] = (void *)value;
    return 0;
}

int nxthread_atexit(void (*dtor)(void *), void *obj) {
    if (!dtor) return -EINVAL;
    ensure_init();
    struct thread_dtor *d = malloc(sizeof(*d));
    if (!d) return -ENOMEM;
    d->fn = dtor;
    d->obj = obj;
    d->next = g_cur->dtors;
    g_cur->dtors = d;
    return 0;
}

static void run_thread_dtors(nxthread *t) {
    /* thread_local destructors first (newest first), then key destructors */
    for (int round = 0; round < 4 && t->dtors; round++) {
        while (t->dtors) {
            struct thread_dtor *d = t->dtors;
            t->dtors = d->next;
            d->fn(d->obj);
            free(d);
        }
    }
    for (int round = 0; round < 4; round++) {
        int any = 0;
        for (uint32_t i = 0; i < NXTLS_KEYS_MAX; i++) {
            void *v = t->tls[i];
            if (!v || !g_key_used[i]) continue;
            t->tls[i] = NULL;
            if (g_key_dtor[i]) {
                g_key_dtor[i](v);
                any = 1;
            }
        }
        if (!any) break;
    }
    for (size_t i = 0; i < t->emutls_n; i++) free(t->emutls[i]);
    free(t->emutls);
    t->emutls = NULL;
    t->emutls_n = 0;
}

/* Called by exit() before the atexit handlers: the calling thread's
 * thread_local and key destructors (C++ requires them before static
 * destructors). */
void __nxc_thread_at_process_exit(void) {
    if (!g_cur) return;
    run_thread_dtors(g_cur);
}

/* ------------------------------------------------------------------ */
/* Emulated TLS (-femulated-tls): GCC's __emutls interface             */

struct __emutls_object {
    size_t size;
    size_t align;
    union { uintptr_t offset; void *ptr; } loc;
    void  *templ;
};

void *__emutls_get_address(struct __emutls_object *obj);
void  __emutls_register_common(struct __emutls_object *obj, size_t size, size_t align, void *templ);

static uintptr_t g_emutls_count;

void *__emutls_get_address(struct __emutls_object *obj) {
    if (!obj || obj->size == 0) __nxc_fatal("nxthread: __emutls_get_address: bad TLS object\n");
    ensure_init();
    uintptr_t idx = obj->loc.offset;
    if (idx == 0) {
        /* Only one thread runs at a time and nothing here yields */
        idx = ++g_emutls_count;
        obj->loc.offset = idx;
    }
    nxthread *t = g_cur;
    if (idx > t->emutls_n) {
        size_t n = t->emutls_n ? t->emutls_n : 16;
        while (n < idx) n *= 2;
        void **grown = realloc(t->emutls, n * sizeof(void *));
        if (!grown) __nxc_fatal("nxthread: out of memory for thread_local storage\n");
        memset(grown + t->emutls_n, 0, (n - t->emutls_n) * sizeof(void *));
        t->emutls = grown;
        t->emutls_n = n;
    }
    void *p = t->emutls[idx - 1];
    if (!p) {
        size_t align = obj->align < 16 ? 16 : obj->align;
        size_t size = (obj->size + align - 1) & ~(align - 1);
        p = aligned_alloc(align, size);
        if (!p) __nxc_fatal("nxthread: out of memory for thread_local storage\n");
        if (obj->templ) memcpy(p, obj->templ, obj->size);
        else memset(p, 0, obj->size);
        t->emutls[idx - 1] = p;
    }
    return p;
}

void __emutls_register_common(struct __emutls_object *obj, size_t size, size_t align, void *templ) {
    if (!obj) return;
    if (obj->size < size) {
        obj->size = size;
        obj->templ = NULL;
    }
    if (obj->align < align) obj->align = align;
    if (templ && size == obj->size) obj->templ = templ;
}
