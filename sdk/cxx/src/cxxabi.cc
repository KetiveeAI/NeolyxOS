/*
 * NeolyxOS C++ runtime (libnxcxx) - Itanium C++ ABI support that g++
 * calls directly: static-local guards, thread_local destructors, pure and
 * deleted virtual calls, std::terminate.
 *
 * Exceptions and RTTI are not supported yet (C++ is built with
 * -fno-exceptions -fno-rtti; docs/ZEPRA_SUPPORT.md), so there is no
 * __cxa_throw, personality routine or type_info here.
 *
 * __cxa_atexit, __cxa_finalize and __dso_handle are in nxlibc (exit.c),
 * because exit() runs them together with atexit handlers.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <exception>
#include <cstdint>
#include <cstdlib>
#include <nx/thread.h>
#include "nxcxx_internal.h"

// ---- static local initialisation guards ----
//
// The 64-bit guard object: byte 0 is set once the object is constructed
// (g++ tests it inline before calling __cxa_guard_acquire). Byte 1 marks
// "construction in progress"; bytes 4-7 hold the constructing thread's id,
// so a constructor that re-enters its own static is reported instead of
// deadlocking.

namespace {
nxmutex_t g_guard_lock = NXMUTEX_INIT;
nxcond_t  g_guard_cond = NXCOND_INIT;

struct guard_bytes {
    uint8_t  done;
    uint8_t  busy;
    uint8_t  pad[2];
    uint32_t owner;
};
static_assert(sizeof(guard_bytes) == 8, "guard layout");
}

extern "C" {

int __cxa_guard_acquire(uint64_t *g) {
    guard_bytes *gb = reinterpret_cast<guard_bytes *>(g);
    if (__atomic_load_n(&gb->done, __ATOMIC_ACQUIRE)) return 0;
    uint32_t self = static_cast<uint32_t>(nxthread_id(nxthread_self()));
    nxmutex_lock(&g_guard_lock);
    while (gb->busy) {
        if (gb->owner == self) {
            nxmutex_unlock(&g_guard_lock);
            nxcxx::fatal("__cxa_guard_acquire", "recursive initialisation of a function-local static");
        }
        nxcond_wait(&g_guard_cond, &g_guard_lock);
    }
    if (gb->done) {
        nxmutex_unlock(&g_guard_lock);
        return 0;
    }
    gb->busy = 1;
    gb->owner = self;
    nxmutex_unlock(&g_guard_lock);
    return 1;
}

void __cxa_guard_release(uint64_t *g) {
    guard_bytes *gb = reinterpret_cast<guard_bytes *>(g);
    nxmutex_lock(&g_guard_lock);
    gb->busy = 0;
    gb->owner = 0;
    __atomic_store_n(&gb->done, 1, __ATOMIC_RELEASE);
    nxcond_broadcast(&g_guard_cond);
    nxmutex_unlock(&g_guard_lock);
}

void __cxa_guard_abort(uint64_t *g) {
    guard_bytes *gb = reinterpret_cast<guard_bytes *>(g);
    nxmutex_lock(&g_guard_lock);
    gb->busy = 0;
    gb->owner = 0;
    nxcond_broadcast(&g_guard_cond);
    nxmutex_unlock(&g_guard_lock);
}

// thread_local objects with destructors (g++ registers them here)
int __cxa_thread_atexit(void (*dtor)(void *), void *obj, void *dso) {
    (void)dso;
    if (nxthread_atexit(dtor, obj) != 0) {
        nxcxx::log("__cxa_thread_atexit: out of memory; a thread_local destructor will not run");
        return -1;
    }
    return 0;
}

void __cxa_pure_virtual() {
    nxcxx::fatal("pure virtual function called", nullptr);
}

void __cxa_deleted_virtual() {
    nxcxx::fatal("deleted virtual function called", nullptr);
}

} // extern "C"

// ---- std::terminate ----

namespace {

[[noreturn]] void default_terminate() noexcept {
    nxcxx::fatal("std::terminate called", nullptr);
}

std::terminate_handler g_terminate = default_terminate;

} // namespace

namespace std {

terminate_handler set_terminate(terminate_handler h) noexcept {
    terminate_handler old = g_terminate;
    g_terminate = h ? h : default_terminate;
    return old;
}

terminate_handler get_terminate() noexcept {
    return g_terminate;
}

[[noreturn]] void terminate() noexcept {
    terminate_handler h = g_terminate;
    h();
    // A terminate handler must not return
    nxcxx::fatal("std::terminate", "the terminate handler returned");
}

} // namespace std
