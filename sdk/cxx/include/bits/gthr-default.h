/*
 * NeolyxOS C++ runtime - libstdc++ thread layer ("gthr") over nx/thread.h.
 *
 * libstdc++ reaches threads only through the __gthread_* interface. Every
 * GCC target supplies this header (gthr-posix.h, gthr-win32.h, ...); this
 * is the NeolyxOS one, mapping each call onto nxlibc's nxthread API. It
 * replaces the host's bits/gthr-default.h because sdk/cxx/include comes
 * first on the include path (see sdk/cxx/nxcxx.mk).
 *
 * Contract (libgcc's gthr.h): functions return 0 on success and non-zero on
 * failure. nxthread returns negative errno values; they are passed through,
 * except that libstdc++ expects the positive EBUSY/ETIMEDOUT/EDEADLK
 * numbers from trylock and the timed waits, so those are returned positive.
 *
 * Timed waits: libstdc++ passes an absolute time on the system clock
 * (CLOCK_REALTIME) in a struct timespec. __nxcxx_deadline_ms converts it to
 * a deadline on nxthread's monotonic clock (sdk/cxx/src/chrono.cc).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef _GLIBCXX_GCC_GTHR_NEOLYX_H
#define _GLIBCXX_GCC_GTHR_NEOLYX_H

#define __GTHREADS 1
#define __GTHREADS_CXX0X 1
#define __GTHREAD_HAS_COND 1
#define _GTHREAD_USE_MUTEX_TIMEDLOCK 1

#include <nx/thread.h>
#include <time.h>
#include <errno.h>

#ifdef __cplusplus
# define __GTHREAD_INLINE inline __attribute__((__always_inline__))
extern "C" {
#else
# define __GTHREAD_INLINE static inline
#endif

/* Monotonic deadline (nxthread_now_ms clock) for an absolute CLOCK_REALTIME
 * time; never 0. Defined in libnxcxx (src/chrono.cc). */
uint64_t __nxcxx_deadline_ms(const struct timespec *__abs_realtime);

#ifdef __cplusplus
}
#endif

typedef nxthread_t   __gthread_t;
typedef nxtls_key_t  __gthread_key_t;
typedef nxonce_t     __gthread_once_t;
typedef nxmutex_t    __gthread_mutex_t;
typedef nxmutex_t    __gthread_recursive_mutex_t;
typedef nxcond_t     __gthread_cond_t;
typedef struct timespec __gthread_time_t;

#define __GTHREAD_MUTEX_INIT            NXMUTEX_INIT
#define __GTHREAD_RECURSIVE_MUTEX_INIT  NXMUTEX_RECURSIVE_INIT
#define __GTHREAD_COND_INIT             NXCOND_INIT
#define __GTHREAD_ONCE_INIT             NXONCE_INIT
#define __GTHREAD_TIME_INIT             { 0, 0 }

/* Positive error numbers where libstdc++ compares against them */
__GTHREAD_INLINE int __nxcxx_gthr_rc(int __rc) {
    return __rc < 0 ? -__rc : __rc;
}

__GTHREAD_INLINE int __gthread_active_p(void) {
    return 1;
}

__GTHREAD_INLINE int __gthread_create(__gthread_t *__t, void *(*__fn)(void *), void *__arg) {
    return __nxcxx_gthr_rc(nxthread_create(__t, __fn, __arg, 0));
}

__GTHREAD_INLINE int __gthread_join(__gthread_t __t, void **__value) {
    return __nxcxx_gthr_rc(nxthread_join(__t, __value));
}

__GTHREAD_INLINE int __gthread_detach(__gthread_t __t) {
    return __nxcxx_gthr_rc(nxthread_detach(__t));
}

__GTHREAD_INLINE int __gthread_equal(__gthread_t __a, __gthread_t __b) {
    return __a == __b;
}

__GTHREAD_INLINE __gthread_t __gthread_self(void) {
    return nxthread_self();
}

__GTHREAD_INLINE int __gthread_yield(void) {
    nxthread_yield();
    return 0;
}

__GTHREAD_INLINE int __gthread_once(__gthread_once_t *__once, void (*__fn)(void)) {
    return __nxcxx_gthr_rc(nxonce(__once, __fn));
}

__GTHREAD_INLINE int __gthread_key_create(__gthread_key_t *__key, void (*__dtor)(void *)) {
    return __nxcxx_gthr_rc(nxtls_key_create(__key, __dtor));
}

__GTHREAD_INLINE int __gthread_key_delete(__gthread_key_t __key) {
    return __nxcxx_gthr_rc(nxtls_key_delete(__key));
}

