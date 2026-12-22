/*
 * Which cursor shape to show (see nxs_cursor.h)
 *
 * Copyright (c) 2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxs_cursor.h"

uint32_t nxs_cursor_pick(const nxs_cursor_in_t *in) {
    if (!in || in->covered) return NXW_CURSOR_DEFAULT;
    if (in->edges) {
        int l = (in->edges & NXS_EDGE_L) != 0, r = (in->edges & NXS_EDGE_R) != 0;
        int t = (in->edges & NXS_EDGE_T) != 0, b = (in->edges & NXS_EDGE_B) != 0;
        if ((l && t) || (r && b)) return NXW_CURSOR_RESIZE_NWSE;
        if ((r && t) || (l && b)) return NXW_CURSOR_RESIZE_NESW;
        return (l || r) ? NXW_CURSOR_RESIZE_EW : NXW_CURSOR_RESIZE_NS;
    }
    if (!in->over_content || in->shape >= NXW_CURSOR_COUNT) return NXW_CURSOR_DEFAULT;
    /* An app may hide the pointer only while the user works in it */
    if (in->shape == NXW_CURSOR_HIDDEN && !in->focused) return NXW_CURSOR_DEFAULT;
    return in->shape;
}
