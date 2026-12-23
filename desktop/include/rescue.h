/*
 * NeolyxOS Rescue - the desktop's rescue mode (docs/RECOVERY.md).
 *
 * The Rescue screen takes the place of the wallpaper, dock and menu bar;
 * the browser's window is drawn over it. The shell calls these hooks, and
 * starts nothing but the browser while rescue_active().
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#ifndef RESCUE_H
#define RESCUE_H

#include <stdint.h>
#include "nxcanvas.h"

#define RESCUE_BROWSER      "Zepra"         /* launch name (g_disk_apps) */
#define RESCUE_BROWSER_PATH "/apps/Zepra"
#define RESCUE_BROWSER_ARG  "--recovery"

/* From the process arguments, before desktop_init(). */
void rescue_set_args(long argc, char *const *argv);
int  rescue_active(void);
/* Once the network client is up. */
void rescue_init(void);
/* From the event loop. 1 when the screen has to be drawn again. */
int  rescue_poll(void);
void rescue_render(nxc_canvas_t *c);
void rescue_handle_mouse(int32_t x, int32_t y, uint8_t buttons, uint8_t prev_buttons);
void rescue_handle_key(uint8_t scancode, uint8_t pressed);
void rescue_handle_scroll(int32_t notches);

/* ---- desktop_shell.c ---- */
/* A browser started here is alive (connected, or just started). */
int desktop_browser_running(void);
/* Bring its window up. 0, or -1 when it has none (yet). */
int desktop_browser_show(void);

#endif /* RESCUE_H */
