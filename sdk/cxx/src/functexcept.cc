/*
 * NeolyxOS C++ runtime (libnxcxx) - where the C++ library would throw.
 *
 * libstdc++'s headers report errors (std::vector::at out of range,
 * std::string too long, std::thread failing to start, ...) through the
 * std::__throw_* functions of <bits/functexcept.h>. C++ on NeolyxOS is
 * built with -fno-exceptions (docs/ZEPRA_SUPPORT.md), so each of them logs
 * the exception type and message to the kernel debug log and ends the
 * process with abort() (status 134). Nothing returns.
 *
 * Also here: std::__glibcxx_assert_fail (library precondition checks with
 * _GLIBCXX_ASSERTIONS).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <bits/functexcept.h>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include "nxcxx_internal.h"

namespace std _GLIBCXX_VISIBILITY(default) {
_GLIBCXX_BEGIN_NAMESPACE_VERSION

void __throw_bad_exception() { nxcxx::fatal("std::bad_exception", nullptr); }
void __throw_bad_alloc() { nxcxx::fatal("std::bad_alloc", "out of memory"); }
void __throw_bad_array_new_length() { nxcxx::fatal("std::bad_array_new_length", nullptr); }
void __throw_bad_cast() { nxcxx::fatal("std::bad_cast", nullptr); }
void __throw_bad_typeid() { nxcxx::fatal("std::bad_typeid", nullptr); }
void __throw_logic_error(const char *s) { nxcxx::fatal("std::logic_error", s); }
void __throw_domain_error(const char *s) { nxcxx::fatal("std::domain_error", s); }
void __throw_invalid_argument(const char *s) { nxcxx::fatal("std::invalid_argument", s); }
void __throw_length_error(const char *s) { nxcxx::fatal("std::length_error", s); }
void __throw_out_of_range(const char *s) { nxcxx::fatal("std::out_of_range", s); }
void __throw_runtime_error(const char *s) { nxcxx::fatal("std::runtime_error", s); }
void __throw_range_error(const char *s) { nxcxx::fatal("std::range_error", s); }
void __throw_overflow_error(const char *s) { nxcxx::fatal("std::overflow_error", s); }
void __throw_underflow_error(const char *s) { nxcxx::fatal("std::underflow_error", s); }
void __throw_ios_failure(const char *s) { nxcxx::fatal("std::ios_base::failure", s); }
void __throw_bad_function_call() { nxcxx::fatal("std::bad_function_call", nullptr); }

void __throw_ios_failure(const char *s, int err) {
    char msg[256];
    std::snprintf(msg, sizeof(msg), "%s (%s)", s ? s : "", std::strerror(err));
    nxcxx::fatal("std::ios_base::failure", msg);
}

void __throw_system_error(int err) {
    char msg[96];
    std::snprintf(msg, sizeof(msg), "%s (error %d)", std::strerror(err), err);
    nxcxx::fatal("std::system_error", msg);
}

void __throw_future_error(int code) {
    char msg[48];
    std::snprintf(msg, sizeof(msg), "future_errc %d", code);
    nxcxx::fatal("std::future_error", msg);
}

// libstdc++'s format: %s, %zu, %lu, %d and %% only; nxlibc's printf
// handles every one of them.
void __throw_out_of_range_fmt(const char *fmt, ...) {
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt ? fmt : "", ap);
    va_end(ap);
    nxcxx::fatal("std::out_of_range", msg);
}

_GLIBCXX_END_NAMESPACE_VERSION

void __glibcxx_assert_fail(const char *file, int line, const char *function,
                           const char *condition) noexcept {
    char msg[384];
    std::snprintf(msg, sizeof(msg), "%s:%d: %s: assertion '%s' failed",
                  file ? file : "?", line, function ? function : "?", condition ? condition : "?");
    nxcxx::fatal("C++ library precondition", msg);
}

} // namespace std
