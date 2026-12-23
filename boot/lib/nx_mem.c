/*
 * NeolyxOS UEFI loader library - memory and UCS-2 strings
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include <nxefi/nxefi.h>

/*
 * The string instructions keep copies of several megabytes (kernel.bin) fast
 * without compiler optimisation. The ABI guarantees a clear direction flag
 * on entry; the backward copy restores it.
 */
VOID *nx_memcpy(VOID *dest, const VOID *src, UINTN size) {
    VOID *d = dest;
    const VOID *s = src;

    if (size == 0 || dest == src) return dest;

    if ((UINTN)dest < (UINTN)src || (UINTN)dest - (UINTN)src >= size) {
        __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(size) : : "memory");
    } else {
        /* dest starts inside the source: copy from the end */
        d = (UINT8 *)dest + size - 1;
        s = (const UINT8 *)src + size - 1;
        __asm__ volatile("std; rep movsb; cld" : "+D"(d), "+S"(s), "+c"(size) : : "memory", "cc");
    }
    return dest;
}

VOID *nx_memset(VOID *dest, UINT8 value, UINTN size) {
    VOID *d = dest;
    __asm__ volatile("rep stosb" : "+D"(d), "+c"(size) : "a"(value) : "memory");
    return dest;
}

INTN nx_memcmp(const VOID *a, const VOID *b, UINTN size) {
    const UINT8 *x = (const UINT8 *)a;
    const UINT8 *y = (const UINT8 *)b;
    for (UINTN i = 0; i < size; i++) {
        if (x[i] != y[i]) return (INTN)x[i] - (INTN)y[i];
    }
    return 0;
}

UINTN nx_strlen16(const CHAR16 *s) {
    UINTN n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

INTN nx_strcmp16(const CHAR16 *a, const CHAR16 *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (INTN)*a - (INTN)*b;
}

BOOLEAN nx_strcpy16(CHAR16 *dest, UINTN capacity, const CHAR16 *src) {
    UINTN i = 0;
    if (!dest || capacity == 0) return FALSE;
    if (!src) {
        dest[0] = 0;
        return FALSE;
    }
    while (src[i] && i < capacity - 1) {
        dest[i] = src[i];
        i++;
    }
    dest[i] = 0;
    return src[i] == 0;
}

/*
 * GCC may emit calls to these four names in any program, also with
 * -ffreestanding (large structure copies and initialisers). The host tests
 * link the C library's own.
 */
#ifndef NXEFI_HOST_TEST
VOID *memcpy(VOID *dest, const VOID *src, UINTN size)  { return nx_memcpy(dest, src, size); }
VOID *memmove(VOID *dest, const VOID *src, UINTN size) { return nx_memcpy(dest, src, size); }
VOID *memset(VOID *dest, int value, UINTN size)        { return nx_memset(dest, (UINT8)value, size); }
int   memcmp(const VOID *a, const VOID *b, UINTN size) { return (int)nx_memcmp(a, b, size); }
#endif
