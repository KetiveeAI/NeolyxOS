/*
 * NeolyxOS C++ runtime - <stdint.h> for C++ translation units.
 *
 * C++ is compiled hosted (libstdc++ needs __STDC_HOSTED__), and in hosted
 * mode GCC's own <stdint.h> forwards to the C library's. nxlibc uses the
 * compiler's freestanding definitions, so this forwards to them directly.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */
#ifndef _NXCXX_STDINT_H
#define _NXCXX_STDINT_H
#include <stdint-gcc.h>
#endif
