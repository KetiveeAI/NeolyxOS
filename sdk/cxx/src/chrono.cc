/*
 * NeolyxOS C++ runtime (libnxcxx) - clocks and sleeping.
 *
 *   std::chrono::steady_clock  milliseconds since boot (nxthread_now_ms,
 *                              the kernel's tick counter); never goes back.
 *   std::chrono::system_clock  UTC. The kernel's real-time clock has
 *                              one-second resolution, so the first call
 *                              anchors it to the steady clock and later
 *                              calls advance with millisecond resolution
 *                              from there. When the real-time clock is not
 *                              set, it counts from the Unix epoch at boot
 *                              (logged once).
 *   std::this_thread::sleep_for/sleep_until (__sleep_for).
 *   __nxcxx_deadline_ms        absolute system-clock time -> steady
 *                              deadline, for the timed waits of
 *                              bits/gthr-default.h.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <chrono>
#include <thread>
#include <ctime>
#include <cstdint>
#include <nx/thread.h>
#include "nxcxx_internal.h"

namespace {

bool          g_anchored = false;
std::int64_t  g_anchor_unix_ms = 0;     // UTC at the anchor
std::uint64_t g_anchor_steady_ms = 0;   // steady clock at the anchor

std::int64_t system_now_ms() noexcept {
    std::uint64_t steady = nxthread_now_ms();
    if (!g_anchored) {
        struct timespec ts {};
        if (timespec_get(&ts, TIME_UTC) == TIME_UTC) {
            g_anchor_unix_ms = static_cast<std::int64_t>(ts.tv_sec) * 1000;
        } else {
            nxcxx::log("system_clock: the real-time clock is not set; counting from 1970-01-01 at boot");
            g_anchor_unix_ms = static_cast<std::int64_t>(steady);
        }
        g_anchor_steady_ms = steady;
        g_anchored = true;
    }
    return g_anchor_unix_ms + static_cast<std::int64_t>(steady - g_anchor_steady_ms);
}

} // namespace

namespace std _GLIBCXX_VISIBILITY(default) {
_GLIBCXX_BEGIN_NAMESPACE_VERSION
namespace chrono {
inline namespace _V2 {

system_clock::time_point system_clock::now() noexcept {
    return time_point(duration(chrono::milliseconds(system_now_ms())));
}

steady_clock::time_point steady_clock::now() noexcept {
    return time_point(duration(chrono::milliseconds(nxthread_now_ms())));
}

} // inline namespace _V2
} // namespace chrono

namespace this_thread {

void __sleep_for(chrono::seconds s, chrono::nanoseconds ns) {
    if (s.count() < 0 || (s.count() == 0 && ns.count() <= 0)) {
        nxthread_yield();
        return;
    }
    // Round up: a sleep never ends early
    std::uint64_t ms = static_cast<std::uint64_t>(s.count()) * 1000u
                     + static_cast<std::uint64_t>((ns.count() + 999999) / 1000000);
    nxthread_sleep_ms(ms);
}

} // namespace this_thread
_GLIBCXX_END_NAMESPACE_VERSION
} // namespace std

extern "C" std::uint64_t __nxcxx_deadline_ms(const struct timespec *abs) {
    std::uint64_t now = nxthread_now_ms();
    if (!abs) return now ? now : 1;
    std::int64_t target_ms = static_cast<std::int64_t>(abs->tv_sec) * 1000
                           + (static_cast<std::int64_t>(abs->tv_nsec) + 999999) / 1000000;
    std::int64_t delta = target_ms - system_now_ms();
    if (delta <= 0) return now ? now : 1;
    return now + static_cast<std::uint64_t>(delta);
}
