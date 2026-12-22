/*
 * NeolyxOS framebuffer and cursor syscalls
 *
 *   120 fb.map, 121 fb.info, 122 fb.flip, 128 cursor.set (and the kernel's
 *   fallback cursor), 148 fb.flip_rects (ABI 1.2)
 *
 * fb.flip_rects copies only the given rectangles of the caller's linear back
 * buffer (width * 4 bytes per row, height rows, the layout fb.flip takes) to
 * the hardware framebuffer, converting to the hardware pitch. Unlike fb.flip
 * it never draws the kernel's fallback cursor: the window server draws its
 * own.
 *
 * While the virtio-gpu display is active (NXGPU G3.2) the rectangles go to
 * its backing store instead and their bounding box is flushed to the host;
 * if that fails the driver copies the last frame to the GOP framebuffer and
 * turns itself off, so the screen stays correct.
 *
 * Only system processes (the desktop / window server) may call these, except
 * fb.info, which gives any other process the screen size but no address. The
 * framebuffer is mapped for the kernel only: the copies here are the one way
 * to the screen. The check, its log and its audit entry are in this file
 * (nx_display_require_system) and serve input.* and nxgame.* too.
 * Specs: docs/desktop/proposals/nxserver-window-protocol.md (approved
 * 2026-11-01), docs/desktop/proposals/display-security-and-protocol-1.1.md
 * Part A (approved 2026-12-22).
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "core/nx_fb.h"
#include "core/nx_abi.h"
#include "core/nx_display.h"
#include "core/process.h"
#include "core/syscall.h"
#include "drivers/virtio_gpu.h"

extern void serial_puts(const char *s);
extern void serial_putc(char c);
extern uint64_t pit_get_ticks(void);        /* milliseconds */
extern int paging_user_accessible(uint64_t virt, uint64_t size);

extern uint64_t g_framebuffer_addr;
extern uint32_t g_framebuffer_width;
extern uint32_t g_framebuffer_height;
extern uint32_t g_framebuffer_pitch;

static void fb_dec(uint64_t v) {
    char buf[21];
    int i = 20;
    buf[i] = '\0';
    if (v == 0) { serial_putc('0'); return; }
    while (v > 0 && i > 0) { buf[--i] = (char)('0' + (v % 10)); v /= 10; }
    serial_puts(&buf[i]);
}

/* Clear a structure before it is filled and copied to user space, so no
 * byte of it (padding included) carries old kernel stack */
static void fb_zero(void *p, size_t n) {
    volatile uint8_t *b = (volatile uint8_t *)p;
    while (n--) *b++ = 0;
}

static void fb_hex64(uint64_t v) {
    static const char digits[] = "0123456789ABCDEF";
    serial_puts("0x");
    for (int i = 60; i >= 0; i -= 4) serial_putc(digits[(v >> i) & 0xF]);
}

/* ============ Who may touch the screen, the cursor and input ============ */

static int g_display_secure = 0;

/* A process name comes from a file name: print it without control characters,
 * so it cannot forge log lines */
static void fb_put_name(const char *name) {
    for (int i = 0; i < PROCESS_NAME_MAX && name[i]; i++) {
        serial_putc((name[i] >= 0x20 && name[i] < 0x7F) ? name[i] : '?');
    }
}

int nx_display_require_system(uint32_t num) {
    static nx_deny_log_t s_log;
    static uint8_t s_audited[(NX_SYSCALL_MAX + 7) / 8];

    process_t *proc = process_current();
    if (proc && (proc->flags & PROC_FLAG_SYSTEM)) return 0;

    if (num < NX_SYSCALL_MAX && !(s_audited[num / 8] & (1u << (num % 8)))) {
        s_audited[num / 8] |= (uint8_t)(1u << (num % 8));
        nx_audit_log(proc ? (int)proc->pid : 0, num, NX_AUDIT_BLOCKED);
    }

    uint64_t skipped;
    if (nx_deny_log_step(&s_log, pit_get_ticks(), &skipped)) {
        serial_puts("[DISPLAY] denied ");
        serial_puts(nx_syscall_name((int)num));
        serial_puts(" to pid ");
        fb_dec(proc ? proc->pid : 0);
        serial_puts(" (");
        fb_put_name(proc ? proc->name : "none");
        serial_puts("): not a system process");
        if (skipped) {
            serial_puts("; ");
            fb_dec(skipped);
            serial_puts(" more refused since the last line");
        }
        serial_puts("\n");
    }
    return -EPERM;
}

