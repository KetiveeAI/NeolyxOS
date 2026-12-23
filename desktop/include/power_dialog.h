/*
 * NeolyxOS - Shut Down / Restart dialog
 *
 * Opened from the system menu (and usable by anything in the shell). While
 * shown it is modal: it takes all pointer and keyboard input. The flow is
 * in power_flow.h.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#ifndef POWER_DIALOG_H
#define POWER_DIALOG_H

#include <stdint.h>
#include "nxcanvas.h"

/* Ask for confirmation to shut down (restart = 0) or restart. */
void power_dialog_open(int restart);
/* The same without asking: "Saving files..." and then the kernel call. */
void power_dialog_go(int restart);
int  power_dialog_visible(void);

/* Draw over everything (w, h: screen size). */
void power_dialog_render(nxc_canvas_t *c, float w, float h);
/* Call once per frame after it was presented: runs the kernel call once
 * "Saving files..." has been on screen. */
void power_dialog_after_frame(void);

/* Return 1 when the event was taken (always, while shown). */
int  power_dialog_handle_mouse(int x, int y, uint8_t buttons, uint8_t prev_buttons);
int  power_dialog_handle_key(uint8_t scancode, uint8_t pressed);

#endif /* POWER_DIALOG_H */
