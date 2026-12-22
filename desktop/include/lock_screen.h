/*
 * NeolyxOS - lock screen and sign-in at boot
 *
 * A full-screen layer that covers everything and takes all input until the
 * account password is right. desktop_shell.c calls these hooks. While it is
 * active the shell draws nothing else, so no window, menu or dialog can
 * show through. The rules are in lock_flow.h; docs/desktop/lock-screen.md
 * describes the whole path.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#ifndef LOCK_SCREEN_H
#define LOCK_SCREEN_H

#include <stdint.h>
#include "nxcanvas.h"

/* Boot: read the account store and the Setup marker, and show sign-in when
 * there is an account. Call after the password policy is loaded. */
void lock_screen_init(void);

/* Lock now. 0 when locked, -1 when this computer has no account. */
int lock_screen_lock(void);

int lock_screen_is_active(void);
/* A password check is running: call lock_screen_poll again without waiting. */
int lock_screen_busy(void);

/* Once per loop turn. Does up to a few milliseconds of a running check.
 * Returns 1 when this call unlocked the screen. */
int lock_screen_poll(void);

/* Account signed in by the last unlock (static, never NULL). */
const char *lock_screen_user(void);

/* What must be drawn again since the last call: 0 nothing, 1 *r, 2 everything. */
int lock_screen_damage(nxc_irect_t *r);

/* Draw over everything. time_text "HH:MM", date_text "Tuesday, 22 December". */
void lock_screen_render(nxc_canvas_t *c, const char *time_text, const char *date_text);

/* Return 1 when the event was taken: always while active, and for the rest
 * of the key press that unlocked the screen. */
int lock_screen_handle_key(uint8_t scancode, uint8_t pressed, char ascii, int caps_lock);
int lock_screen_handle_mouse(int32_t x, int32_t y, uint8_t buttons, uint8_t prev_buttons);

#endif /* LOCK_SCREEN_H */
