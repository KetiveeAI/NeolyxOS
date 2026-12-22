/*
 * NxUI cursor pictures (see nxui_cursor.h)
 *
 * A shape is a list of closed outlines. They are drawn three times: dark
 * and blurred (shadow), stroked dark (outline), filled white (body), so
 * parts that overlap join without a line between them.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxui_cursor.h"

#define SHADOW_COLOR    NXC_ARGB(120, 0, 0, 0)
#define SHADOW_SIGMA    1.4f
#define SHADOW_DX       0.4f
#define SHADOW_DY       1.4f
#define INK             NXC_RGB(0x08, 0x08, 0x0C)
#define BODY            NXC_RGB(0xFF, 0xFF, 0xFF)

typedef enum { PASS_SHADOW = 0, PASS_OUTLINE, PASS_BODY, PASS_DETAIL } pass_t;

typedef struct {
    nxc_canvas_t *c;
    pass_t        pass;
    nxc_status_t  st;           /* first error; later parts are skipped */
} pen_t;

void nxui_cursor_hot(uint32_t shape, int32_t *hot_x, int32_t *hot_y) {
    int32_t x = 16, y = 16;     /* symmetric shapes: the middle */
    if (shape == NXUI_CURSOR_DEFAULT || shape >= NXUI_CURSOR_COUNT) { x = 4; y = 3; }
    else if (shape == NXUI_CURSOR_POINTER) { x = 13; y = 5; }
    if (hot_x) *hot_x = x;
    if (hot_y) *hot_y = y;
}

/* ============ Parts ============ */

static void path_done(pen_t *p, nxc_path_t *path, nxc_status_t st) {
    if (st == NXC_OK) {
        if (p->pass == PASS_OUTLINE) {
            nxc_stroke_t s;
            s.width = 2.5f; s.cap = NXC_CAP_ROUND; s.join = NXC_JOIN_ROUND; s.miter_limit = 4.0f;
            st = nxc_stroke_path(p->c, path, &s, INK);
        } else {
            st = nxc_fill_path(p->c, path, NXC_FILL_NONZERO, p->pass == PASS_SHADOW ? SHADOW_COLOR : BODY);
        }
    }
    if (st != NXC_OK) p->st = st;
}

static void offset_of(const pen_t *p, float *ox, float *oy) {
    *ox = p->pass == PASS_SHADOW ? SHADOW_DX : 0.0f;
    *oy = p->pass == PASS_SHADOW ? SHADOW_DY : 0.0f;
}

static void part_poly(pen_t *p, const float (*pts)[2], uint32_t n) {
    if (p->st != NXC_OK || p->pass == PASS_DETAIL) return;
    nxc_point_t pbuf[24];
    uint8_t vbuf[24];
    nxc_path_t path;
    float ox, oy;
    offset_of(p, &ox, &oy);
    nxc_path_init(&path, pbuf, 24, vbuf, 24);
    nxc_status_t st = nxc_path_move_to(&path, pts[0][0] + ox, pts[0][1] + oy);
    for (uint32_t i = 1; i < n && st == NXC_OK; i++) st = nxc_path_line_to(&path, pts[i][0] + ox, pts[i][1] + oy);
    if (st == NXC_OK) st = nxc_path_close(&path);
    path_done(p, &path, st);
}

static void part_rrect(pen_t *p, float x, float y, float w, float h, float r) {
    if (p->st != NXC_OK || p->pass == PASS_DETAIL) return;
    nxc_point_t pbuf[48];
    uint8_t vbuf[24];
    nxc_path_t path;
    float ox, oy;
    offset_of(p, &ox, &oy);
    nxc_path_init(&path, pbuf, 48, vbuf, 24);
    path_done(p, &path, nxc_path_add_rrect(&path, nxc_rect(x + ox, y + oy, w, h), r));
}

/* Dark line on top of the body */
static void detail_line(pen_t *p, float x0, float y0, float x1, float y1) {
    if (p->st != NXC_OK || p->pass != PASS_DETAIL) return;
    p->st = nxc_draw_line(p->c, x0, y0, x1, y1, 1.0f, INK);
}

/* Arrow with a head at both ends, centred, along the unit vector (ux, uy) */
static void part_double_arrow(pen_t *p, float ux, float uy) {
    static const float along[10] = { -10.0f, -5.0f, -5.0f, 5.0f, 5.0f, 10.0f, 5.0f, 5.0f, -5.0f, -5.0f };
    static const float across[10] = { 0.0f, -4.6f, -1.2f, -1.2f, -4.6f, 0.0f, 4.6f, 1.2f, 1.2f, 4.6f };
    float pts[10][2];
    for (int i = 0; i < 10; i++) {
        pts[i][0] = 16.0f + along[i] * ux - across[i] * uy;
        pts[i][1] = 16.0f + along[i] * uy + across[i] * ux;
    }
    part_poly(p, (const float (*)[2])pts, 10);
}

static void part_ring_slash(pen_t *p) {
    if (p->st != NXC_OK || p->pass == PASS_DETAIL) return;
    float ox, oy;
    offset_of(p, &ox, &oy);
    float w = p->pass == PASS_OUTLINE ? 5.2f : 2.7f;
    nxc_color_t col = p->pass == PASS_SHADOW ? SHADOW_COLOR : p->pass == PASS_OUTLINE ? INK : BODY;
    const float d = 5.6f;       /* the slash ends inside the ring's stroke */
    p->st = nxc_stroke_circle(p->c, 16.0f + ox, 16.0f + oy, 8.0f, w, col);
    if (p->st == NXC_OK)
        p->st = nxc_draw_line(p->c, 16.0f - d + ox, 16.0f - d + oy, 16.0f + d + ox, 16.0f + d + oy, w, col);
}

