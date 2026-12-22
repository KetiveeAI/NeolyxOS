/*
 * Host unit test for the kernel cursor (NXGPU G3.3, spec:
 * docs/desktop/proposals/virtio-gpu-display.md, "G3.3 amendment"):
 *
 *   - core/cursor_image.h: the hardware arrow picture is the software arrow,
 *     pixel for pixel (composited over a background the way a cursor plane
 *     does, it gives exactly what the software draw gives); premultiplied to
 *     straight alpha; cursor.image's packed arguments.
 *   - kernel/src/core/nx_cursor.c against a fake virtio-gpu driver:
 *     privilege, argument checks, the arrow and custom pictures, fallback
 *     (cursor.set's NX_CURSOR_SOFTWARE), no retry after a memory failure.
 *
 * Build and run from the repository root:
 *   gcc -std=c11 -O1 -Wall -Wextra -Ikernel/include -o /tmp/cursor_image_test \
 *       tests/host/cursor_image_test.c kernel/src/core/nx_cursor.c
 *   /tmp/cursor_image_test
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "core/cursor_image.h"
#include "core/nx_cursor.h"
#include "core/nx_display.h"
#include "core/nx_fb.h"
#include "core/process.h"
#include "core/syscall.h"
#include "drivers/virtio_gpu.h"

static int g_fail = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { g_fail++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

int64_t sys_cursor_set_impl(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
int64_t sys_cursor_image_impl(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

/* ============ Kernel stubs ============ */

uint32_t g_framebuffer_width = 320;
uint32_t g_framebuffer_height = 200;

void serial_puts(const char *s) { (void)s; }
void serial_putc(char c) { (void)c; }

static process_t g_proc;
static int g_no_proc;
process_t *process_current(void) { return g_no_proc ? 0 : &g_proc; }

/* The rule of core/nx_fb.c, without its log and audit entry */
int nx_display_require_system(uint32_t num) {
    (void)num;
    process_t *proc = process_current();
    return (proc && (proc->flags & PROC_FLAG_SYSTEM)) ? 0 : -EPERM;
}

static const void *g_bad_ptr;      /* syscall_validate_ptr refuses this one */
int syscall_validate_ptr(const void *ptr, size_t size, int write) {
    (void)size; (void)write;
    return (ptr == 0 || ptr == g_bad_ptr) ? -1 : 0;
}

/* ============ Fake virtio-gpu driver ============ */

/* Transport codes (drivers/virtio_pci.h, which needs the kernel's PCI layer) */
#define VIRTIO_E_TIMEOUT    -20
#define VIRTIO_E_NOMEM      -21

static struct {
    int ready;              /* display_target would start the display */
    int active;
    int defined;
    int shown;
    int fail_define;        /* next define: 1 = device fault (fall back), 2 = no memory */
    int fail_move;          /* next move: device fault (fall back) */
    int defines, moves, targets;
    uint32_t img[CURSOR_HW_PIXELS];
    uint32_t hot_x, hot_y;
    int32_t x, y;
} fk;

static void fk_reset(void) { memset(&fk, 0, sizeof(fk)); }

int virtio_gpu_display_active(void) { return fk.active; }
int virtio_gpu_cursor_active(void) { return fk.active && fk.defined; }

uint8_t *virtio_gpu_display_target(uint32_t *pitch_out) {
    static uint8_t backing[4];
    fk.targets++;
    if (fk.ready && !fk.active) fk.active = 1;
    if (!fk.active || !pitch_out) return 0;
    *pitch_out = g_framebuffer_width * 4u;
    return backing;
}

static void fk_fall_back(void) { fk.active = 0; fk.defined = 0; fk.ready = 0; }

