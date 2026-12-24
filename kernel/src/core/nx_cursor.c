/*
 * NeolyxOS kernel cursor: cursor.set (128) and cursor.image (168)
 *
 * The kernel keeps one pointer position and visibility (cursor.set) for the
 * whole system. Who draws it:
 *
 *   - Hardware cursor (NXGPU G3.3), while the virtio-gpu display is active:
 *     the kernel arrow, or the picture a system process gave with
 *     cursor.image. Moving the pointer then sends one MOVE_CURSOR and copies
 *     no frame; fb.flip no longer draws the arrow into frames.
 *   - Software arrow otherwise: fb.flip draws it into every frame (as
 *     before G3.3). fb.flip_rects never draws it; the window server draws
 *     its own cursor.
 *
 * When the virtio display falls back to GOP, the software arrow returns,
 * and a cursor.image caller learns it from cursor.set's NX_CURSOR_SOFTWARE.
 *
 * Spec: docs/desktop/proposals/virtio-gpu-display.md, "G3.3 amendment".
 * Concurrency: one CPU runs the kernel and syscalls run with interrupts
 * off, so this state has no lock (as the virtio driver's); SMP needs one.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "core/nx_cursor.h"
#include "core/cursor_image.h"
#include "core/nx_display.h"
#include "core/nx_fb.h"
#include "core/process.h"
#include "core/syscall.h"
#include "drivers/virtio_gpu.h"

extern void serial_puts(const char *s);
extern void serial_putc(char c);

extern uint32_t g_framebuffer_width;
extern uint32_t g_framebuffer_height;

#define CUR_TAG             "[CURSOR] "
#define CUR_LOG_PICTURES 4u     /* accepted cursor.image calls logged per boot */
#define CUR_DENY_LOG_MAX    8   /* -EPERM lines logged per boot, then one notice */
#define CUR_FAIL_LOG_MAX    8   /* other refused cursor.image calls logged per boot */

/* Who draws the pointer */
#define HW_NONE     0           /* software arrow (fb.flip draws it) */
#define HW_ARROW    1           /* hardware cursor, kernel arrow */
#define HW_CUSTOM   2           /* hardware cursor, cursor.image picture */

static volatile int32_t g_cursor_x = 100;
static volatile int32_t g_cursor_y = 100;
static volatile int g_cursor_visible = 1;

static int g_hw = HW_NONE;
static int g_hw_unavailable;    /* defining failed without a fallback: stay software */
static int g_custom_lost;       /* a cursor.image picture was lost to a fallback */
static uint64_t g_custom_pid;   /* process whose picture it is (told about the loss) */

/* The picture being sent (16 KiB; static, not on the syscall stack) */
static uint32_t g_img[CURSOR_HW_PIXELS];

static void cur_dec(uint64_t v) {
    char buf[21];
    int i = 20;
    buf[i] = '\0';
    if (v == 0) { serial_putc('0'); return; }
    while (v > 0 && i > 0) { buf[--i] = (char)('0' + (v % 10)); v /= 10; }
    serial_puts(&buf[i]);
}

/* Define the kernel arrow as the hardware cursor; returns VIRTIO_OK or the
 * driver's error (after which the display may have fallen back) */
static int cur_define_arrow(void) {
    cursor_arrow_hw_image(g_img);
    return virtio_gpu_cursor_define(g_img, 0, 0, g_cursor_x, g_cursor_y, g_cursor_visible);
}

void nx_cursor_hw_sync(void) {
    if (g_hw != HW_NONE) {
        if (virtio_gpu_cursor_active()) return;
        /* The display fell back since the cursor was defined */
        if (g_hw == HW_CUSTOM) g_custom_lost = 1;
        g_hw = HW_NONE;
        serial_puts(CUR_TAG "hardware cursor gone with the virtio display; "
                    "fb.flip draws the kernel arrow again\n");
        return;
    }
    if (g_hw_unavailable || !virtio_gpu_display_active()) return;
    int rc = cur_define_arrow();
    if (rc == VIRTIO_OK) {
        g_hw = HW_ARROW;
        serial_puts(CUR_TAG "hardware cursor: kernel arrow; pointer moves copy no frame\n");
        return;
    }
    /* Logged by the driver. A device failure also turned the display off;
     * either way the software arrow stays, and this is not retried. */
    g_hw_unavailable = 1;
}

