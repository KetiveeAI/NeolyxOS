/*
 * NeolyxOS C++ runtime (libnxcxx) - small out-of-line parts of libstdc++:
 * std::call_once without ELF TLS, and std::shared_ptr's make_shared tag
 * check without RTTI.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <mutex>
#include <functional>
#include <memory>

namespace std _GLIBCXX_VISIBILITY(default) {
_GLIBCXX_BEGIN_NAMESPACE_VERSION

// ---- std::call_once ----
//
// With no thread_local storage (bits/c++config.h undefines
// _GLIBCXX_HAVE_TLS), call_once stores the callable in one global
// std::function under one global mutex (once_flag::_Prepare_execution in
// <mutex>), then runs __gthread_once(flag, __once_proxy). __once_proxy
// takes the callable, releases the mutex so other call_once calls can
// prepare, and runs it.

function<void()> __once_functor;

namespace {
unique_lock<mutex> *g_once_functor_lock = nullptr;
}

mutex &__get_once_mutex() {
    static mutex once_mutex;
    return once_mutex;
}

void __set_once_functor_lock_ptr(unique_lock<mutex> *ptr) {
    g_once_functor_lock = ptr;
}

extern "C" void __once_proxy() {
    function<void()> call = std::move(__once_functor);
    if (unique_lock<mutex> *lock = g_once_functor_lock) {
        g_once_functor_lock = nullptr;
        lock->unlock();
    }
    call();
}

// ---- std::shared_ptr ----
//
// Without RTTI a type_info can only match the tag's own address, which
// the header checks before calling this.
bool _Sp_make_shared_tag::_S_eq(const type_info &) noexcept {
    return false;
}

_GLIBCXX_END_NAMESPACE_VERSION
} // namespace std
