/*
 * NeolyxOS C++ runtime - std::ctype_base character classes.
 *
 * Replaces the glibc version (which reuses glibc's private _IS* bits).
 * nxlibc's <ctype.h> is ASCII-only, and so is the "C" locale classification
 * table behind std::ctype<char> (ctype<char>::classic_table, libnxcxx):
 * bytes 128-255 belong to no class. The mask values are NeolyxOS's own.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

namespace std _GLIBCXX_VISIBILITY(default)
{
_GLIBCXX_BEGIN_NAMESPACE_VERSION

  /// @brief  Base class for ctype.
  struct ctype_base
  {
    // Non-standard typedefs.
    typedef const int*          __to_type;

    // NB: Offsets into ctype<char>::_M_table force a particular size
    // on the mask type. Because of this, we don't use an enum.
    typedef unsigned short      mask;
    static const mask upper     = 1 << 0;
    static const mask lower     = 1 << 1;
    static const mask alpha     = 1 << 2;
    static const mask digit     = 1 << 3;
    static const mask xdigit    = 1 << 4;
    static const mask space     = 1 << 5;
    static const mask print     = 1 << 6;
    static const mask cntrl     = 1 << 7;
    static const mask punct     = 1 << 8;
    static const mask blank     = 1 << 9;
    static const mask graph     = alpha | digit | punct;
    static const mask alnum     = alpha | digit;
  };

_GLIBCXX_END_NAMESPACE_VERSION
} // namespace
