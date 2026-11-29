/*
 * Host test: the NXGPU software backend against NXCanvas on 2D cases.
 *
 * NXCanvas (desktop/lib/nxcanvas) is the engine the desktop draws with today.
 * The NXGPU software backend must agree with it wherever both claim the same
 * result, so that moving the desktop onto NXGPU later does not change what
 * the user sees. This test draws the same rectangles with both and compares
 * the pixels:
 *   - opaque, pixel-aligned rectangles: must be identical;
 *   - alpha-blended, pixel-aligned rectangles: within 1 level per channel
 *     (the two round the blend differently);
 *   - a horizontal gradient: within a stated tolerance (reported);
 *   - rectangles with fractional edges: NXCanvas anti-aliases the edge
 *     pixels and the software backend (no multisampling in G1) does not, so
 *     only the edge pixels may differ. The test asserts that the interior and
 *     the outside are identical and reports how many edge pixels differ. This
 *     is a known gap, recorded in docs/desktop/proposals/nxgpu-api-and-nxir.md.
 *
 * NXCanvas stores premultiplied 0xAARRGGBB. On a little-endian machine that
 * is the byte order of NXGPU_FORMAT_BGRA8_UNORM, and for an opaque target
 * premultiplied equals straight alpha, so the pixels compare directly.
 *
 * Build and run:
 *   gcc -std=c11 -O1 -Wall -Wextra -ffp-contract=off -D_POSIX_C_SOURCE=200809L -DNX_HOST_PREVIEW \
 *       -Isdk/nxgpu -Isdk/nxgpu/soft -Idesktop/include -o /tmp/nxgpu_vs_nxcanvas_test \
 *       tests/host/nxgpu_vs_nxcanvas_test.c sdk/nxgpu/nxir_validate.c \
 *       sdk/nxgpu/soft/nxgpu_soft.c sdk/nxgpu/soft/nxgpu_exec.c \
 *       desktop/lib/nxcanvas/nxc_core.c desktop/lib/nxcanvas/nxc_math.c \
 *       desktop/lib/nxcanvas/nxc_paint.c desktop/lib/nxcanvas/nxc_shapes.c -lm
 *   /tmp/nxgpu_vs_nxcanvas_test
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nxcanvas.h"
#include "nxgpu.h"
#include "nxir_build.h"

#define W 64u
#define H 64u

static int g_fail, g_checks;

static void check(int ok, const char *what) {
    g_checks++;
    if (!ok) { printf("FAIL %s\n", what); g_fail = 1; }
}
#define OK(call, what) do { nxgpu_status_t s_ = (call); g_checks++; \
    if (s_ != NXGPU_OK) { printf("FAIL %s: status %d (%s)\n", what, (int)s_, nxgpu_last_error(g_dev)); g_fail = 1; } } while (0)

static nxgpu_device_t *g_dev;
static nxgpu_queue_t *g_q;
static nxb_t g_b;
static uint8_t g_code[2048];

static void *host_alloc(uint64_t size) { void *p = NULL; if (posix_memalign(&p, 16, (size_t)size) != 0) return NULL; return p; }
static void host_free(void *p) { free(p); }

/* ---- the two shaders every draw uses ---- */

