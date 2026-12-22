/*
 * NeolyxOS Framebuffer Presentation ABI (public)
 *
 * fb.flip_rects (syscall 148, ABI 1.2): copy only the given rectangles of a
 * linear back buffer to the screen. Used by the window server (the desktop)
 * to present damaged regions instead of whole frames.
 *
 * Spec: docs/desktop/proposals/nxserver-window-protocol.md (approved
 * 2026-11-01). Layouts here are frozen once 1.0 ships.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_NX_FB_H
#define NEOLYX_NX_FB_H

#include <stdint.h>

/* One screen rectangle, in pixels */
typedef struct {
    int32_t  x, y;          /* top-left; may be negative (clipped) */
    uint32_t w, h;          /* 0 = empty (skipped) */
} nx_fb_rect_t;

#define NX_FB_RECTS_MAX         64          /* rectangles per fb.flip_rects call */

/* nx_abi_info_t.flags: fb.flip_rects is available */
#define NX_ABI_FLAG_FB_RECTS    0x0004u

/* nx_abi_info_t.flags: only system processes reach the screen, the cursor
 * and the global input queue. For any other process fb.map, fb.flip,
 * fb.flip_rects, input.poll, input.register, cursor.set and nxgame.* are
 * -EPERM, fb.info reports base_addr 0, and the framebuffer is not mapped for
 * user mode (a write to it ends the process). Apps draw and get input
 * through the window server.
 * Spec: docs/desktop/proposals/display-security-and-protocol-1.1.md, Part A. */
#define NX_ABI_FLAG_DISPLAY_SECURE  0x0010u

_Static_assert(sizeof(nx_fb_rect_t) == 16, "nx_fb_rect_t layout is frozen at 16 bytes");

/*
 * cursor.image (syscall 168, system processes only; NXGPU G3.3, spec:
 * docs/desktop/proposals/virtio-gpu-display.md, "G3.3 amendment"):
 *   int cursor.image(const uint32_t *pixels, uint32_t size, uint32_t hot)
 * Gives the hardware cursor the caller's picture: width x height
 * premultiplied 0xAARRGGBB words, row by row. 0 = the hardware cursor shows
 * it (stop drawing your own); -ENODEV (or -ENOSYS on an older kernel) = no
 * hardware cursor, keep drawing your own. pixels == 0 returns to the
 * kernel arrow.
 */
#define NX_CURSOR_MAX_DIM           64u
#define NX_CURSOR_SIZE(w, h)        ((uint32_t)(w) | ((uint32_t)(h) << 16))
#define NX_CURSOR_HOT(x, y)         ((uint32_t)(x) | ((uint32_t)(y) << 16))

/* cursor.set (128) returns this, instead of 0, to the process whose
 * cursor.image picture is gone (the display fell back): draw your own
 * cursor again. It keeps doing so until that process calls cursor.image
 * again (a new picture, or pixels == 0). Every other caller gets 0.
 * Other cursor.image results (-EPERM, -EINVAL, -EFAULT, -EIO): see the spec. */
#define NX_CURSOR_SOFTWARE          1

/*
 * Clip r to a screen of sw x sh pixels. Pure arithmetic in 64 bits, so no
 * input can overflow. Shared by the kernel and the host unit test.
 * @return 1 and [*x0, *x1) x [*y0, *y1) set when something is left, 0 when empty
 */
static inline int nx_fb_clip_rect(const nx_fb_rect_t *r, uint32_t sw, uint32_t sh,
                                  uint32_t *x0, uint32_t *y0, uint32_t *x1, uint32_t *y1) {
    int64_t l = r->x, t = r->y;
    int64_t rr = l + (int64_t)r->w, b = t + (int64_t)r->h;
    if (l < 0) l = 0;
    if (t < 0) t = 0;
    if (rr > (int64_t)sw) rr = (int64_t)sw;
    if (b > (int64_t)sh) b = (int64_t)sh;
    if (l >= rr || t >= b) return 0;
    *x0 = (uint32_t)l;
    *y0 = (uint32_t)t;
    *x1 = (uint32_t)rr;
    *y1 = (uint32_t)b;
    return 1;
}

#endif /* NEOLYX_NX_FB_H */
