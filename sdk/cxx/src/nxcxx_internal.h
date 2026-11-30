/*
 * NeolyxOS C++ runtime (libnxcxx) - internal helpers.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXCXX_INTERNAL_H
#define NXCXX_INTERNAL_H

#include <cstdarg>

namespace nxcxx {

// Writes "[C++] <msg>\n" to the kernel debug log (and stderr when it is not
// the log). Never allocates, never fails.
void log(const char *msg) noexcept;

// printf-style log line with the "[C++] " prefix, at most 512 bytes.
void logf(const char *fmt, ...) noexcept __attribute__((format(printf, 1, 2)));

// Logs "[C++] fatal: <what>: <detail>" and ends the process with abort()
// (status 134). Used where the C++ library would throw: C++ code for
// NeolyxOS is built with -fno-exceptions (docs/ZEPRA_SUPPORT.md).
[[noreturn]] void fatal(const char *what, const char *detail) noexcept;

} // namespace nxcxx

#endif