int virtio_gpu_cursor_define(const uint32_t *img, uint32_t hot_x, uint32_t hot_y,
                             int32_t x, int32_t y, int visible) {
    fk.defines++;
    if (!fk.active || !img) return VIRTIO_E_INVAL;
    if (fk.fail_define == 1) { fk.fail_define = 0; fk_fall_back(); return VIRTIO_E_TIMEOUT; }
    if (fk.fail_define == 2) { fk.fail_define = 0; return VIRTIO_E_NOMEM; }
    memcpy(fk.img, img, sizeof(fk.img));
    fk.hot_x = hot_x; fk.hot_y = hot_y; fk.x = x; fk.y = y;
    fk.shown = visible;
    fk.defined = 1;
    return VIRTIO_OK;
}

int virtio_gpu_cursor_move(int32_t x, int32_t y, int visible) {
    fk.moves++;
    if (!fk.active || !fk.defined) return VIRTIO_E_INVAL;
    if (fk.fail_move) { fk.fail_move = 0; fk_fall_back(); return VIRTIO_E_TIMEOUT; }
    fk.x = x; fk.y = y; fk.shown = visible;
    return VIRTIO_OK;
}

/* ============ cursor_image.h ============ */

static void test_arrow_matches_software(void) {
    static uint32_t hw[CURSOR_HW_PIXELS];
    cursor_arrow_hw_image(hw);
    int opaque = 0, clear_ok = 1, colour_ok = 1;
    for (uint32_t y = 0; y < CURSOR_HW_DIM; y++) {
        for (uint32_t x = 0; x < CURSOR_HW_DIM; x++) {
            uint32_t p = hw[y * CURSOR_HW_DIM + x];
            int inside = y < CURSOR_ARROW_H && x < CURSOR_ARROW_W && cursor_arrow_bits[y][x] != 0;
            if (!inside) { if (p != 0) clear_ok = 0; continue; }
            opaque++;
            uint32_t want = cursor_arrow_bits[y][x] == 3 ? 0xFFFFFFFFu : 0xFF000000u;
            if (p != want) colour_ok = 0;
        }
    }
    CHECK(clear_ok);
    CHECK(colour_ok);
    CHECK(opaque == 167);   /* arrow pixels in the 21 x 17 table (counted independently) */
    CHECK(hw[0] == 0xFF000000u);                    /* the tip, the hot spot */
    CHECK(hw[3 * CURSOR_HW_DIM + 2] == 0xFFFFFFFFu);

    /* A cursor plane composites the straight-alpha picture over the frame;
     * the software path overwrites the arrow's pixels. Same result, on a
     * background where every pixel differs, at the screen origin. */
    static uint32_t plane[CURSOR_HW_PIXELS], soft[CURSOR_HW_PIXELS];
    for (uint32_t i = 0; i < CURSOR_HW_PIXELS; i++) plane[i] = soft[i] = 0xFF000000u | (i * 2654435761u >> 8);
    for (uint32_t i = 0; i < CURSOR_HW_PIXELS; i++) {
        uint32_t a = hw[i] >> 24;
        if (a == 255) plane[i] = hw[i];
        else if (a != 0) plane[i] = 0;     /* the arrow has no partial alpha */
    }
    g_framebuffer_width = CURSOR_HW_DIM;
    g_framebuffer_height = CURSOR_HW_DIM;
    fk_reset();
    g_proc.flags = PROC_FLAG_SYSTEM;
    (void)sys_cursor_set_impl(0, 0, 1, 0, 0);       /* display inactive: software arrow */
    nx_cursor_draw_software((uint8_t *)soft, CURSOR_HW_DIM * 4u);
    CHECK(memcmp(plane, soft, sizeof(plane)) == 0);
    g_framebuffer_width = 320;
    g_framebuffer_height = 200;
}

