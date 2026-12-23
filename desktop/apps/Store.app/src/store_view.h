/*
 * NeolyxOS Store - its window (an app view, see desktop/include/app_view.h)
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_STORE_VIEW_H
#define NEOLYX_STORE_VIEW_H

#include "desktop_shell.h"
#include "store_model.h"

/** store_view_setup - Give the view its model. Call before it is opened. */
void store_view_setup(store_model_t *model);

int  store_view_open(uint32_t win_id);
void store_view_render(desktop_window_t *win, void *ctx);
void store_view_key(desktop_window_t *win, uint8_t sc, uint8_t pressed, void *ctx);
void store_view_mouse(desktop_window_t *win, int32_t lx, int32_t ly, uint8_t b, uint8_t pb, void *ctx);
void store_view_scroll(desktop_window_t *win, int32_t lx, int32_t ly, int32_t notches, void *ctx);
int  store_view_close(void);

#endif /* NEOLYX_STORE_VIEW_H */
