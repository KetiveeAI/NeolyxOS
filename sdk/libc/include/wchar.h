/*
 * nxlibc - <wchar.h> (partial)
 *
 * NeolyxOS has no wide-character library yet. This header provides only
 * the types that other headers (and the C++ standard library's
 * char_traits) need: mbstate_t, wint_t, WEOF and the wchar_t limits.
 * The wide string and conversion functions (wcslen, mbrtowc, ...) are not
 * declared; docs/ZEPRA_SUPPORT.md lists them as missing.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXLIBC_WCHAR_H
#define NXLIBC_WCHAR_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Conversion state for the multibyte functions (UTF-8 when they arrive) */
typedef struct {
    unsigned int __count;       /* bytes still expected */
    unsigned int __value;       /* code point bits gathered so far */
} mbstate_t;

#ifndef __WINT_TYPE__
#define __WINT_TYPE__ unsigned int
#endif
typedef __WINT_TYPE__ wint_t;

#define WEOF       ((wint_t)0xFFFFFFFFu)
#define WCHAR_MIN  __WCHAR_MIN__
#define WCHAR_MAX  __WCHAR_MAX__

#ifdef __cplusplus
}
#endif

#endif /* NXLIBC_WCHAR_H */
