/*
 * NeolyxOS kernel cursor pictures (pure logic, no hardware access)
 *
 * The built-in arrow the kernel draws when no window server draws its own
 * cursor, and the conversions the hardware cursor needs (NXGPU G3.3,
 * docs/desktop/proposals/virtio-gpu-display.md, "G3.3 amendment"). Kept
 * free of kernel dependencies so tests/host/cursor_image_test.c checks the
 * hardware picture against the software drawing pixel for pixel.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#ifndef NEOLYX_CURSOR_IMAGE_H
#define NEOLYX_CURSOR_IMAGE_H

#include <stdint.h>

/* The hardware cursor picture is always this square (virtio-gpu: 64 x 64) */
#define CURSOR_HW_DIM       64u
#define CURSOR_HW_PIXELS    (CURSOR_HW_DIM * CURSOR_HW_DIM)

/* Built-in arrow: tip (the hot spot) at its top-left pixel */
#define CURSOR_ARROW_H      21
#define CURSOR_ARROW_W      17

/* High-contrast arrow: 0 transparent, 1 and 2 black outline, 3 white fill */
static const uint8_t cursor_arrow_bits[CURSOR_ARROW_H][CURSOR_ARROW_W] = {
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

/* Opaque 0xFFRRGGBB colour of arrow pixel (@row, @col), or 0 when it is
 * transparent or outside the arrow */
static inline uint32_t cursor_arrow_pixel(int row, int col) {
    if (row < 0 || row >= CURSOR_ARROW_H || col < 0 || col >= CURSOR_ARROW_W) return 0;
    switch (cursor_arrow_bits[row][col]) {
        case 1:
        case 2:  return 0xFF000000u;    /* black outline */
        case 3:  return 0xFFFFFFFFu;    /* white fill */
        default: return 0;
    }
}

/* The arrow as a hardware cursor picture: straight-alpha 0xAARRGGBB,
 * CURSOR_HW_DIM square, everything outside the arrow fully transparent */
static inline void cursor_arrow_hw_image(uint32_t out[CURSOR_HW_PIXELS]) {
    for (uint32_t y = 0; y < CURSOR_HW_DIM; y++) {
        for (uint32_t x = 0; x < CURSOR_HW_DIM; x++) {
            out[y * CURSOR_HW_DIM + x] = cursor_arrow_pixel((int)y, (int)x);
        }
    }
}

/* One premultiplied 0xAARRGGBB pixel to straight alpha. A colour channel
 * above alpha (invalid premultiplied input) is clamped to 255 after
 * division; alpha 0 gives 0 (fully transparent, no colour). */
static inline uint32_t cursor_unpremultiply(uint32_t p) {
    uint32_t a = p >> 24;
    if (a == 0) return 0;
    if (a == 255) return p;
    uint32_t out = a << 24;
    for (int shift = 0; shift <= 16; shift += 8) {
        uint32_t c = (p >> shift) & 0xFFu;
        uint32_t v = (c * 255u + a / 2u) / a;
        if (v > 255u) v = 255u;
        out |= v << shift;
    }
    return out;
}

/*
 * A caller's premultiplied picture (@w x @h words, row by row, no padding)
 * into a hardware cursor picture: straight alpha, top-left aligned,
 * the rest of the square transparent. Returns 0, or -1 when @src or @out is
 * NULL or a side is 0 or above CURSOR_HW_DIM (out is then untouched).
 */
static inline int cursor_hw_image_from_premul(uint32_t out[CURSOR_HW_PIXELS], const uint32_t *src,
                                              uint32_t w, uint32_t h) {
    if (!out || !src || w == 0 || h == 0 || w > CURSOR_HW_DIM || h > CURSOR_HW_DIM) return -1;
    for (uint32_t y = 0; y < CURSOR_HW_DIM; y++) {
        for (uint32_t x = 0; x < CURSOR_HW_DIM; x++) {
            out[y * CURSOR_HW_DIM + x] = (x < w && y < h) ? cursor_unpremultiply(src[y * w + x]) : 0;
        }
    }
    return 0;
}

/*
 * Check cursor.image's packed arguments: @size = width | height << 16,
 * @hot = hot_x | hot_y << 16 (64-bit syscall registers; any bit above the
 * two fields is an error). Returns 0 and fills the outputs, or -1.
 */
static inline int cursor_image_args(uint64_t size, uint64_t hot, uint32_t *w, uint32_t *h,
                                    uint32_t *hot_x, uint32_t *hot_y) {
    if (!w || !h || !hot_x || !hot_y) return -1;
    if ((size >> 32) != 0 || (hot >> 32) != 0) return -1;
    uint32_t sw = (uint32_t)(size & 0xFFFFu), sh = (uint32_t)((size >> 16) & 0xFFFFu);
    uint32_t hx = (uint32_t)(hot & 0xFFFFu), hy = (uint32_t)((hot >> 16) & 0xFFFFu);
    if (sw == 0 || sh == 0 || sw > CURSOR_HW_DIM || sh > CURSOR_HW_DIM) return -1;
    if (hx >= sw || hy >= sh) return -1;
    *w = sw; *h = sh; *hot_x = hx; *hot_y = hy;
    return 0;
}

#endif /* NEOLYX_CURSOR_IMAGE_H */
