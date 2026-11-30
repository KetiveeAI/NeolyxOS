/*
 * nxlibc - setlocale and localeconv: the "C" locale only (<locale.h>).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <locale.h>
#include <limits.h>
#include <string.h>

static char g_c_name[] = "C";
static char g_dot[] = ".";
static char g_empty[] = "";

char *setlocale(int category, const char *name) {
    if (category < LC_CTYPE || category > LC_ALL) return NULL;
    if (!name) return g_c_name;
    if (name[0] == '\0' || strcmp(name, "C") == 0 || strcmp(name, "POSIX") == 0) return g_c_name;
    return NULL;
}

struct lconv *localeconv(void) {
    static struct lconv c = {
        g_dot, g_empty, g_empty, g_empty, g_empty, g_empty, g_empty, g_empty, g_empty, g_empty,
        CHAR_MAX, CHAR_MAX, CHAR_MAX, CHAR_MAX, CHAR_MAX, CHAR_MAX, CHAR_MAX, CHAR_MAX,
        CHAR_MAX, CHAR_MAX, CHAR_MAX, CHAR_MAX, CHAR_MAX, CHAR_MAX,
    };
    return &c;
}