static void test_unpremultiply(void) {
    CHECK(cursor_unpremultiply(0x00000000u) == 0);
    CHECK(cursor_unpremultiply(0x00FFFFFFu) == 0);             /* alpha 0 drops colour */
    CHECK(cursor_unpremultiply(0xFF123456u) == 0xFF123456u);   /* opaque unchanged */
    CHECK(cursor_unpremultiply(0x80404040u) == 0x80808080u);   /* 64 / 128 -> 128 */
    CHECK(cursor_unpremultiply(0x01010101u) == 0x01FFFFFFu);
    CHECK(cursor_unpremultiply(0x10FF0000u) == 0x10FF0000u);   /* channel > alpha: clamped */
    CHECK(cursor_unpremultiply(0x78000000u) == 0x78000000u);   /* shadow: black stays black */
    /* Round trip: premultiplying the result gives back the input within 1 */
    int worst = 0;
    for (uint32_t a = 1; a < 255; a++) {
        for (uint32_t c = 0; c <= a; c++) {
            uint32_t s = cursor_unpremultiply((a << 24) | c);
            uint32_t back = ((s & 0xFFu) * a + 127u) / 255u;
            int d = (int)back - (int)c;
            if (d < 0) d = -d;
            if (d > worst) worst = d;
            if ((s >> 24) != a) worst = 99;
        }
    }
    CHECK(worst <= 1);
}

static void test_from_premul(void) {
    static uint32_t out[CURSOR_HW_PIXELS];
    const uint32_t src[6] = { 0xFF0000FFu, 0x80404040u, 0, 0xFFFFFFFFu, 0x40202020u, 0x00FFFFFFu };
    for (uint32_t i = 0; i < CURSOR_HW_PIXELS; i++) out[i] = 0xDEADBEEFu;
    CHECK(cursor_hw_image_from_premul(out, src, 3, 2) == 0);
    CHECK(out[0] == 0xFF0000FFu);
    CHECK(out[1] == 0x80808080u);
    CHECK(out[2] == 0);
    CHECK(out[3] == 0);                         /* padding right of row 0 */
    CHECK(out[CURSOR_HW_DIM + 0] == 0xFFFFFFFFu);
    CHECK(out[CURSOR_HW_DIM + 1] == 0x40808080u);
    CHECK(out[CURSOR_HW_DIM + 2] == 0);
    CHECK(out[2 * CURSOR_HW_DIM] == 0);         /* padding below */
    CHECK(out[CURSOR_HW_PIXELS - 1] == 0);

    for (uint32_t i = 0; i < CURSOR_HW_PIXELS; i++) out[i] = 0xDEADBEEFu;
    CHECK(cursor_hw_image_from_premul(out, src, 0, 2) == -1);
    CHECK(cursor_hw_image_from_premul(out, src, 3, 0) == -1);
    CHECK(cursor_hw_image_from_premul(out, src, 65, 1) == -1);
    CHECK(cursor_hw_image_from_premul(out, src, 1, 65) == -1);
    CHECK(cursor_hw_image_from_premul(out, 0, 3, 2) == -1);
    CHECK(cursor_hw_image_from_premul(0, src, 3, 2) == -1);
    CHECK(out[0] == 0xDEADBEEFu);               /* untouched on error */

    static uint32_t full[CURSOR_HW_PIXELS];
    for (uint32_t i = 0; i < CURSOR_HW_PIXELS; i++) full[i] = 0xFF000000u | i;
    CHECK(cursor_hw_image_from_premul(out, full, 64, 64) == 0);
    CHECK(out[CURSOR_HW_PIXELS - 1] == (0xFF000000u | (CURSOR_HW_PIXELS - 1)));
}

