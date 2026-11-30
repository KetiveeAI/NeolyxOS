/*
 * NeolyxOS C++ runtime (libnxcxx) - operator new and delete.
 *
 * Every replaceable allocation function of C++20 ([new.delete]) on
 * nxlibc's heap (malloc, aligned_alloc, free). Programs may replace any of
 * them with their own definitions.
 *
 * Out of memory: the throwing forms call the installed new_handler and
 * retry while one is installed, as the standard requires. With no handler
 * they cannot throw std::bad_alloc (C++ is built with -fno-exceptions on
 * NeolyxOS), so they log the failed size and end the process (abort,
 * status 134). The nothrow forms return nullptr instead.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <new>
#include <cstdlib>
#include <cstddef>
#include "nxcxx_internal.h"

namespace std {

const nothrow_t nothrow{};

namespace {
new_handler g_new_handler = nullptr;
}

new_handler set_new_handler(new_handler handler) noexcept {
    new_handler old = g_new_handler;
    g_new_handler = handler;
    return old;
}

new_handler get_new_handler() noexcept {
    return g_new_handler;
}

} // namespace std

namespace {

void *alloc_plain(std::size_t size) noexcept {
    if (size == 0) size = 1;
    return std::malloc(size);
}

void *alloc_aligned(std::size_t size, std::align_val_t al) noexcept {
    std::size_t a = static_cast<std::size_t>(al);
    if (a == 0 || (a & (a - 1)) != 0) return nullptr;
    if (size == 0) size = 1;
    if (a <= __STDCPP_DEFAULT_NEW_ALIGNMENT__) return std::malloc(size);
    // aligned_alloc wants a size that is a multiple of the alignment
    std::size_t rounded = (size + a - 1) & ~(a - 1);
    if (rounded < size) return nullptr;
    return std::aligned_alloc(a, rounded);
}

[[noreturn]] void out_of_memory(std::size_t size) noexcept {
    nxcxx::logf("operator new: out of memory allocating %zu bytes and no new_handler is installed", size);
    nxcxx::fatal("std::bad_alloc", "out of memory");
}

template <typename Alloc>
void *alloc_or_handle(std::size_t size, Alloc alloc) {
    for (;;) {
        void *p = alloc();
        if (p) return p;
        std::new_handler h = std::get_new_handler();
        if (!h) out_of_memory(size);
        h();
    }
}

} // namespace

// ---- throwing forms ----

void *operator new(std::size_t size) {
    return alloc_or_handle(size, [=] { return alloc_plain(size); });
}

void *operator new[](std::size_t size) {
    return alloc_or_handle(size, [=] { return alloc_plain(size); });
}

void *operator new(std::size_t size, std::align_val_t al) {
    std::size_t a = static_cast<std::size_t>(al);
    if (a == 0 || (a & (a - 1)) != 0) nxcxx::fatal("operator new", "alignment is not a power of two");
    return alloc_or_handle(size, [=] { return alloc_aligned(size, al); });
}

void *operator new[](std::size_t size, std::align_val_t al) {
    return ::operator new(size, al);
}

// ---- nothrow forms ----

void *operator new(std::size_t size, const std::nothrow_t &) noexcept {
    return alloc_plain(size);
}

void *operator new[](std::size_t size, const std::nothrow_t &) noexcept {
    return alloc_plain(size);
}

void *operator new(std::size_t size, std::align_val_t al, const std::nothrow_t &) noexcept {
    return alloc_aligned(size, al);
}

void *operator new[](std::size_t size, std::align_val_t al, const std::nothrow_t &) noexcept {
    return alloc_aligned(size, al);
}

// ---- delete: every form frees through nxlibc, which checks the block ----

void operator delete(void *p) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }
void operator delete[](void *p, std::size_t) noexcept { std::free(p); }
void operator delete(void *p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void *p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void *p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void *p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete(void *p, const std::nothrow_t &) noexcept { std::free(p); }
void operator delete[](void *p, const std::nothrow_t &) noexcept { std::free(p); }
void operator delete(void *p, std::align_val_t, const std::nothrow_t &) noexcept { std::free(p); }
void operator delete[](void *p, std::align_val_t, const std::nothrow_t &) noexcept { std::free(p); }
