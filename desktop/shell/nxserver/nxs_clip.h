/*
 * The text clipboard: one copy of text, and who may use it
 *
 * Spec: docs/desktop/proposals/display-security-and-protocol-1.1.md, B2
 * (window protocol 1.3). The text lives in the desktop process, outlives the
 * app that set it and is gone when the desktop restarts or another user
 * signs in. No syscalls, no logging and no shell state here (host test:
 * tests/host/nxs_clip_test.c); callers log lengths, never text.
 *
 * Copyright (c) 2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXSERVER_NXS_CLIP_H
#define NXSERVER_NXS_CLIP_H

#include <stdint.h>

/* What the shell knows about the window that asks. */
typedef struct {
    int      locked;            /* lock screen or first-run Setup is shown */
    int      focused;           /* visible, not minimized, has the keyboard focus */
    uint64_t now_ms;
    uint64_t last_input_ms;     /* last key or button event sent to it, 0 = none */
} nxs_clip_who_t;

/*
 * The rule for reading and writing: the screen is not locked, the window has
 * the focus, and a key or button event reached it at most NXW_CLIP_INPUT_MS
 * ago. 0, or -NXW_EPERM with *why (may be NULL) a short reason for the log.
 */
int nxs_clip_access(const nxs_clip_who_t *who, const char **why);

/*
 * Replace the text with a copy of text[0..bytes). The copy is taken first
 * and the copy is checked, so memory a client can still write to is safe to
 * pass. 0; -NXW_EINVAL (size, UTF-8 or NUL) or -NXW_ENOMEM, and the old text
 * then stays.
 */
int nxs_clip_set(const void *text, uint32_t bytes);

/* The text (not NUL-terminated) and its length; NULL and 0 when empty. Valid
 * until the next nxs_clip_set or nxs_clip_clear. */
const char *nxs_clip_text(uint32_t *bytes);

/* Counts up at every change, so a caller can tell that there was one. */
uint32_t nxs_clip_generation(void);

/* Overwrite and forget the text (another user signs in). */
void nxs_clip_clear(void);

#endif /* NXSERVER_NXS_CLIP_H */