static void test_args(void) {
    uint32_t w = 0, h = 0, hx = 0, hy = 0;
    CHECK(cursor_image_args(NX_CURSOR_SIZE(32, 32), NX_CURSOR_HOT(4, 3), &w, &h, &hx, &hy) == 0);
    CHECK(w == 32 && h == 32 && hx == 4 && hy == 3);
    CHECK(cursor_image_args(NX_CURSOR_SIZE(1, 1), NX_CURSOR_HOT(0, 0), &w, &h, &hx, &hy) == 0);
    CHECK(cursor_image_args(NX_CURSOR_SIZE(64, 64), NX_CURSOR_HOT(63, 63), &w, &h, &hx, &hy) == 0);
    CHECK(cursor_image_args(NX_CURSOR_SIZE(0, 8), 0, &w, &h, &hx, &hy) == -1);
    CHECK(cursor_image_args(NX_CURSOR_SIZE(8, 0), 0, &w, &h, &hx, &hy) == -1);
    CHECK(cursor_image_args(NX_CURSOR_SIZE(65, 8), 0, &w, &h, &hx, &hy) == -1);
    CHECK(cursor_image_args(NX_CURSOR_SIZE(8, 65), 0, &w, &h, &hx, &hy) == -1);
    CHECK(cursor_image_args(NX_CURSOR_SIZE(8, 8), NX_CURSOR_HOT(8, 0), &w, &h, &hx, &hy) == -1);
    CHECK(cursor_image_args(NX_CURSOR_SIZE(8, 8), NX_CURSOR_HOT(0, 8), &w, &h, &hx, &hy) == -1);
    CHECK(cursor_image_args(NX_CURSOR_SIZE(8, 8) | (1ull << 32), 0, &w, &h, &hx, &hy) == -1);
    CHECK(cursor_image_args(NX_CURSOR_SIZE(8, 8), 1ull << 40, &w, &h, &hx, &hy) == -1);
    CHECK(cursor_image_args(0xFFFFFFFFull, 0, &w, &h, &hx, &hy) == -1);
    CHECK(cursor_image_args(NX_CURSOR_SIZE(8, 8), 0, 0, &h, &hx, &hy) == -1);
}

/* ============ nx_cursor.c against the fake driver ============ */

/* nx_cursor.c keeps static state; each scenario ends by returning it to a
 * known point: display off, no custom picture, nothing marked lost. */
static void settle(void) {
    g_proc.flags = PROC_FLAG_SYSTEM;
    g_proc.pid = 1;
    g_no_proc = 0;
    (void)sys_cursor_image_impl(0, 0, 0, 0, 0);     /* clears "lost" */
    fk_reset();
    (void)sys_cursor_set_impl(100, 100, 1, 0, 0);   /* sync: back to software */
}

static uint32_t g_pic[32 * 32];

static void test_inactive(void) {
    settle();
    CHECK(sys_cursor_set_impl(10, 20, 1, 0, 0) == 0);
    CHECK(fk.defines == 0 && fk.moves == 0);
    CHECK(!nx_cursor_hw_active());
    uint32_t x0, y0, x1, y1;
    CHECK(nx_cursor_software_box(&x0, &y0, &x1, &y1) == 1);
    CHECK(x0 == 10 && y0 == 20 && x1 == 10 + CURSOR_ARROW_W && y1 == 20 + CURSOR_ARROW_H);
    CHECK(sys_cursor_set_impl(310, 195, 1, 0, 0) == 0);  /* clipped at the screen edge */
    CHECK(nx_cursor_software_box(&x0, &y0, &x1, &y1) == 1 && x1 == 320 && y1 == 200);
    CHECK(sys_cursor_set_impl((uint64_t)-30, (uint64_t)-30, 1, 0, 0) == 0);
    CHECK(nx_cursor_software_box(&x0, &y0, &x1, &y1) == 0);     /* fully off screen */
    CHECK(sys_cursor_set_impl(10, 20, 0, 0, 0) == 0);
    CHECK(nx_cursor_software_box(&x0, &y0, &x1, &y1) == 0);     /* hidden */
    CHECK(nx_cursor_software_box(0, &y0, &x1, &y1) == 0);
    /* No display, no device: cursor.image says "no hardware cursor" */
    CHECK(sys_cursor_image_impl((uint64_t)(uintptr_t)g_pic, NX_CURSOR_SIZE(32, 32),
                                NX_CURSOR_HOT(4, 3), 0, 0) == -ENODEV);
    CHECK(fk.defines == 0);
}

