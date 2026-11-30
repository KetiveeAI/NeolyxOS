/*
 * NeolyxOS C++ runtime (libnxcxx) - std::thread and
 * std::condition_variable, the out-of-line members libstdc++'s headers
 * declare, on nx/thread.h.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <thread>
#include <mutex>
#include <condition_variable>
#include <memory>
#include <cerrno>
#include <nx/thread.h>
#include "nxcxx_internal.h"

namespace std _GLIBCXX_VISIBILITY(default) {
_GLIBCXX_BEGIN_NAMESPACE_VERSION

thread::_State::~_State() = default;

void thread::_M_start_thread(_State_ptr state, void (*)()) {
    // Entry point of the new thread: owns the state object and runs it.
    // A lambda here may name the private thread::_State.
    nxthread_fn run_state = [](void *p) -> void * {
        _State_ptr owned(static_cast<_State *>(p));
        owned->_M_run();
        return nullptr;
    };
    nxthread_t t = nullptr;
    int rc = nxthread_create(&t, run_state, state.get(), 0);
    if (rc != 0) {
        nxcxx::logf("std::thread: nxthread_create failed (%d)", rc);
        __throw_system_error(-rc);
    }
    state.release();            // the new thread owns it now
    _M_id = id(t);
}

void thread::join() {
    if (!joinable()) __throw_system_error(EINVAL);
    int rc = nxthread_join(_M_id._M_thread, nullptr);
    if (rc != 0) __throw_system_error(-rc);
    _M_id = id();
}

void thread::detach() {
    if (!joinable()) __throw_system_error(EINVAL);
    int rc = nxthread_detach(_M_id._M_thread);
    if (rc != 0) __throw_system_error(-rc);
    _M_id = id();
}

unsigned int thread::hardware_concurrency() noexcept {
    return nxthread_hardware_concurrency();
}

condition_variable::condition_variable() noexcept = default;
condition_variable::~condition_variable() noexcept = default;

void condition_variable::wait(unique_lock<mutex> &lock) {
    _M_cond.wait(*lock.mutex());
}

void condition_variable::notify_one() noexcept {
    _M_cond.notify_one();
}

void condition_variable::notify_all() noexcept {
    _M_cond.notify_all();
}

_GLIBCXX_END_NAMESPACE_VERSION
} // namespace std
