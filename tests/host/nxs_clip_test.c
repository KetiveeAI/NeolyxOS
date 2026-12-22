/*
 * Host test: the clipboard store and its access rule
 * (desktop/shell/nxserver/nxs_clip.c, window protocol 1.3)
 *
 * gcc -std=c11 -O1 -Wall -Wextra -fsanitize=address,undefined \
 *     tests/host/nxs_clip_test.c desktop/shell/nxserver/nxs_clip.c \
 *     desktop/shell/nxserver/nxw_check.c -o nxs_clip_test
 *
 * Copyright (c) 2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../desktop/shell/nxserver/nxs_clip.h"
#include "../../desktop/shell/nxserver/nxw_check.h"

static int g_checks, g_failed;
static void check(int ok, const char *what) {
    g_checks++;
    if (!ok) { g_failed++; printf("FAIL %s\n", what); }
}

/* The desktop's allocator, watched: freed text must be overwritten first. */
static int   g_fail_alloc, g_live, g_dirty_free;
static struct { void *p; uint64_t n; } g_blk[8];

void *nx_malloc(uint64_t n);
void nx_mfree(void *p);
void *nx_malloc(uint64_t n) {
    if (g_fail_alloc) return NULL;
    for (int i = 0; i < 8; i++) {
        if (g_blk[i].p) continue;
        g_blk[i].p = malloc(n);         /* exact size: ASan sees any overrun */
        g_blk[i].n = n;
        g_live++;
        return g_blk[i].p;
    }
    return NULL;
}
void nx_mfree(void *p) {
    for (int i = 0; i < 8; i++) {
        if (!p || g_blk[i].p != p) continue;
        for (uint64_t k = 0; k < g_blk[i].n; k++) if (((uint8_t *)p)[k]) { g_dirty_free++; break; }
        free(p);
        g_blk[i].p = NULL;
        g_live--;
        return;
    }
    g_failed++;
    printf("FAIL free of an unknown block\n");
}

static int holds(const char *want) {
    uint32_t n = 99;
    const char *t = nxs_clip_text(&n);
    return t && n == strlen(want) && memcmp(t, want, n) == 0;
}

int main(void) {
    /* ---- Rule ---- */
    const char *why = NULL;
    nxs_clip_who_t w = { 0, 1, 5000, 4500 };
    check(nxs_clip_access(&w, &why) == 0 && !why, "active window with recent input is allowed");
    w.last_input_ms = 4000;
    check(nxs_clip_access(&w, &why) == 0, "exactly 1000 ms after the input is allowed");
    w.last_input_ms = 3999;
    check(nxs_clip_access(&w, &why) == -NXW_EPERM && why, "1001 ms after the input is refused");
    w.last_input_ms = 0; w.now_ms = 500;
    check(nxs_clip_access(&w, &why) == -NXW_EPERM, "a window that never had input is refused, also just after boot");
    w.now_ms = 5000; w.last_input_ms = 6000;
    check(nxs_clip_access(&w, &why) == -NXW_EPERM, "input time in the future is refused");
    w.last_input_ms = 5000; w.focused = 0;
    check(nxs_clip_access(&w, &why) == -NXW_EPERM, "a background window is refused with fresh input");
    w.focused = 1; w.locked = 1;
    check(nxs_clip_access(&w, &why) == -NXW_EPERM && strstr(why, "locked"), "the active window is refused while locked");
    check(nxs_clip_access(NULL, NULL) == -NXW_EPERM, "no window is refused");

    /* ---- Store ---- */
    uint32_t n = 7;
    check(nxs_clip_text(&n) == NULL && n == 0, "empty at start");
    uint32_t g0 = nxs_clip_generation();
    nxs_clip_clear();
    check(nxs_clip_generation() == g0, "clearing an empty clipboard is no change");
    check(nxs_clip_set("hello", 5) == 0 && holds("hello") && nxs_clip_generation() == g0 + 1, "set and read");
    char src[] = "caf\xC3\xA9\n\t\xF0\x9F\x98\x80";
    check(nxs_clip_set(src, (uint32_t)strlen(src)) == 0, "UTF-8 with a newline and tab");
    src[0] = 'X';
    check(holds("caf\xC3\xA9\n\t\xF0\x9F\x98\x80"), "the clipboard is a copy");
    check(g_live == 1, "one copy is kept");

    uint32_t g1 = nxs_clip_generation();
    check(nxs_clip_set("a\0b", 3) == -NXW_EINVAL, "NUL inside refused");
    check(nxs_clip_set("ab\0", 3) == -NXW_EINVAL, "NUL at the end refused");
    check(nxs_clip_set("a\xFF", 2) == -NXW_EINVAL, "invalid UTF-8 refused");
    check(nxs_clip_set("ab\xE2\x82", 4) == -NXW_EINVAL, "character cut at the end refused");
    check(nxs_clip_set("\xC0\xAF", 2) == -NXW_EINVAL && nxs_clip_set("\xED\xA0\x80", 3) == -NXW_EINVAL &&
          nxs_clip_set("\xF4\x90\x80\x80", 4) == -NXW_EINVAL, "overlong, surrogate and above U+10FFFF refused");
    check(nxs_clip_set("a", 0) == -NXW_EINVAL && nxs_clip_set(NULL, 1) == -NXW_EINVAL, "no text refused");
    char *big = malloc(NXW_CLIP_MAX + 1u);
    memset(big, 'z', NXW_CLIP_MAX + 1u);
    check(nxs_clip_set(big, NXW_CLIP_MAX + 1u) == -NXW_EINVAL && nxs_clip_set(big, UINT32_MAX) == -NXW_EINVAL,
          "more than 1 MiB refused before it is read");
    g_fail_alloc = 1;
    check(nxs_clip_set("new", 3) == -NXW_ENOMEM, "out of memory reported");
    g_fail_alloc = 0;
    check(holds("caf\xC3\xA9\n\t\xF0\x9F\x98\x80") && nxs_clip_generation() == g1, "every refusal keeps the old text");
    check(nxs_clip_set(big, NXW_CLIP_MAX) == 0 && nxs_clip_text(&n) && n == NXW_CLIP_MAX, "exactly 1 MiB accepted");
    free(big);
    nxs_clip_clear();
    check(nxs_clip_text(&n) == NULL && n == 0 && nxs_clip_generation() == g1 + 2, "clear empties it and counts");
    check(g_live == 0 && g_dirty_free == 0, "all text freed, and overwritten before");

    printf("%d checks\nRESULT: %s\n", g_checks, g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
