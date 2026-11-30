/*
 * nxlibc - <nx/cdefs.h>: spellings that differ between C and C++.
 *
 * nxlibc's public headers are used by C11 and C++ programs. C++ has no
 * `restrict`, `_Noreturn` or `_Static_assert`; these macros give each
 * language its own spelling with the same meaning.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXLIBC_NX_CDEFS_H
#define NXLIBC_NX_CDEFS_H

#ifdef __cplusplus
# define __NXC_RESTRICT        __restrict
# define __NXC_NORETURN        [[noreturn]]
# define __NXC_STATIC_ASSERT   static_assert
#else
# define __NXC_RESTRICT        restrict
# define __NXC_NORETURN        _Noreturn
# define __NXC_STATIC_ASSERT   _Static_assert
#endif

#endif /* NXLIBC_NX_CDEFS_H */
