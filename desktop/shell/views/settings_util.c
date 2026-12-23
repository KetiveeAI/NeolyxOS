/*
 * NeolyxOS - System Settings: logging and small string helpers
 *
 * Shared by the Settings program and by the preference store the desktop
 * keeps (settings_prefs.c). Both are freestanding: no libc.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include "settings_internal.h"
#include "nxsyscall.h"

/* ============ Logging ============ */

void settings_log(const char *msg) {
    if (!msg) return;
    nx_debug_print("[SETTINGS] ");
    nx_debug_print(msg);
    nx_debug_print("\n");
}

void settings_log2(const char *msg, const char *value) {
    if (!msg) return;
    nx_debug_print("[SETTINGS] ");
    nx_debug_print(msg);
    if (value) nx_debug_print(value);
    nx_debug_print("\n");
}

/* ============ String helpers ============ */

int sx_strlen(const char *s) {
    int n = 0;
    if (!s) return 0;
    while (s[n] && n < 0x7FFFFFFF) n++;
    return n;
}

void sx_strcpy(char *dst, const char *src, int cap) {
    if (!dst || cap <= 0) return;
    int i = 0;
    if (src) {
        while (src[i] && i < cap - 1) { dst[i] = src[i]; i++; }
    }
    dst[i] = '\0';
}

void sx_strcat(char *dst, const char *src, int cap) {
    if (!dst || !src || cap <= 0) return;
    int n = sx_strlen(dst);
    if (n >= cap) { dst[cap - 1] = '\0'; return; }
    sx_strcpy(dst + n, src, cap - n);
}

int sx_streq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static char sx_lower(char ch) { return (ch >= 'A' && ch <= 'Z') ? (char)(ch + 32) : ch; }

int sx_streq_ci(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && sx_lower(*a) == sx_lower(*b)) { a++; b++; }
    return sx_lower(*a) == sx_lower(*b);
}

int sx_contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle) return 0;
    if (!needle[0]) return 1;
    for (const char *h = hay; *h; h++) {
        const char *p = h, *q = needle;
        while (*p && *q && sx_lower(*p) == sx_lower(*q)) { p++; q++; }
        if (!*q) return 1;
    }
    return 0;
}

char *sx_itoa(int64_t v, char *dst, int cap) {
    if (!dst || cap <= 0) return dst;
    char tmp[24];
    int n = 0, neg = v < 0;
    uint64_t u = neg ? (uint64_t)(-(v + 1)) + 1u : (uint64_t)v;
    do { tmp[n++] = (char)('0' + (int)(u % 10u)); u /= 10u; } while (u && n < 22);
    if (neg) tmp[n++] = '-';
    int i = 0;
    while (n > 0 && i < cap - 1) dst[i++] = tmp[--n];
    dst[i] = '\0';
    return dst;
}

void sx_join3(char *dst, int cap, const char *a, const char *b, const char *c) {
    if (!dst || cap <= 0) return;
    dst[0] = '\0';
    if (a) sx_strcat(dst, a, cap);
    if (b) sx_strcat(dst, b, cap);
    if (c) sx_strcat(dst, c, cap);
}