__GTHREAD_INLINE void *__gthread_getspecific(__gthread_key_t __key) {
    return nxtls_get(__key);
}

__GTHREAD_INLINE int __gthread_setspecific(__gthread_key_t __key, const void *__ptr) {
    return __nxcxx_gthr_rc(nxtls_set(__key, __ptr));
}

/* ---- mutexes ---- */

__GTHREAD_INLINE void __gthread_mutex_init_function(__gthread_mutex_t *__m) {
    (void)nxmutex_init(__m, NXMUTEX_PLAIN);
}

__GTHREAD_INLINE int __gthread_mutex_destroy(__gthread_mutex_t *__m) {
    return __nxcxx_gthr_rc(nxmutex_destroy(__m));
}

__GTHREAD_INLINE int __gthread_mutex_lock(__gthread_mutex_t *__m) {
    return __nxcxx_gthr_rc(nxmutex_lock(__m));
}

__GTHREAD_INLINE int __gthread_mutex_trylock(__gthread_mutex_t *__m) {
    return __nxcxx_gthr_rc(nxmutex_trylock(__m));
}

__GTHREAD_INLINE int __gthread_mutex_timedlock(__gthread_mutex_t *__m, const __gthread_time_t *__abs) {
    return __nxcxx_gthr_rc(nxmutex_timedlock(__m, __nxcxx_deadline_ms(__abs)));
}

__GTHREAD_INLINE int __gthread_mutex_unlock(__gthread_mutex_t *__m) {
    return __nxcxx_gthr_rc(nxmutex_unlock(__m));
}

__GTHREAD_INLINE void __gthread_recursive_mutex_init_function(__gthread_recursive_mutex_t *__m) {
    (void)nxmutex_init(__m, NXMUTEX_RECURSIVE);
}

__GTHREAD_INLINE int __gthread_recursive_mutex_destroy(__gthread_recursive_mutex_t *__m) {
    return __nxcxx_gthr_rc(nxmutex_destroy(__m));
}

__GTHREAD_INLINE int __gthread_recursive_mutex_lock(__gthread_recursive_mutex_t *__m) {
    return __nxcxx_gthr_rc(nxmutex_lock(__m));
}

__GTHREAD_INLINE int __gthread_recursive_mutex_trylock(__gthread_recursive_mutex_t *__m) {
    return __nxcxx_gthr_rc(nxmutex_trylock(__m));
}

__GTHREAD_INLINE int __gthread_recursive_mutex_timedlock(__gthread_recursive_mutex_t *__m,
                                                         const __gthread_time_t *__abs) {
    return __nxcxx_gthr_rc(nxmutex_timedlock(__m, __nxcxx_deadline_ms(__abs)));
}

__GTHREAD_INLINE int __gthread_recursive_mutex_unlock(__gthread_recursive_mutex_t *__m) {
    return __nxcxx_gthr_rc(nxmutex_unlock(__m));
}

/* ---- condition variables ---- */

__GTHREAD_INLINE void __gthread_cond_init_function(__gthread_cond_t *__c) {
    (void)nxcond_init(__c);
}

__GTHREAD_INLINE int __gthread_cond_broadcast(__gthread_cond_t *__c) {
    return __nxcxx_gthr_rc(nxcond_broadcast(__c));
}

__GTHREAD_INLINE int __gthread_cond_signal(__gthread_cond_t *__c) {
    return __nxcxx_gthr_rc(nxcond_signal(__c));
}

__GTHREAD_INLINE int __gthread_cond_wait(__gthread_cond_t *__c, __gthread_mutex_t *__m) {
    return __nxcxx_gthr_rc(nxcond_wait(__c, __m));
}

__GTHREAD_INLINE int __gthread_cond_timedwait(__gthread_cond_t *__c, __gthread_mutex_t *__m,
                                              const __gthread_time_t *__abs) {
    return __nxcxx_gthr_rc(nxcond_timedwait(__c, __m, __nxcxx_deadline_ms(__abs)));
}

__GTHREAD_INLINE int __gthread_cond_wait_recursive(__gthread_cond_t *__c,
                                                   __gthread_recursive_mutex_t *__m) {
    return __nxcxx_gthr_rc(nxcond_wait(__c, __m));
}

__GTHREAD_INLINE int __gthread_cond_destroy(__gthread_cond_t *__c) {
    return __nxcxx_gthr_rc(nxcond_destroy(__c));
}

#endif /* _GLIBCXX_GCC_GTHR_NEOLYX_H */