static void draw_parts(pen_t *p, uint32_t shape) {
    static const float arrow[7][2] = {      /* tip at the hot spot (4, 3) */
        { 4.0f, 3.0f }, { 4.0f, 20.2f }, { 8.3f, 16.3f }, { 11.1f, 22.8f },
        { 14.0f, 21.6f }, { 11.2f, 15.3f }, { 16.6f, 15.3f },
    };
    static const float thumb[4][2] = { { 7.4f, 17.2f }, { 9.6f, 15.8f }, { 14.0f, 20.0f }, { 12.0f, 24.0f } };
    static const float glass_top[3][2] = { { 11.0f, 8.0f }, { 21.0f, 8.0f }, { 16.0f, 16.8f } };
    static const float glass_bottom[3][2] = { { 11.0f, 24.0f }, { 16.0f, 15.2f }, { 21.0f, 24.0f } };
    const float diag = 0.70710678f;
    switch (shape) {
        case NXUI_CURSOR_DEFAULT:
            part_poly(p, arrow, 7);
            break;
        case NXUI_CURSOR_TEXT:
            part_rrect(p, 15.25f, 7.0f, 1.5f, 18.0f, 0.5f);
            part_rrect(p, 12.5f, 6.25f, 7.0f, 1.5f, 0.5f);
            part_rrect(p, 12.5f, 24.25f, 7.0f, 1.5f, 0.5f);
            break;
        case NXUI_CURSOR_POINTER:
            part_rrect(p, 11.2f, 5.0f, 3.6f, 15.0f, 1.8f);      /* index finger */
            part_rrect(p, 14.8f, 11.2f, 3.4f, 9.0f, 1.7f);
            part_rrect(p, 18.2f, 12.0f, 3.2f, 8.0f, 1.6f);
            part_rrect(p, 21.4f, 13.2f, 2.8f, 7.0f, 1.4f);
            part_rrect(p, 11.2f, 16.0f, 13.0f, 10.0f, 3.6f);    /* palm */
            part_poly(p, thumb, 4);
            detail_line(p, 14.8f, 13.0f, 14.8f, 17.5f);
            detail_line(p, 18.2f, 13.8f, 18.2f, 17.5f);
            detail_line(p, 21.4f, 14.8f, 21.4f, 17.5f);
            break;
        case NXUI_CURSOR_CROSSHAIR:
            part_rrect(p, 15.25f, 6.0f, 1.5f, 20.0f, 0.5f);
            part_rrect(p, 6.0f, 15.25f, 20.0f, 1.5f, 0.5f);
            break;
        case NXUI_CURSOR_MOVE:
            part_double_arrow(p, 1.0f, 0.0f);
            part_double_arrow(p, 0.0f, 1.0f);
            break;
        case NXUI_CURSOR_WAIT:                                  /* hourglass */
            part_poly(p, glass_top, 3);
            part_poly(p, glass_bottom, 3);
            part_rrect(p, 9.5f, 6.0f, 13.0f, 2.4f, 1.0f);
            part_rrect(p, 9.5f, 23.6f, 13.0f, 2.4f, 1.0f);
            detail_line(p, 16.0f, 17.5f, 16.0f, 22.0f);
            break;
        case NXUI_CURSOR_RESIZE_EW:   part_double_arrow(p, 1.0f, 0.0f); break;
        case NXUI_CURSOR_RESIZE_NS:   part_double_arrow(p, 0.0f, 1.0f); break;
        case NXUI_CURSOR_RESIZE_NWSE: part_double_arrow(p, diag, diag); break;
        case NXUI_CURSOR_RESIZE_NESW: part_double_arrow(p, diag, -diag); break;
        case NXUI_CURSOR_NOT_ALLOWED: part_ring_slash(p); break;
        default: p->st = NXC_ERR_INVALID_ARG; break;
    }
}

/* ============ Entry point ============ */

nxc_status_t nxui_cursor_picture(uint32_t shape, nxc_surface_t *s) {
    if (!s || shape >= NXUI_CURSOR_COUNT || shape == NXUI_CURSOR_HIDDEN) return NXC_ERR_INVALID_ARG;
    nxc_status_t st = nxc_surface_create(s, NXUI_CURSOR_SIZE, NXUI_CURSOR_SIZE, 0);
    if (st != NXC_OK) return st;
    nxc_canvas_t c;
    pen_t p = { &c, PASS_SHADOW, nxc_canvas_init(&c, s) };
    if (p.st == NXC_OK) draw_parts(&p, shape);
    if (p.st == NXC_OK)
        p.st = nxc_blur_surface(s, nxc_irect(0, 0, NXUI_CURSOR_SIZE, NXUI_CURSOR_SIZE), SHADOW_SIGMA);
    for (int pass = PASS_OUTLINE; pass <= PASS_DETAIL && p.st == NXC_OK; pass++) {
        p.pass = (pass_t)pass;
        draw_parts(&p, shape);
    }
    if (p.st != NXC_OK) nxc_surface_destroy(s);
    return p.st;
}
