/*
 * nxlibc - multibyte conversion for the "C" locale (mblen, mbtowc,
 * wctomb, mbstowcs, wcstombs).
 *
 * NeolyxOS programs run in the "C" locale (<locale.h>), whose multibyte
 * encoding is one byte per character (MB_CUR_MAX 1): byte b converts to
 * wide character b and back. Wide characters above 0xFF have no
 * single-byte form and fail with EILSEQ. The encoding has no shift state.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdlib.h>
#include <errno.h>

int mblen(const char *s, size_t n) {
    if (!s) return 0;           /* stateless */
    if (n == 0) return -1;
    return *s ? 1 : 0;
}

int mbtowc(wchar_t *__NXC_RESTRICT pwc, const char *__NXC_RESTRICT s, size_t n) {
    if (!s) return 0;
    if (n == 0) return -1;
    unsigned char c = (unsigned char)*s;
    if (pwc) *pwc = (wchar_t)c;
    return c ? 1 : 0;
}

int wctomb(char *s, wchar_t wc) {
    if (!s) return 0;
    if ((unsigned long)wc > 0xFFu) {
        errno = EILSEQ;
        return -1;
    }
    *s = (char)(unsigned char)wc;
    return 1;
}

size_t mbstowcs(wchar_t *__NXC_RESTRICT dst, const char *__NXC_RESTRICT src, size_t n) {
    if (!src) {
        errno = EINVAL;
        return (size_t)-1;
    }
    size_t i = 0;
    if (!dst) {
        while (src[i]) i++;
        return i;
    }
    for (; i < n; i++) {
        dst[i] = (wchar_t)(unsigned char)src[i];
        if (!src[i]) return i;
    }
    return i;
}

size_t wcstombs(char *__NXC_RESTRICT dst, const wchar_t *__NXC_RESTRICT src, size_t n) {
    if (!src) {
        errno = EINVAL;
        return (size_t)-1;
    }
    size_t i = 0;
    for (;; i++) {
        if ((unsigned long)src[i] > 0xFFu) {
            errno = EILSEQ;
            return (size_t)-1;
        }
        if (!src[i]) {
            if (dst && i < n) dst[i] = '\0';
            return i;
        }
        if (dst) {
            if (i >= n) return i;
            dst[i] = (char)(unsigned char)src[i];
        }
    }
}