static void test_privilege(void) {
    settle();
    fk.ready = 1;
    g_proc.flags = 0;
    int before = fk.targets;
    CHECK(sys_cursor_image_impl((uint64_t)(uintptr_t)g_pic, NX_CURSOR_SIZE(32, 32), 0, 0, 0) == -EPERM);
    CHECK(sys_cursor_image_impl(0, 0, 0, 0, 0) == -EPERM);
    CHECK(sys_cursor_image_impl(0, 0xFFFFFFFFFFull, 0, 0, 0) == -EPERM);  /* before argument checks */
    g_no_proc = 1;
    CHECK(sys_cursor_image_impl((uint64_t)(uintptr_t)g_pic, NX_CURSOR_SIZE(32, 32), 0, 0, 0) == -EPERM);
    g_no_proc = 0;
    CHECK(fk.targets == before && fk.defines == 0);      /* nothing reached the driver */

    /* cursor.set too: refused, and the pointer stays where the desktop put it */
    uint32_t x0, y0, x1, y1;
    g_proc.flags = PROC_FLAG_SYSTEM;
    CHECK(sys_cursor_set_impl(20, 30, 1, 0, 0) == 0);
    g_proc.flags = 0;
    CHECK(sys_cursor_set_impl(90, 90, 0, 0, 0) == -EPERM);
    g_no_proc = 1;
    CHECK(sys_cursor_set_impl(90, 90, 0, 0, 0) == -EPERM);
    g_no_proc = 0;
    CHECK(nx_cursor_software_box(&x0, &y0, &x1, &y1) == 1 && x0 == 20 && y0 == 30);
}

static void test_arrow_hw(void) {
    settle();
    fk.active = 1;
    CHECK(sys_cursor_set_impl(50, 60, 1, 0, 0) == 0);
    CHECK(fk.defines == 1 && fk.defined && nx_cursor_hw_active());
    CHECK(fk.hot_x == 0 && fk.hot_y == 0);
    static uint32_t arrow[CURSOR_HW_PIXELS];
    cursor_arrow_hw_image(arrow);
    CHECK(memcmp(fk.img, arrow, sizeof(arrow)) == 0);
    CHECK(fk.x == 50 && fk.y == 60 && fk.shown == 1);
    CHECK(sys_cursor_set_impl(51, 61, 1, 0, 0) == 0);
    CHECK(fk.defines == 1 && fk.x == 51 && fk.y == 61);  /* moved, not redefined */
    /* The software arrow is not drawn and covers nothing */
    static uint32_t screen[320 * 200];
    memset(screen, 0x11, sizeof(screen));
    nx_cursor_draw_software((uint8_t *)screen, 320 * 4);
    CHECK(screen[61 * 320 + 51] == 0x11111111u);
    uint32_t x0, y0, x1, y1;
    CHECK(nx_cursor_software_box(&x0, &y0, &x1, &y1) == 0);
    /* Fallback while the arrow was up: software again, cursor.set still 0 */
    fk.fail_move = 1;
    CHECK(sys_cursor_set_impl(52, 62, 1, 0, 0) == 0);
    CHECK(!nx_cursor_hw_active());
    nx_cursor_draw_software((uint8_t *)screen, 320 * 4);
    CHECK(screen[62 * 320 + 52] == 0xFF000000u);         /* the tip, drawn again */
    CHECK(sys_cursor_set_impl(53, 63, 1, 0, 0) == 0);
}