void nx_display_check_mapping(void) {
    uint64_t size = (uint64_t)g_framebuffer_pitch * g_framebuffer_height;
    g_display_secure = 0;
    if (!g_framebuffer_addr || size == 0) {
        serial_puts("[DISPLAY] No framebuffer to check\n");
        return;
    }
    if (paging_user_accessible(g_framebuffer_addr, size)) {
        serial_puts("[DISPLAY] ERROR: user mode can reach the framebuffer; "
                    "NX_ABI_FLAG_DISPLAY_SECURE is not set\n");
        return;
    }
    g_display_secure = 1;
    serial_puts("[DISPLAY] Framebuffer is mapped supervisor-only; screen, cursor "
                "and global input are for system processes only\n");
}

int nx_display_secure(void) {
    return g_display_secure;
}

/* ============ fb.flip_rects ============ */

/* Copy rows [y0, y1) of columns [x0, x1) from the linear source to @dst
 * (a screen of the framebuffer's size with row pitch @dst_pitch) */
static void fb_copy_rect(uint8_t *dst, uint64_t dst_pitch, const uint8_t *src,
                         uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
    const uint64_t src_stride = (uint64_t)g_framebuffer_width * 4ULL;
    const uint32_t words = x1 - x0;

    for (uint32_t y = y0; y < y1; y++) {
        const uint32_t *s = (const uint32_t *)(src + (uint64_t)y * src_stride + (uint64_t)x0 * 4ULL);
        volatile uint32_t *d = (volatile uint32_t *)(dst + (uint64_t)y * dst_pitch + (uint64_t)x0 * 4ULL);
        for (uint32_t i = 0; i < words; i++) d[i] = s[i];
    }
}

/* int sys_fb_flip_rects(const void *src, const nx_fb_rect_t *rects, uint32_t count) */
int64_t sys_fb_flip_rects_impl(uint64_t src, uint64_t urects, uint64_t count,
                               uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;

    /* Privilege first, so an app learns nothing from argument checks */
    if (nx_display_require_system(SYS_FB_FLIP_RECTS) != 0) return -EPERM;

    if (!g_framebuffer_addr || g_framebuffer_width == 0 || g_framebuffer_height == 0 ||
        g_framebuffer_pitch < g_framebuffer_width * 4U) {
        return -ENODEV;
    }

    if (count == 0 || count > NX_FB_RECTS_MAX) return -EINVAL;

    nx_fb_rect_t rects[NX_FB_RECTS_MAX];
    if (syscall_copy_from_user(rects, (const void *)urects, count * sizeof(nx_fb_rect_t)) != 0) {
        return -EFAULT;
    }

    /* The whole back buffer must be the caller's readable memory, exactly as
     * for fb.flip (64-bit size, cannot wrap) */
    uint64_t src_size = (uint64_t)g_framebuffer_width * 4ULL * (uint64_t)g_framebuffer_height;
    if (!src || syscall_validate_ptr((const void *)src, (size_t)src_size, 0) != 0) {
        return -EFAULT;
    }

    uint8_t *gop = (uint8_t *)g_framebuffer_addr;
    uint32_t vpitch = 0;
    uint8_t *vt = virtio_gpu_display_target(&vpitch);
    virtio_gpu_bbox_t damage;
    virtio_gpu_bbox_reset(&damage);

    for (uint64_t i = 0; i < count; i++) {
        uint32_t x0, y0, x1, y1;
        if (!nx_fb_clip_rect(&rects[i], g_framebuffer_width, g_framebuffer_height,
                             &x0, &y0, &x1, &y1)) {
            continue;   /* empty or fully off screen */
        }
        if (vt) {
            fb_copy_rect(vt, vpitch, (const uint8_t *)src, x0, y0, x1, y1);
            virtio_gpu_bbox_add(&damage, x0, y0, x1, y1);
        } else {
            fb_copy_rect(gop, g_framebuffer_pitch, (const uint8_t *)src, x0, y0, x1, y1);
        }
    }

    if (vt) {
        /* On failure the driver has repainted the GOP framebuffer from this
         * frame and switched itself off (logged); nothing more to do */
        (void)virtio_gpu_display_flush(&damage);
    }
    return 0;
}

