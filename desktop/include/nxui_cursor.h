/*
 * NxUI cursor pictures: the shapes of window protocol 1.3 (WIN_SET_CURSOR)
 *
 * Every shape is a 32x32 premultiplied picture drawn once with NXCanvas
 * paths, in the arrow's style: white body, dark outline, soft shadow. The
 * same pictures are drawn into frames (software cursor) and given to the
 * kernel's hardware cursor, so both look the same. Pure drawing: no
 * syscalls and no shell state (host test: tests/host/nxui_cursor_test.c).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_NXUI_CURSOR_H
#define NEOLYX_NXUI_CURSOR_H

#include <stdint.h>
#include "nxcanvas.h"

#define NXUI_CURSOR_SIZE 32     /* width and height of every picture */

/* Values are frozen: they are the NXW_CURSOR_* values of the window
 * protocol (checked at compile time in desktop_shell.c). */
typedef enum {
    NXUI_CURSOR_DEFAULT = 0,    /* arrow */
    NXUI_CURSOR_TEXT,
    NXUI_CURSOR_POINTER,
    NXUI_CURSOR_CROSSHAIR,
    NXUI_CURSOR_MOVE,
    NXUI_CURSOR_WAIT,
    NXUI_CURSOR_RESIZE_EW,
    NXUI_CURSOR_RESIZE_NS,
    NXUI_CURSOR_RESIZE_NWSE,
    NXUI_CURSOR_RESIZE_NESW,
    NXUI_CURSOR_NOT_ALLOWED,
    NXUI_CURSOR_HIDDEN,         /* no picture */
    NXUI_CURSOR_COUNT
} nxui_cursor_shape_t;

/* The pixel of the picture that is the pointer position. An unknown shape
 * gives the arrow's. */
void nxui_cursor_hot(uint32_t shape, int32_t *hot_x, int32_t *hot_y);

/*
 * Create *s (NXUI_CURSOR_SIZE square) and draw shape into it. The caller
 * owns the surface. NXC_ERR_INVALID_ARG for HIDDEN or an unknown shape; on
 * any error *s holds no memory.
 */
nxc_status_t nxui_cursor_picture(uint32_t shape, nxc_surface_t *s);

#endif /* NEOLYX_NXUI_CURSOR_H */