static nxgpu_shader_t *build(uint16_t stage, int vertex) {
    nxgpu_shader_t *sh = NULL;
    size_t n;
    nxb_begin(&g_b, stage);
    {
        int r0 = nxb_reg(&g_b, NXIR_VEC4F), r1 = vertex ? nxb_reg(&g_b, NXIR_VEC4F) : -1;
        if (vertex) {
            int ip = nxb_io(&g_b, NXIR_IO_IN, NXIR_SEM_USER, 0, NXIR_VEC4F), ic = nxb_io(&g_b, NXIR_IO_IN, NXIR_SEM_USER, 1, NXIR_VEC4F);
            int op = nxb_io(&g_b, NXIR_IO_OUT, NXIR_SEM_POSITION, 0, NXIR_VEC4F), oc = nxb_io(&g_b, NXIR_IO_OUT, NXIR_SEM_USER, 0, NXIR_VEC4F);
            nxb_inst(&g_b, NXIR_OP_LOAD_IN, r0, 0, 0, 0, ip, 0); nxb_inst(&g_b, NXIR_OP_LOAD_IN, r1, 0, 0, 0, ic, 0);
            nxb_inst(&g_b, NXIR_OP_STORE_OUT, 0, r0, 0, 0, op, 0); nxb_inst(&g_b, NXIR_OP_STORE_OUT, 0, r1, 0, 0, oc, 0);
        } else {
            int ic = nxb_io(&g_b, NXIR_IO_IN, NXIR_SEM_USER, 0, NXIR_VEC4F), oc = nxb_io(&g_b, NXIR_IO_OUT, NXIR_SEM_COLOR, 0, NXIR_VEC4F);
            nxb_inst(&g_b, NXIR_OP_LOAD_IN, r0, 0, 0, 0, ic, 0); nxb_inst(&g_b, NXIR_OP_STORE_OUT, 0, r0, 0, 0, oc, 0);
        }
        nxb_inst(&g_b, NXIR_OP_RET, 0, 0, 0, 0, 0, 0);
    }
    n = nxb_finish(&g_b, g_code, sizeof g_code);
    OK(nxgpu_shader_create(g_dev, g_code, n, &sh), vertex ? "vertex shader" : "fragment shader");
    return sh;
}

typedef struct { float pos[4]; float col[4]; } vtx_t;

/* A rectangle in pixels with a color per corner (tl, tr, br, bl), as two triangles. */
static void quad(vtx_t *v, float x0, float y0, float x1, float y1, const float c[4][4]) {
    const float xs[4] = { x0, x1, x1, x0 }, ys[4] = { y0, y0, y1, y1 };
    const int idx[6] = { 0, 3, 1, 1, 3, 2 };
    for (int i = 0; i < 6; i++) {
        v[i].pos[0] = xs[idx[i]] / (float)W * 2.0f - 1.0f; v[i].pos[1] = 1.0f - ys[idx[i]] / (float)H * 2.0f;
        v[i].pos[2] = 0.5f; v[i].pos[3] = 1.0f;
        memcpy(v[i].col, c[idx[i]], 16);
    }
}

static nxgpu_pipeline_t *g_opaque, *g_blend;
static nxgpu_texture_t *g_rt;

static void make_pipelines(nxgpu_shader_t *vs, nxgpu_shader_t *fs) {
    nxgpu_pipeline_desc_t d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.vertex = vs; d.fragment = fs; d.vertex_buffers[0].stride = 32;
    d.attribs[0].location = 0; d.attribs[0].format = NXGPU_VERTEX_F32x4; d.attribs[0].offset = 0;
    d.attribs[1].location = 1; d.attribs[1].format = NXGPU_VERTEX_F32x4; d.attribs[1].offset = 16;
    d.attrib_count = 2; d.topology = NXGPU_TOPOLOGY_TRIANGLE_LIST;
    d.color[0].format = NXGPU_FORMAT_BGRA8_UNORM; d.color[0].write_mask = NXGPU_WRITE_ALL;
    OK(nxgpu_pipeline_create(g_dev, &d, &g_opaque), "opaque pipeline");
    d.color[0].blend_enable = 1;
    d.color[0].src_color = NXGPU_BLEND_SRC_ALPHA; d.color[0].dst_color = NXGPU_BLEND_ONE_MINUS_SRC_ALPHA; d.color[0].color_op = NXGPU_BLEND_OP_ADD;
    d.color[0].src_alpha = NXGPU_BLEND_ONE; d.color[0].dst_alpha = NXGPU_BLEND_ONE_MINUS_SRC_ALPHA; d.color[0].alpha_op = NXGPU_BLEND_OP_ADD;
    OK(nxgpu_pipeline_create(g_dev, &d, &g_blend), "blend pipeline");
}