static void test_custom(void) {
    settle();
    fk.ready = 1;           /* display not started yet: cursor.image starts it */
    for (uint32_t i = 0; i < 32 * 32; i++) g_pic[i] = 0;
    g_pic[0] = 0x80404040u;
    g_pic[3 * 32 + 4] = 0xFFFFFFFFu;
    CHECK(sys_cursor_set_impl(0, 0, 0, 0, 0) == 0);      /* desktop hides the kernel arrow */
    CHECK(fk.defines == 0);

    /* Argument and pointer checks */
    CHECK(sys_cursor_image_impl((uint64_t)(uintptr_t)g_pic, NX_CURSOR_SIZE(65, 32), 0, 0, 0) == -EINVAL);
    CHECK(sys_cursor_image_impl((uint64_t)(uintptr_t)g_pic, NX_CURSOR_SIZE(32, 32),
                                NX_CURSOR_HOT(32, 0), 0, 0) == -EINVAL);
    g_bad_ptr = g_pic;
    CHECK(sys_cursor_image_impl((uint64_t)(uintptr_t)g_pic, NX_CURSOR_SIZE(32, 32), 0, 0, 0) == -EFAULT);
    g_bad_ptr = 0;
    CHECK(fk.defines == 0);

    CHECK(sys_cursor_image_impl((uint64_t)(uintptr_t)g_pic, NX_CURSOR_SIZE(32, 32),
                                NX_CURSOR_HOT(4, 3), 0, 0) == 0);
    CHECK(fk.active && fk.defined && nx_cursor_hw_active());
    CHECK(fk.hot_x == 4 && fk.hot_y == 3);
    CHECK(fk.img[0] == 0x80808080u);                      /* straight alpha */
    CHECK(fk.img[3 * CURSOR_HW_DIM + 4] == 0xFFFFFFFFu);
    CHECK(fk.img[32] == 0 && fk.img[CURSOR_HW_PIXELS - 1] == 0);
    CHECK(fk.shown == 0);                                 /* still hidden */
    CHECK(sys_cursor_set_impl(100, 80, 1, 0, 0) == 0);
    CHECK(fk.shown == 1 && fk.x == 100 && fk.y == 80);
    int defines = fk.defines;
    CHECK(sys_cursor_set_impl(101, 80, 1, 0, 0) == 0);
    CHECK(fk.defines == defines);

    /* Fallback: cursor.set answers NX_CURSOR_SOFTWARE from now on */
    fk.fail_move = 1;
    CHECK(sys_cursor_set_impl(102, 80, 1, 0, 0) == NX_CURSOR_SOFTWARE);
    CHECK(!nx_cursor_hw_active());
    CHECK(sys_cursor_set_impl(0, 0, 0, 0, 0) == NX_CURSOR_SOFTWARE);
    CHECK(sys_cursor_image_impl((uint64_t)(uintptr_t)g_pic, NX_CURSOR_SIZE(32, 32), 0, 0, 0) == -ENODEV);
    CHECK(sys_cursor_set_impl(0, 0, 0, 0, 0) == NX_CURSOR_SOFTWARE);    /* still lost */
    /* Giving the picture up clears it */
    CHECK(sys_cursor_image_impl(0, 0, 0, 0, 0) == 0);
    CHECK(sys_cursor_set_impl(0, 0, 0, 0, 0) == 0);
}

static void test_custom_lost_on_sync(void) {
    /* The display falls back during a frame flush (not a cursor command):
     * the next cursor.set from the picture's owner notices it */
    settle();
    fk.active = 1;
    CHECK(sys_cursor_image_impl((uint64_t)(uintptr_t)g_pic, NX_CURSOR_SIZE(32, 32), 0, 0, 0) == 0);
    fk_fall_back();
    g_proc.pid = 7;                                       /* another process */
    CHECK(sys_cursor_set_impl(5, 5, 1, 0, 0) == 0);       /* is not told */
    CHECK(!nx_cursor_hw_active());
    g_proc.pid = 1;                                       /* the owner */
    CHECK(sys_cursor_set_impl(5, 5, 1, 0, 0) == NX_CURSOR_SOFTWARE);
    g_proc.pid = 7;
    CHECK(sys_cursor_set_impl(6, 6, 1, 0, 0) == 0);
    g_proc.pid = 1;
    CHECK(sys_cursor_set_impl(6, 6, 1, 0, 0) == NX_CURSOR_SOFTWARE);
    /* The device stays dead: a new picture is refused, "lost" stays */
    CHECK(sys_cursor_image_impl((uint64_t)(uintptr_t)g_pic, NX_CURSOR_SIZE(32, 32), 0, 0, 0) == -ENODEV);
    CHECK(sys_cursor_set_impl(6, 6, 1, 0, 0) == NX_CURSOR_SOFTWARE);
}

