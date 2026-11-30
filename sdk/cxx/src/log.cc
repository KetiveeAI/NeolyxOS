/*
 * NeolyxOS C++ runtime (libnxcxx) - diagnostics.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxcxx_internal.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <nx/sys.h>

namespace nxcxx {

void log(const char *msg) noexcept {
    char line[512];
    std::snprintf(line, sizeof(line), "[C++] %s\n", msg ? msg : "(null)");
    nxsys_debug_print(line);
}

void logf(const char *fmt, ...) noexcept {
    char body[448];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    log(body);
}

[[noreturn]] void fatal(const char *what, const char *detail) noexcept {
    logf("fatal: %s%s%s", what ? what : "error", detail ? ": " : "", detail ? detail : "");
    std::fflush(nullptr);
    std::abort();
}

} // namespace nxcxx
