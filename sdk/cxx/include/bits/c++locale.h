/*
 * NeolyxOS C++ runtime - libstdc++ locale model: the "C" locale only.
 *
 * Replaces the host's GNU-locale bits/c++locale.h (uselocale, __locale_t).
 * nxlibc has only the "C" locale (<locale.h>), so a C++ locale handle is
 * never needed and numbers are always formatted with '.'.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef _GLIBCXX_CXX_LOCALE_H
#define _GLIBCXX_CXX_LOCALE_H 1

#pragma GCC system_header

#include <clocale>

#define _GLIBCXX_NUM_CATEGORIES 0

namespace std _GLIBCXX_VISIBILITY(default)
{
_GLIBCXX_BEGIN_NAMESPACE_VERSION

  typedef int* __c_locale;

  // Formats a double or long double for num_put. The locale is always
  // "C", so no locale switch is needed around vsnprintf.
  inline int
  __convert_from_v(const __c_locale&, char* __out, const int __size,
                   const char* __fmt, ...)
  {
    __builtin_va_list __args;
    __builtin_va_start(__args, __fmt);
    const int __ret = __builtin_vsnprintf(__out, __size, __fmt, __args);
    __builtin_va_end(__args);
    return __ret;
  }

_GLIBCXX_END_NAMESPACE_VERSION
} // namespace std

#endif