/* draws every quad with pipeline p; clears first when clear != NULL */
static void gpu_draw(nxgpu_pipeline_t *p, const vtx_t *v, uint32_t n, const float *clear) {
    nxgpu_buffer_desc_t bd = { sizeof bd, NXGPU_BUFFER_VERTEX, NXGPU_MEM_UPLOAD, 0, (uint64_t)n * sizeof(vtx_t) };
    nxgpu_buffer_t *vb = NULL;
    nxgpu_cmdbuf_t *cb = NULL;
    nxgpu_fence_t *f = NULL;
    nxgpu_render_pass_desc_t rp;
    memset(&rp, 0, sizeof rp);
    rp.struct_size = sizeof rp; rp.color_count = 1; rp.color[0].texture = g_rt;
    rp.color[0].load_op = clear ? NXGPU_LOAD_CLEAR : NXGPU_LOAD_LOAD;
    if (clear) memcpy(rp.color[0].clear_color, clear, 16);
    OK(nxgpu_buffer_create(g_dev, &bd, &vb), "vertex buffer");
    memcpy(nxgpu_buffer_contents(vb), v, (size_t)n * sizeof(vtx_t));
    OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
    OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin");
    OK(nxgpu_cmd_set_pipeline(cb, p), "pipeline");
    OK(nxgpu_cmd_set_vertex_buffer(cb, 0, vb, 0), "vb");
    OK(nxgpu_cmd_draw(cb, n, 1, 0, 0), "draw");
    OK(nxgpu_cmd_end_render_pass(cb), "end");
    OK(nxgpu_fence_create(g_dev, &f), "fence");
    OK(nxgpu_queue_submit(g_q, cb, f), "submit");
    nxgpu_fence_destroy(f); nxgpu_buffer_destroy(vb);
}

static void gpu_read(uint32_t *out) {
    nxgpu_buffer_desc_t bd = { sizeof bd, NXGPU_BUFFER_COPY_DST, NXGPU_MEM_READBACK, 0, (uint64_t)W * H * 4u };
    nxgpu_buffer_t *b = NULL;
    nxgpu_cmdbuf_t *cb = NULL;
    nxgpu_rect_t r = { 0, 0, W, H };
    OK(nxgpu_buffer_create(g_dev, &bd, &b), "readback buffer");
    OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
    OK(nxgpu_cmd_copy_texture_to_buffer(cb, g_rt, 0, &r, b, 0, W * 4u), "copy");
    OK(nxgpu_queue_submit(g_q, cb, NULL), "submit readback");
    memcpy(out, nxgpu_buffer_contents(b), (size_t)W * H * 4u);
    nxgpu_buffer_destroy(b);
}

static void argb_to_rgbaf(uint32_t c, float o[4]) {
    o[0] = (float)((c >> 16) & 255u) / 255.0f; o[1] = (float)((c >> 8) & 255u) / 255.0f;
    o[2] = (float)(c & 255u) / 255.0f; o[3] = (float)(c >> 24) / 255.0f;
}

static int channel_diff(uint32_t a, uint32_t b) {
    int m = 0;
    for (int s = 0; s < 32; s += 8) { int d = abs((int)((a >> s) & 255u) - (int)((b >> s) & 255u)); if (d > m) m = d; }
    return m;
}