int nx_cursor_hw_active(void) {
    return g_hw != HW_NONE;
}

void nx_cursor_draw_software(uint8_t *base, uint32_t pitch) {
    if (g_hw != HW_NONE || !g_cursor_visible || !base) return;
    if (pitch < (uint64_t)g_framebuffer_width * 4u) return;
    const uint32_t pitch_px = pitch / 4u;
    uint32_t *fb = (uint32_t *)base;
    const int32_t cx = g_cursor_x, cy = g_cursor_y;

    for (int row = 0; row < CURSOR_ARROW_H; row++) {
        int64_t py = (int64_t)cy + row;
        if (py < 0 || py >= (int64_t)g_framebuffer_height) continue;
        for (int col = 0; col < CURSOR_ARROW_W; col++) {
            int64_t px = (int64_t)cx + col;
            if (px < 0 || px >= (int64_t)g_framebuffer_width) continue;
            uint32_t color = cursor_arrow_pixel(row, col);
            if (color) fb[(uint64_t)py * pitch_px + (uint64_t)px] = color;
        }
    }
}

int nx_cursor_software_box(uint32_t *x0, uint32_t *y0, uint32_t *x1, uint32_t *y1) {
    if (!x0 || !y0 || !x1 || !y1) return 0;
    if (g_hw != HW_NONE || !g_cursor_visible) return 0;
    int64_t l = g_cursor_x, t = g_cursor_y;
    int64_t r = l + CURSOR_ARROW_W, b = t + CURSOR_ARROW_H;
    if (l < 0) l = 0;
    if (t < 0) t = 0;
    if (r > (int64_t)g_framebuffer_width) r = g_framebuffer_width;
    if (b > (int64_t)g_framebuffer_height) b = g_framebuffer_height;
    if (l >= r || t >= b) return 0;
    *x0 = (uint32_t)l; *y0 = (uint32_t)t; *x1 = (uint32_t)r; *y1 = (uint32_t)b;
    return 1;
}

void nx_cursor_hide(void) {
    g_cursor_visible = 0;
    nx_cursor_hw_sync();
    /* The picture of a desktop that is gone is nobody's any more */
    if (g_hw == HW_CUSTOM && cur_define_arrow() == VIRTIO_OK) g_hw = HW_ARROW;
    g_custom_lost = 0;
    g_custom_pid = 0;
    if (g_hw != HW_NONE && virtio_gpu_cursor_move(g_cursor_x, g_cursor_y, 0) != VIRTIO_OK) {
        nx_cursor_hw_sync();        /* the driver fell back (logged) */
    }
}

/* int cursor.set(int x, int y, int visible), system processes only: 0, or
 * NX_CURSOR_SOFTWARE once a cursor.image picture was lost to a fallback */
int64_t sys_cursor_set_impl(uint64_t x, uint64_t y, uint64_t visible, uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    if (nx_display_require_system(SYS_CURSOR_SET) != 0) return -EPERM;
    g_cursor_x = (int32_t)x;
    g_cursor_y = (int32_t)y;
    g_cursor_visible = visible ? 1 : 0;

    nx_cursor_hw_sync();
    if (g_hw != HW_NONE) {
        if (virtio_gpu_cursor_move(g_cursor_x, g_cursor_y, g_cursor_visible) != VIRTIO_OK) {
            nx_cursor_hw_sync();    /* the driver fell back (logged) */
        }
    }
    /* Only the process whose picture was lost is told; for every other
     * caller cursor.set keeps returning 0, as before G3.3 */
    process_t *proc = process_current();
    if (g_custom_lost && proc && proc->pid == g_custom_pid) return NX_CURSOR_SOFTWARE;
    return 0;
}

static void cur_log_denied(const process_t *proc) {
    static uint32_t denied = 0;
    denied++;
    if (denied <= CUR_DENY_LOG_MAX) {
        serial_puts(CUR_TAG "DENIED cursor.image from PID ");
        cur_dec(proc ? proc->pid : 0);
        serial_puts(" (not a system process, -EPERM)\n");
        if (denied == CUR_DENY_LOG_MAX) {
            serial_puts(CUR_TAG "further cursor.image denials are not logged\n");
        }
    }
}