/* ============ KERNEL CURSOR COMPOSITOR ============ */
/* Cursor is drawn by kernel AFTER fb_flip - never overwritten by userspace */
/* This mirrors macOS/Windows hardware cursor isolation */

static volatile int32_t g_cursor_x = 100;
static volatile int32_t g_cursor_y = 100;
static volatile int g_cursor_visible = 1;

/* High-contrast cursor bitmap (21x17) - white fill, black outline */
static const uint8_t kernel_cursor_data[21][17] = {
    {1,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
    {1,2,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
    {1,2,2,1,0,0,0,0,0,0,0,0,0,0,0,0,0},
    {1,2,3,2,1,0,0,0,0,0,0,0,0,0,0,0,0},
    {1,2,3,3,2,1,0,0,0,0,0,0,0,0,0,0,0},
    {1,2,3,3,3,2,1,0,0,0,0,0,0,0,0,0,0},
    {1,2,3,3,3,3,2,1,0,0,0,0,0,0,0,0,0},
    {1,2,3,3,3,3,3,2,1,0,0,0,0,0,0,0,0},
    {1,2,3,3,3,3,3,3,2,1,0,0,0,0,0,0,0},
    {1,2,3,3,3,3,3,3,3,2,1,0,0,0,0,0,0},
    {1,2,3,3,3,3,3,3,3,3,2,1,0,0,0,0,0},
    {1,2,3,3,3,3,3,3,3,3,3,2,1,0,0,0,0},
    {1,2,3,3,3,3,3,2,2,2,2,2,1,0,0,0,0},
    {1,2,3,3,3,2,3,3,2,1,0,0,0,0,0,0,0},
    {1,2,3,3,2,1,2,3,3,2,1,0,0,0,0,0,0},
    {1,2,3,2,1,0,1,2,3,3,2,1,0,0,0,0,0},
    {1,2,2,1,0,0,0,1,2,3,3,2,1,0,0,0,0},
    {1,2,1,0,0,0,0,1,2,3,3,2,1,0,0,0,0},
    {1,1,0,0,0,0,0,0,1,2,3,2,1,0,0,0,0},
    {0,0,0,0,0,0,0,0,1,2,2,1,0,0,0,0,0},
    {0,0,0,0,0,0,0,0,0,1,1,0,0,0,0,0,0},
};

/* Draw the fallback cursor into a screen of the framebuffer's size at
 * @base with row pitch @pitch (the GOP framebuffer or the virtio backing) */
static void kernel_draw_cursor_on(uint8_t *base, uint32_t pitch) {
    if (!g_cursor_visible || !base) return;
    /* NOTE: Debug prints removed - hot path (every frame) */

    uint32_t *fb = (uint32_t *)base;
    uint32_t pitch_px = pitch / 4;

    for (int row = 0; row < 21; row++) {
        int py = g_cursor_y + row;
        if (py < 0 || py >= (int32_t)g_framebuffer_height) continue;

        for (int col = 0; col < 17; col++) {
            int px = g_cursor_x + col;
            if (px < 0 || px >= (int32_t)g_framebuffer_width) continue;

            uint8_t pix = kernel_cursor_data[row][col];
            uint32_t color = 0;
            switch (pix) {
                case 1:
                case 2: color = 0xFF000000; break;  /* BLACK outline */
                case 3: color = 0xFFFFFFFF; break;  /* WHITE fill */
                default: continue;
            }
            fb[py * pitch_px + px] = color;
        }
    }
}

/* Syscall: Set cursor position from userspace (system processes only) */
int64_t sys_cursor_set_impl(uint64_t x, uint64_t y, uint64_t visible, uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    if (nx_display_require_system(SYS_CURSOR_SET) != 0) return -EPERM;
    g_cursor_x = (int32_t)x;
    g_cursor_y = (int32_t)y;
    g_cursor_visible = (int)visible;
    return 0;
}
/* ============ END KERNEL CURSOR COMPOSITOR ============ */

/* Copy the screen's description to the caller. @show_addr: include the
 * framebuffer's address (system processes only). */
static int64_t fb_info_to_user(uint64_t info_ptr, int show_addr) {
    if (syscall_validate_ptr((void *)info_ptr, sizeof(fb_info_t), 1) != 0) {
        return -EFAULT;
    }

    fb_info_t info;
    fb_zero(&info, sizeof(info));   /* 4 bytes of padding before size */
    info.base_addr = show_addr ? g_framebuffer_addr : 0;
    info.width = g_framebuffer_width;
    info.height = g_framebuffer_height;
    info.pitch = g_framebuffer_pitch;
    info.bpp = 32;
    info.format = 0;  /* BGRA */
    info.size = (uint64_t)g_framebuffer_pitch * g_framebuffer_height;

    if (syscall_copy_to_user((void *)info_ptr, &info, sizeof(fb_info_t)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/* int sys_fb_info(fb_info_t *info): open to every process, because apps show
 * the resolution; only a system process sees base_addr */
int64_t sys_fb_info_impl(uint64_t info_ptr, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    const process_t *proc = process_current();
    return fb_info_to_user(info_ptr, proc && (proc->flags & PROC_FLAG_SYSTEM));
}

/*
 * int sys_fb_map(fb_info_t *info or NULL), system processes only
 *
 * Fills @info when given and returns 1. It maps nothing and returns no
 * address (owner decision 2026-12-22): user mode cannot reach the
 * framebuffer. 1 keeps old callers that test for NULL working.
 */
int64_t sys_fb_map_impl(uint64_t info_ptr, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    if (nx_display_require_system(SYS_FB_MAP) != 0) return -EPERM;

    if (!g_framebuffer_addr) return -ENODEV;

    /*
     * NXGPU G3.2 (owner decision 2026-11-30): while the virtio-gpu display is
     * active the screen is a host resource reached only through fb.flip /
     * fb.flip_rects. Refuse, the same way a future hardware GPU driver will.
     */
    if (virtio_gpu_display_active()) {
        static uint32_t s_map_refusals = 0;
        if (s_map_refusals < 4) {
            s_map_refusals++;
            serial_puts("[SYSCALL] fb_map: refused (-ENODEV), virtio-gpu display has no mappable scanout\n");
        }
        return -ENODEV;
    }

    if (info_ptr) {
        int64_t rc = fb_info_to_user(info_ptr, 1);
        if (rc != 0) return rc;
    }
    return 1;
}

int64_t sys_fb_flip_impl(uint64_t src_ptr, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    if (nx_display_require_system(SYS_FB_FLIP) != 0) return -EPERM;

    /* The back buffer is linear (width * 4 bytes per row) and must be the
     * caller's own readable memory */
    if (src_ptr && syscall_validate_ptr((const void *)src_ptr,
                                        (uint64_t)g_framebuffer_width * 4 * g_framebuffer_height,
                                        0) != 0) {
        return -EFAULT;
    }

    /*
     * NXGPU G3.2: while the virtio-gpu display is active the frame goes to
     * its backing store (pitch width * 4, the back buffer's own layout), the
     * cursor is drawn there and the changed area (the whole screen, or only
     * the cursor box when no frame is passed) is flushed. If the flush fails
     * the driver copies this frame, cursor included, to the GOP framebuffer
     * and switches itself off, so there is nothing left to do here.
     */
    uint32_t vpitch = 0;
    uint8_t *vt = virtio_gpu_display_target(&vpitch);
    if (vt && g_framebuffer_width && g_framebuffer_height) {
        virtio_gpu_bbox_t damage;
        virtio_gpu_bbox_reset(&damage);
        if (src_ptr) {
            uint64_t *s64 = (uint64_t *)src_ptr;
            uint64_t *d64 = (uint64_t *)vt;
            uint64_t bytes = (uint64_t)vpitch * g_framebuffer_height;
            uint64_t count = bytes / 8;
            __asm__ volatile("rep movsq" : "+S"(s64), "+D"(d64), "+c"(count) : : "memory");
            if (bytes & 4) {    /* odd pixel count: one 32-bit word left */
                ((uint32_t *)vt)[bytes / 4 - 1] = ((const uint32_t *)src_ptr)[bytes / 4 - 1];
            }
            virtio_gpu_bbox_add(&damage, 0, 0, g_framebuffer_width, g_framebuffer_height);
        } else if (g_cursor_visible) {
            /* No frame: only the cursor area changed (clipped to the screen) */
            int64_t x0 = g_cursor_x, y0 = g_cursor_y, x1 = x0 + 17, y1 = y0 + 21;
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x1 > (int64_t)g_framebuffer_width) x1 = g_framebuffer_width;
            if (y1 > (int64_t)g_framebuffer_height) y1 = g_framebuffer_height;
            if (x0 < x1 && y0 < y1) {
                virtio_gpu_bbox_add(&damage, (uint32_t)x0, (uint32_t)y0, (uint32_t)x1, (uint32_t)y1);
            }
        }
        kernel_draw_cursor_on(vt, vpitch);
        (void)virtio_gpu_display_flush(&damage);
        return 0;
    }

    /* If userspace provides a back buffer, copy it to front buffer */
    if (src_ptr && g_framebuffer_addr) {
        /*
         * CRITICAL: Userspace backbuffer is linear (width*4 stride).
         * Hardware framebuffer may have padding (pitch > width*4).
         * Must do row-by-row copy to handle pitch mismatch.
         */
        uint32_t src_stride = g_framebuffer_width * 4;  /* Linear backbuffer stride */
        uint32_t dst_stride = g_framebuffer_pitch;       /* Hardware framebuffer stride */

        /*
         * Both copy paths below read width*4*height bytes from the user
         * back buffer. Validate the whole source range for read access
         * before touching it (computed in 64 bits so it cannot wrap).
         */
        uint64_t src_size = (uint64_t)g_framebuffer_width * 4ULL *
                            (uint64_t)g_framebuffer_height;
        if (syscall_validate_ptr((const void *)src_ptr, (size_t)src_size, 0) != 0) {
            /* Rate-limited: a misbehaving client may call this every frame */
            static uint32_t s_flip_rejects = 0;
            if (s_flip_rejects < 8) {
                s_flip_rejects++;
                serial_puts("[SYSCALL] fb_flip: rejected invalid back buffer ");
                fb_hex64(src_ptr);
                serial_puts(" size ");
                fb_hex64(src_size);
                serial_puts("\n");
            }
            return -EFAULT;
        }

        if (src_stride == dst_stride) {
            /* Fast path: strides match, do single memcpy */
            uint64_t fb_size = (uint64_t)dst_stride * g_framebuffer_height;
            uint64_t *src = (uint64_t *)src_ptr;
            uint64_t *dst = (uint64_t *)g_framebuffer_addr;
            uint64_t count = fb_size / 8;

            __asm__ volatile(
                "rep movsq"
                : "+S"(src), "+D"(dst), "+c"(count)
                :
                : "memory"
            );
        } else {
            /* Slow path: row-by-row copy with stride conversion */
            uint8_t *src = (uint8_t *)src_ptr;
            uint8_t *dst = (uint8_t *)g_framebuffer_addr;
            uint32_t row_bytes = g_framebuffer_width * 4;  /* Bytes to copy per row */

            for (uint32_t y = 0; y < g_framebuffer_height; y++) {
                /* Copy one row */
                uint64_t *s64 = (uint64_t *)(src + y * src_stride);
                uint64_t *d64 = (uint64_t *)(dst + y * dst_stride);
                uint32_t count64 = row_bytes / 8;

                for (uint32_t i = 0; i < count64; i++) {
                    d64[i] = s64[i];
                }
                if (row_bytes & 4) {    /* odd width: last pixel of the row */
                    ((uint32_t *)d64)[row_bytes / 4 - 1] = ((const uint32_t *)s64)[row_bytes / 4 - 1];
                }
            }
        }
    }

    /* ========== KERNEL CURSOR COMPOSITOR ========== */
    kernel_draw_cursor_on((uint8_t *)g_framebuffer_addr, g_framebuffer_pitch);
    /* ============================================== */

    return 0;
}