int main(void) {
    nxc_env_t env;
    nxc_surface_t surf;
    nxc_canvas_t cv;
    nxgpu_texture_desc_t td = { sizeof td, NXGPU_FORMAT_BGRA8_UNORM, W, H, 1,
                                NXGPU_TEXTURE_RENDER_TARGET | NXGPU_TEXTURE_COPY_SRC | NXGPU_TEXTURE_COPY_DST };
    nxgpu_shader_t *vs, *fs;
    uint32_t gpu[W * H];
    const uint32_t bg = NXC_RGB(20, 24, 40);
    float bgf[4];

    memset(&env, 0, sizeof env);
    env.alloc = host_alloc; env.free = host_free; env.max_width = (int32_t)W; env.max_height = (int32_t)H;
    if (nxc_init(&env) != NXC_OK) { printf("RESULT: FAIL (nxc_init)\n"); return 1; }
    if (nxc_surface_create(&surf, (int32_t)W, (int32_t)H, NXC_SURFACE_OPAQUE) != NXC_OK) { printf("RESULT: FAIL (surface)\n"); return 1; }
    nxc_canvas_init(&cv, &surf);
    if (nxgpu_device_create(NULL, &g_dev) != NXGPU_OK || nxgpu_device_get_queue(g_dev, NXGPU_QUEUE_GRAPHICS, &g_q) != NXGPU_OK) {
        printf("RESULT: FAIL (nxgpu device)\n"); return 1;
    }
    OK(nxgpu_texture_create(g_dev, &td, &g_rt), "render target");
    vs = build(NXIR_STAGE_VERTEX, 1); fs = build(NXIR_STAGE_FRAGMENT, 0);
    make_pipelines(vs, fs);
    argb_to_rgbaf(bg, bgf);

    /* ---- 1. opaque pixel-aligned rectangles: identical ---- */
    {
        const struct { float x0, y0, x1, y1; uint32_t color; } rects[] = {
            { 4, 4, 30, 20, NXC_RGB(220, 60, 50) }, { 10, 12, 58, 40, NXC_RGB(30, 160, 90) },
            { 0, 50, 64, 64, NXC_RGB(240, 240, 240) }, { 40, 0, 41, 64, NXC_RGB(10, 10, 200) },
        };
        vtx_t v[6 * 4];
        int diff = 0;
        nxc_surface_clear(&surf, bg);
        for (size_t i = 0; i < 4; i++) {
            float c[4], cc[4][4];
            nxc_rect_t r = nxc_rect(rects[i].x0, rects[i].y0, rects[i].x1 - rects[i].x0, rects[i].y1 - rects[i].y0);
            nxc_fill_rect(&cv, r, rects[i].color);
            argb_to_rgbaf(rects[i].color, c);
            for (int k = 0; k < 4; k++) memcpy(cc[k], c, 16);
            quad(&v[i * 6], rects[i].x0, rects[i].y0, rects[i].x1, rects[i].y1, cc);
        }
        gpu_draw(g_opaque, v, 24, bgf);
        gpu_read(gpu);
        for (uint32_t i = 0; i < W * H; i++) if (gpu[i] != surf.pixels[i]) diff++;
        printf("opaque rects: %d of %u pixels differ\n", diff, W * H);
        check(diff == 0, "opaque pixel-aligned rectangles are identical to NXCanvas");
    }

    /* ---- 2. alpha-blended pixel-aligned rectangles: within 1 level ---- */
    {
        const struct { float x0, y0, x1, y1; uint32_t color; } rects[] = {
            { 8, 8, 40, 40, NXC_ARGB(128, 255, 0, 0) }, { 24, 24, 60, 56, NXC_ARGB(77, 0, 120, 255) },
            { 0, 30, 64, 34, NXC_ARGB(200, 255, 255, 255) }, { 50, 2, 62, 62, NXC_ARGB(30, 0, 0, 0) },
        };
        vtx_t v[6 * 4];
        int worst = 0, over = 0;
        nxc_surface_clear(&surf, bg);
        for (size_t i = 0; i < 4; i++) {
            float c[4], cc[4][4];
            nxc_rect_t r = nxc_rect(rects[i].x0, rects[i].y0, rects[i].x1 - rects[i].x0, rects[i].y1 - rects[i].y0);
            nxc_fill_rect(&cv, r, rects[i].color);
            argb_to_rgbaf(rects[i].color, c);   /* straight alpha, like the NXCanvas color */
            for (int k = 0; k < 4; k++) memcpy(cc[k], c, 16);
            quad(&v[i * 6], rects[i].x0, rects[i].y0, rects[i].x1, rects[i].y1, cc);
        }
        gpu_draw(g_blend, v, 24, bgf);
        gpu_read(gpu);
        for (uint32_t i = 0; i < W * H; i++) { int d = channel_diff(gpu[i], surf.pixels[i]); if (d > worst) worst = d; if (d > 1) over++; }
        printf("blended rects: worst channel difference %d level(s), %d pixels above 1\n", worst, over);
        check(over == 0, "alpha-blended rectangles are within 1 level of NXCanvas");
    }

    /* ---- 3. horizontal gradient ---- */
    {
        nxc_paint_t paint = nxc_paint_linear(8.0f, 0.0f, 56.0f, 0.0f, NXC_RGB(255, 40, 0), NXC_RGB(0, 80, 255));
        float l[4], r[4], cc[4][4];
        vtx_t v[6];
        int worst = 0;
        paint.dither = 0;
        nxc_surface_clear(&surf, bg);
        nxc_fill_rect_paint(&cv, nxc_rect(8, 8, 48, 48), &paint);
        argb_to_rgbaf(NXC_RGB(255, 40, 0), l); argb_to_rgbaf(NXC_RGB(0, 80, 255), r);
        memcpy(cc[0], l, 16); memcpy(cc[1], r, 16); memcpy(cc[2], r, 16); memcpy(cc[3], l, 16);
        quad(v, 8, 8, 56, 56, cc);
        gpu_draw(g_opaque, v, 6, bgf);
        gpu_read(gpu);
        for (uint32_t y = 8; y < 56; y++) for (uint32_t x = 8; x < 56; x++) {
            int d = channel_diff(gpu[y * W + x], surf.pixels[y * W + x]);
            if (d > worst) worst = d;
        }
        printf("gradient: worst channel difference %d level(s)\n", worst);
        check(worst <= 2, "a horizontal gradient is within 2 levels of NXCanvas");
    }

    /* ---- 4. fractional edges: only the edge pixels may differ ---- */
    {
        const float x0 = 10.4f, y0 = 11.7f, x1 = 40.3f, y1 = 38.6f;
        float c[4], cc[4][4];
        vtx_t v[6];
        int interior_bad = 0, outside_bad = 0, edge_diff = 0;
        argb_to_rgbaf(NXC_RGB(250, 200, 20), c);
        for (int k = 0; k < 4; k++) memcpy(cc[k], c, 16);
        nxc_surface_clear(&surf, bg);
        nxc_fill_rect(&cv, nxc_rect(x0, y0, x1 - x0, y1 - y0), NXC_RGB(250, 200, 20));
        quad(v, x0, y0, x1, y1, cc);
        gpu_draw(g_opaque, v, 6, bgf);
        gpu_read(gpu);
        for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) {
            int fully_in = (float)x >= ceilf(x0) && (float)(x + 1) <= floorf(x1) && (float)y >= ceilf(y0) && (float)(y + 1) <= floorf(y1);
            int fully_out = (float)(x + 1) <= floorf(x0) || (float)x >= ceilf(x1) || (float)(y + 1) <= floorf(y0) || (float)y >= ceilf(y1);
            int d = channel_diff(gpu[y * W + x], surf.pixels[y * W + x]);
            if (fully_in && d != 0) interior_bad++;
            else if (fully_out && d != 0) outside_bad++;
            else if (!fully_in && !fully_out && d != 0) edge_diff++;
        }
        printf("fractional rect: %d edge pixels differ (NXCanvas anti-aliases them, the software backend has no AA in G1)\n", edge_diff);
        check(interior_bad == 0, "fractional rectangle: fully covered pixels are identical");
        check(outside_bad == 0, "fractional rectangle: pixels outside are identical");
        check(edge_diff > 0, "fractional rectangle: the known anti-aliasing gap is real (edge pixels differ)");
    }

    nxgpu_pipeline_destroy(g_opaque); nxgpu_pipeline_destroy(g_blend);
    nxgpu_shader_destroy(vs); nxgpu_shader_destroy(fs); nxgpu_texture_destroy(g_rt);
    nxgpu_device_destroy(g_dev);
    nxc_surface_destroy(&surf); nxc_shutdown();
    printf("RESULT: %s (%d checks)\n", g_fail ? "FAIL" : "PASS", g_checks);
    return g_fail ? 1 : 0;
}