/* Log a refused cursor.image (not -EPERM); the first CUR_FAIL_LOG_MAX per boot */
static int64_t cur_refuse(const process_t *proc, const char *why, int64_t rc) {
    static uint32_t refused = 0;
    refused++;
    if (refused <= CUR_FAIL_LOG_MAX) {
        serial_puts(CUR_TAG "cursor.image from PID ");
        cur_dec(proc ? proc->pid : 0);
        serial_puts(" refused: ");
        serial_puts(why);
        serial_puts("\n");
        if (refused == CUR_FAIL_LOG_MAX) {
            serial_puts(CUR_TAG "further refused cursor.image calls are not logged\n");
        }
    }
    return rc;
}

/* int cursor.image(const uint32_t *pixels, uint32_t size, uint32_t hot) */
int64_t sys_cursor_image_impl(uint64_t upixels, uint64_t size, uint64_t hot,
                              uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;

    /* Privilege first, so an app learns nothing from argument checks */
    process_t *proc = process_current();
    if (!proc || !(proc->flags & PROC_FLAG_SYSTEM)) {
        cur_log_denied(proc);
        return -EPERM;
    }

    if (upixels == 0) {
        /* Back to the kernel arrow (sync first: the display may have fallen
         * back already, and then there is nothing to redefine) */
        nx_cursor_hw_sync();
        int had = (g_hw == HW_CUSTOM) || g_custom_lost;
        if (g_hw == HW_CUSTOM) {
            if (cur_define_arrow() == VIRTIO_OK) {
                g_hw = HW_ARROW;
            } else {
                nx_cursor_hw_sync();    /* the driver fell back (logged) */
            }
        }
        g_custom_lost = 0;              /* the caller gave the picture up */
        g_custom_pid = 0;
        if (had) {
            serial_puts(CUR_TAG "cursor.image cleared by PID ");
            cur_dec(proc->pid);
            serial_puts("; the kernel arrow is the cursor\n");
        }
        return 0;
    }

    uint32_t w, h, hot_x, hot_y;
    if (cursor_image_args(size, hot, &w, &h, &hot_x, &hot_y) != 0) {
        return cur_refuse(proc, "size or hot spot out of range (-EINVAL)", -EINVAL);
    }
    if (syscall_validate_ptr((const void *)upixels, (size_t)w * h * 4u, 0) != 0) {
        return cur_refuse(proc, "pixels not readable (-EFAULT)", -EFAULT);
    }

    /* Starts the scanout if this comes before the first frame */
    uint32_t pitch = 0;
    (void)virtio_gpu_display_target(&pitch);
    nx_cursor_hw_sync();
    if (!virtio_gpu_display_active() || g_hw_unavailable) {
        return cur_refuse(proc, "no hardware cursor (-ENODEV)", -ENODEV);
    }

    if (cursor_hw_image_from_premul(g_img, (const uint32_t *)upixels, w, h) != 0) {
        return cur_refuse(proc, "picture conversion (-EINVAL)", -EINVAL);
    }
    int rc = virtio_gpu_cursor_define(g_img, hot_x, hot_y, g_cursor_x, g_cursor_y, g_cursor_visible);
    if (rc != VIRTIO_OK) {
        nx_cursor_hw_sync();
        if (virtio_gpu_display_active()) {
            g_hw_unavailable = 1;   /* out of memory: not retried (logged by the driver) */
            return cur_refuse(proc, "no memory for the hardware cursor (-ENODEV)", -ENODEV);
        }
        return cur_refuse(proc, "device failed, display fell back (-EIO)", -EIO);
    }
    g_hw = HW_CUSTOM;
    g_custom_lost = 0;
    g_custom_pid = proc->pid;
    /* The desktop sends a picture on every shape change: log the first few
     * of a boot, not every one. */
    static uint32_t logged;
    if (logged >= CUR_LOG_PICTURES) return 0;
    logged++;
    serial_puts(CUR_TAG "cursor.image ");
    cur_dec(w);
    serial_puts("x");
    cur_dec(h);
    serial_puts(" hot ");
    cur_dec(hot_x);
    serial_puts(",");
    cur_dec(hot_y);
    serial_puts(" from PID ");
    cur_dec(proc->pid);
    serial_puts(logged == CUR_LOG_PICTURES ? ": hardware cursor (later pictures are not logged)\n"
                                           : ": hardware cursor\n");
    return 0;
}
