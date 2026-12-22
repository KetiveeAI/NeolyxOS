/*
 * The text clipboard (see nxs_clip.h)
 *
 * Copyright (c) 2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxs_clip.h"
#include "nxw_check.h"

extern void *nx_malloc(uint64_t size);
extern void  nx_mfree(void *ptr);

static uint8_t *g_text;
static uint32_t g_bytes;
static uint32_t g_generation;

/* Overwrite before the memory goes back to the heap; volatile so the
 * compiler keeps the writes. */
static void wipe_free(uint8_t *p, uint32_t n) {
    if (!p) return;
    volatile uint8_t *v = p;
    for (uint32_t i = 0; i < n; i++) v[i] = 0;
    nx_mfree(p);
}

int nxs_clip_access(const nxs_clip_who_t *who, const char **why) {
    const char *reason = 0;
    if (!who) reason = "no window";
    else if (who->locked) reason = "the screen is locked";
    else if (!who->focused) reason = "not the active window";
    else if (who->last_input_ms == 0 || who->now_ms < who->last_input_ms ||
             who->now_ms - who->last_input_ms > NXW_CLIP_INPUT_MS) reason = "no recent key or button";
    if (why) *why = reason;
    return reason ? -NXW_EPERM : 0;
}

int nxs_clip_set(const void *text, uint32_t bytes) {
    if (!text || bytes == 0 || bytes > NXW_CLIP_MAX) return -NXW_EINVAL;
    uint8_t *copy = (uint8_t *)nx_malloc(bytes);
    if (!copy) return -NXW_ENOMEM;
    const uint8_t *src = (const uint8_t *)text;
    for (uint32_t i = 0; i < bytes; i++) copy[i] = src[i];
    if (nxw_clip_text_check(copy, bytes) != 0) {
        wipe_free(copy, bytes);
        return -NXW_EINVAL;
    }
    wipe_free(g_text, g_bytes);
    g_text = copy;
    g_bytes = bytes;
    g_generation++;
    return 0;
}

const char *nxs_clip_text(uint32_t *bytes) {
    if (bytes) *bytes = g_bytes;
    return (const char *)g_text;
}

uint32_t nxs_clip_generation(void) { return g_generation; }

void nxs_clip_clear(void) {
    if (!g_text) return;
    wipe_free(g_text, g_bytes);
    g_text = 0;
    g_bytes = 0;
    g_generation++;
}
