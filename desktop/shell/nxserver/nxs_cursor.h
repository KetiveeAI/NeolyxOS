/*
 * Which cursor shape to show (window protocol 1.3, WIN_SET_CURSOR)
 *
 * The shell fills nxs_cursor_in_t from its state every tick and shows what
 * nxs_cursor_pick returns. Nothing is remembered between ticks, so the arrow
 * comes back by itself when the pointer leaves a window or its app exits or
 * crashes. Pure (host test: tests/host/nxui_cursor_test.c).
 *
 * Copyright (c) 2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXSERVER_NXS_CURSOR_H
#define NXSERVER_NXS_CURSOR_H

#include <stdint.h>
#include "../../../sdk/nxwindow/nxwin_proto.h"

/* Window edges being resized or under the pointer */
#define NXS_EDGE_L 0x1u
#define NXS_EDGE_R 0x2u
#define NXS_EDGE_T 0x4u
#define NXS_EDGE_B 0x8u

typedef struct {
    int      covered;           /* lock screen, Setup, or an overlay, menu or
                                   dialog of the shell has the pointer */
    uint32_t edges;             /* NXS_EDGE_*, 0 when not at a resize edge */
    int      over_content;      /* over a window's content, and that window gets the pointer */
    int      focused;           /* that window has the keyboard focus */
    uint32_t shape;             /* NXW_CURSOR_* that window asked for */
} nxs_cursor_in_t;

/* NXW_CURSOR_* to show now. */
uint32_t nxs_cursor_pick(const nxs_cursor_in_t *in);

#endif /* NXSERVER_NXS_CURSOR_H */