static void test_back_to_arrow(void) {
    /* cursor.image(NULL) while the display lives: the arrow again */
    settle();
    fk.active = 1;
    CHECK(sys_cursor_image_impl((uint64_t)(uintptr_t)g_pic, NX_CURSOR_SIZE(32, 32),
                                NX_CURSOR_HOT(4, 3), 0, 0) == 0);
    CHECK(sys_cursor_image_impl(0, 0, 0, 0, 0) == 0);
    static uint32_t arrow[CURSOR_HW_PIXELS];
    cursor_arrow_hw_image(arrow);
    CHECK(memcmp(fk.img, arrow, sizeof(arrow)) == 0 && fk.hot_x == 0 && fk.hot_y == 0);
    CHECK(nx_cursor_hw_active());
    CHECK(sys_cursor_set_impl(7, 7, 1, 0, 0) == 0);

    /* The arrow cannot be defined again (device fault): software cursor,
     * cleared, nothing reported lost */
    CHECK(sys_cursor_image_impl((uint64_t)(uintptr_t)g_pic, NX_CURSOR_SIZE(32, 32), 0, 0, 0) == 0);
    fk.fail_define = 1;
    CHECK(sys_cursor_image_impl(0, 0, 0, 0, 0) == 0);
    CHECK(!nx_cursor_hw_active() && !fk.active);
    CHECK(sys_cursor_set_impl(8, 8, 1, 0, 0) == 0);
}

static void test_define_failures(void) {
    /* The device fails while the picture is sent: -EIO, software cursor,
     * and "lost" is not set (the picture was never accepted) */
    settle();
    fk.active = 1;
    CHECK(sys_cursor_set_impl(5, 5, 0, 0, 0) == 0);      /* arrow defined */
    fk.fail_define = 1;
    CHECK(sys_cursor_image_impl((uint64_t)(uintptr_t)g_pic, NX_CURSOR_SIZE(32, 32), 0, 0, 0) == -EIO);
    CHECK(!nx_cursor_hw_active());
    CHECK(sys_cursor_set_impl(5, 5, 0, 0, 0) == 0);

    /* Replacing an accepted picture fails: -EIO, and the old picture counts
     * as lost (its owner draws its own cursor again) */
    settle();
    fk.active = 1;
    CHECK(sys_cursor_image_impl((uint64_t)(uintptr_t)g_pic, NX_CURSOR_SIZE(32, 32), 0, 0, 0) == 0);
    fk.fail_define = 1;
    CHECK(sys_cursor_image_impl((uint64_t)(uintptr_t)g_pic, NX_CURSOR_SIZE(16, 16), 0, 0, 0) == -EIO);
    CHECK(!nx_cursor_hw_active());
    CHECK(sys_cursor_set_impl(5, 5, 1, 0, 0) == NX_CURSOR_SOFTWARE);
}

static void test_no_memory(void) {
    /* Out of memory for the cursor: the display stays, the cursor stays in
     * software, and setup is never retried (nx_cursor.c keeps that state for
     * the rest of the "boot", so this scenario runs last) */
    settle();
    fk.active = 1;
    fk.fail_define = 2;
    CHECK(sys_cursor_set_impl(5, 5, 1, 0, 0) == 0);
    CHECK(fk.active && !nx_cursor_hw_active());
    int defines = fk.defines;
    CHECK(sys_cursor_set_impl(6, 6, 1, 0, 0) == 0);
    CHECK(fk.defines == defines);
    CHECK(sys_cursor_image_impl((uint64_t)(uintptr_t)g_pic, NX_CURSOR_SIZE(32, 32), 0, 0, 0) == -ENODEV);
    CHECK(fk.defines == defines);
}

int main(void) {
    test_arrow_matches_software();
    test_unpremultiply();
    test_from_premul();
    test_args();
    test_inactive();
    test_privilege();
    test_arrow_hw();
    test_custom();
    test_custom_lost_on_sync();
    test_back_to_arrow();
    test_define_failures();
    test_no_memory();
    printf("cursor_image_test: %d checks, %d failed\n", g_checks, g_fail);
    if (g_fail) {
        printf("RESULT: FAIL\n");
        return 1;
    }
    printf("RESULT: PASS\n");
    return 0;
}
