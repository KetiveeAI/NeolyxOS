/*
 * NeolyxOS kernel cursor (kernel-internal interface)
 *
 * The pointer position and visibility userspace sets with cursor.set (128),
 * the picture cursor.image (168) gives, and who draws it: the hardware
 * cursor while the virtio-gpu display is active (NXGPU G3.3), otherwise the
 * kernel's software arrow, drawn by fb.flip into each frame.
 *
 * Spec: docs/desktop/proposals/virtio-gpu-display.md, "G3.3 amendment".
 * Userspace constants: core/nx_fb.h.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#ifndef NEOLYX_NX_CURSOR_H
#define NEOLYX_NX_CURSOR_H

#include <stdint.h>

/**
 * nx_cursor_hw_sync - Bring the cursor in line with the display: while the
 * virtio display is active and no hardware cursor is defined, define the
 * kernel arrow; once the display has fallen back, return to the software
 * arrow (and tell a cursor.image caller through cursor.set). Cheap when
 * nothing changed. Syscall context only.
 */
void nx_cursor_hw_sync(void);

/*
 * nx_cursor_hide - No pointer until the next cursor.set, and the kernel arrow
 * instead of a cursor.image picture. For the kernel's text screen after the
 * desktop ended (desktop_supervisor.c).
 */
void nx_cursor_hide(void);

/** nx_cursor_hw_active - 1 while the hardware cursor draws the pointer. */
int nx_cursor_hw_active(void);

/**
 * nx_cursor_draw_software - Draw the kernel arrow into a screen of the
 * framebuffer's size at @base (row pitch @pitch), clipped to it. Does
 * nothing while the hardware cursor is active, the cursor is hidden, or
 * @base is NULL / @pitch is below width * 4.
 */
void nx_cursor_draw_software(uint8_t *base, uint32_t pitch);

/**
 * nx_cursor_software_box - The screen area the software arrow covers,
 * [x0,x1) x [y0,y1), clipped to the framebuffer. Returns 1 and fills the
 * outputs, or 0 when it draws nothing (hidden, hardware cursor, off screen).
 */
int nx_cursor_software_box(uint32_t *x0, uint32_t *y0, uint32_t *x1, uint32_t *y1);

#endif /* NEOLYX_NX_CURSOR_H */
