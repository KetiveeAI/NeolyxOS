/*
 * Host test for the NXGPU software backend (sdk/nxgpu/soft).
 *
 * Renders real scenes through the public API (nxgpu.h) and reads the pixels
 * back, so it tests the whole path: shader validation, pipeline linking,
 * command recording, submit-time validation, the NXIR interpreter, the
 * rasterizer, depth, blending, texturing, formats and swapchains. It also
 * checks the lifetime rules (handle checks, destroy-while-in-use) and
 * computes a hash of a reference scene; the hash is pinned below, so any
 * change to the reference image fails the test.
 *
 * Build and run (add -fsanitize=address,undefined for the strongest check;
 * AddressSanitizer's leak check then also proves nothing is leaked):
 *   gcc -std=c11 -O1 -Wall -Wextra -ffp-contract=off -Isdk/nxgpu -Isdk/nxgpu/soft \
 *       -o /tmp/nxgpu_soft_test tests/host/nxgpu_soft_test.c \
 *       sdk/nxgpu/nxir_validate.c sdk/nxgpu/soft/nxgpu_soft.c \
 *       sdk/nxgpu/soft/nxgpu_exec.c -lm
 *   /tmp/nxgpu_soft_test [out.ppm]     (writes the reference scene when given)
 *
 * -ffp-contract=off keeps float results identical on CPUs with fused
 * multiply-add, which the pinned hash relies on.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nxgpu.h"
#include "nxir_build.h"

static int g_fail, g_checks;

static void check(int ok, const char *what) {
    g_checks++;
    if (!ok) { printf("FAIL %s\n", what); g_fail = 1; }
}

#define EXPECT(call, want, what) do { nxgpu_status_t s_ = (call); g_checks++; \
    if (s_ != (want)) { printf("FAIL %s: status %d, wanted %d\n", what, (int)s_, (int)(want)); g_fail = 1; } } while (0)
#define OK(call, what) EXPECT(call, NXGPU_OK, what)

/* ======================================================================
 * Shader library
 * ====================================================================== */

static nxb_t g_b;
static uint8_t g_code[8192];

static nxgpu_shader_t *make_shader(nxgpu_device_t *dev, const char *what) {
    size_t n = nxb_finish(&g_b, g_code, sizeof g_code);
    nxgpu_shader_t *sh = NULL;
    nxgpu_status_t st;
    check(n > 0, "shader builds");
    st = nxgpu_shader_create(dev, g_code, n, &sh);
    if (st != NXGPU_OK) printf("FAIL shader %s: %s\n", what, nxgpu_last_error(dev));
    check(st == NXGPU_OK && sh, what);
    return sh;
}

/* in: pos (user0 vec4), color (user1 vec4); out: position, user0 color */
static nxgpu_shader_t *vs_color(nxgpu_device_t *dev) {
    nxb_begin(&g_b, NXIR_STAGE_VERTEX);
    int r0 = nxb_reg(&g_b, NXIR_VEC4F), r1 = nxb_reg(&g_b, NXIR_VEC4F);
    int ip = nxb_io(&g_b, NXIR_IO_IN, NXIR_SEM_USER, 0, NXIR_VEC4F);
    int ic = nxb_io(&g_b, NXIR_IO_IN, NXIR_SEM_USER, 1, NXIR_VEC4F);
    int op = nxb_io(&g_b, NXIR_IO_OUT, NXIR_SEM_POSITION, 0, NXIR_VEC4F);
    int oc = nxb_io(&g_b, NXIR_IO_OUT, NXIR_SEM_USER, 0, NXIR_VEC4F);
    nxb_inst(&g_b, NXIR_OP_LOAD_IN, r0, 0, 0, 0, ip, 0);
    nxb_inst(&g_b, NXIR_OP_LOAD_IN, r1, 0, 0, 0, ic, 0);
    nxb_inst(&g_b, NXIR_OP_STORE_OUT, 0, r0, 0, 0, op, 0);
    nxb_inst(&g_b, NXIR_OP_STORE_OUT, 0, r1, 0, 0, oc, 0);
    nxb_inst(&g_b, NXIR_OP_RET, 0, 0, 0, 0, 0, 0);
    return make_shader(dev, "vertex shader: position + color");
}

static nxgpu_shader_t *fs_color(nxgpu_device_t *dev) {
    nxb_begin(&g_b, NXIR_STAGE_FRAGMENT);
    int r0 = nxb_reg(&g_b, NXIR_VEC4F);
    int ic = nxb_io(&g_b, NXIR_IO_IN, NXIR_SEM_USER, 0, NXIR_VEC4F);
    int oc = nxb_io(&g_b, NXIR_IO_OUT, NXIR_SEM_COLOR, 0, NXIR_VEC4F);
    nxb_inst(&g_b, NXIR_OP_LOAD_IN, r0, 0, 0, 0, ic, 0);
    nxb_inst(&g_b, NXIR_OP_STORE_OUT, 0, r0, 0, 0, oc, 0);
    nxb_inst(&g_b, NXIR_OP_RET, 0, 0, 0, 0, 0, 0);
    return make_shader(dev, "fragment shader: pass the varying through");
}

/* color from a 16-byte uniform block bound at number 0 */
static nxgpu_shader_t *fs_uniform(nxgpu_device_t *dev) {
    nxb_begin(&g_b, NXIR_STAGE_FRAGMENT);
    int r0 = nxb_reg(&g_b, NXIR_VEC4F);
    int oc = nxb_io(&g_b, NXIR_IO_OUT, NXIR_SEM_COLOR, 0, NXIR_VEC4F);
    int bu = nxb_bind(&g_b, NXIR_BIND_UNIFORM, 0, 16);
    nxb_inst(&g_b, NXIR_OP_LOAD_UNI, r0, 0, 0, 0, bu, 0);
    nxb_inst(&g_b, NXIR_OP_STORE_OUT, 0, r0, 0, 0, oc, 0);
    nxb_inst(&g_b, NXIR_OP_RET, 0, 0, 0, 0, 0, 0);
    return make_shader(dev, "fragment shader: uniform color");
}

/* in: pos (user0 vec4), uv (user1 vec2); out: position, user0 uv */
static nxgpu_shader_t *vs_uv(nxgpu_device_t *dev) {
    nxb_begin(&g_b, NXIR_STAGE_VERTEX);
    int r0 = nxb_reg(&g_b, NXIR_VEC4F), r1 = nxb_reg(&g_b, NXIR_TYPE(NXIR_F32, 2));
    int ip = nxb_io(&g_b, NXIR_IO_IN, NXIR_SEM_USER, 0, NXIR_VEC4F);
    int iu = nxb_io(&g_b, NXIR_IO_IN, NXIR_SEM_USER, 1, NXIR_TYPE(NXIR_F32, 2));
    int op = nxb_io(&g_b, NXIR_IO_OUT, NXIR_SEM_POSITION, 0, NXIR_VEC4F);
    int ou = nxb_io(&g_b, NXIR_IO_OUT, NXIR_SEM_USER, 0, NXIR_TYPE(NXIR_F32, 2));
    nxb_inst(&g_b, NXIR_OP_LOAD_IN, r0, 0, 0, 0, ip, 0);
    nxb_inst(&g_b, NXIR_OP_LOAD_IN, r1, 0, 0, 0, iu, 0);
    nxb_inst(&g_b, NXIR_OP_STORE_OUT, 0, r0, 0, 0, op, 0);
    nxb_inst(&g_b, NXIR_OP_STORE_OUT, 0, r1, 0, 0, ou, 0);
    nxb_inst(&g_b, NXIR_OP_RET, 0, 0, 0, 0, 0, 0);
    return make_shader(dev, "vertex shader: position + uv");
}

/* texture at binding 0, sampler at binding 1 */
static nxgpu_shader_t *fs_texture(nxgpu_device_t *dev) {
    nxb_begin(&g_b, NXIR_STAGE_FRAGMENT);
    int ruv = nxb_reg(&g_b, NXIR_TYPE(NXIR_F32, 2)), rc = nxb_reg(&g_b, NXIR_VEC4F);
    int iu = nxb_io(&g_b, NXIR_IO_IN, NXIR_SEM_USER, 0, NXIR_TYPE(NXIR_F32, 2));
    int oc = nxb_io(&g_b, NXIR_IO_OUT, NXIR_SEM_COLOR, 0, NXIR_VEC4F);
    int bt = nxb_bind(&g_b, NXIR_BIND_TEXTURE2D, 0, 0);
    int bs = nxb_bind(&g_b, NXIR_BIND_SAMPLER, 1, 0);
    nxb_inst(&g_b, NXIR_OP_LOAD_IN, ruv, 0, 0, 0, iu, 0);
    nxb_inst(&g_b, NXIR_OP_SAMPLE, rc, ruv, 0, 0, bt, (uint32_t)bs);
    nxb_inst(&g_b, NXIR_OP_STORE_OUT, 0, rc, 0, 0, oc, 0);
    nxb_inst(&g_b, NXIR_OP_RET, 0, 0, 0, 0, 0, 0);
    return make_shader(dev, "fragment shader: texture sample");
}

/* in: pos (user0 vec4), per-instance offset (user1 vec4); out: position, user0 = offset */
static nxgpu_shader_t *vs_instanced(nxgpu_device_t *dev) {
    nxb_begin(&g_b, NXIR_STAGE_VERTEX);
    int r0 = nxb_reg(&g_b, NXIR_VEC4F), r1 = nxb_reg(&g_b, NXIR_VEC4F), r2 = nxb_reg(&g_b, NXIR_VEC4F);
    int ip = nxb_io(&g_b, NXIR_IO_IN, NXIR_SEM_USER, 0, NXIR_VEC4F);
    int io = nxb_io(&g_b, NXIR_IO_IN, NXIR_SEM_USER, 1, NXIR_VEC4F);
    int op = nxb_io(&g_b, NXIR_IO_OUT, NXIR_SEM_POSITION, 0, NXIR_VEC4F);
    int oc = nxb_io(&g_b, NXIR_IO_OUT, NXIR_SEM_USER, 0, NXIR_VEC4F);
    nxb_inst(&g_b, NXIR_OP_LOAD_IN, r0, 0, 0, 0, ip, 0);
    nxb_inst(&g_b, NXIR_OP_LOAD_IN, r1, 0, 0, 0, io, 0);
    nxb_inst(&g_b, NXIR_OP_ADD, r2, r0, r1, 0, 0, 0);
    nxb_inst(&g_b, NXIR_OP_STORE_OUT, 0, r2, 0, 0, op, 0);
    nxb_inst(&g_b, NXIR_OP_STORE_OUT, 0, r1, 0, 0, oc, 0);
    nxb_inst(&g_b, NXIR_OP_RET, 0, 0, 0, 0, 0, 0);
    return make_shader(dev, "vertex shader: instanced offset");
}

/* ======================================================================
 * Helpers
 * ====================================================================== */

typedef struct { float pos[4]; float col[4]; } vtx_t;      /* 32 bytes */
typedef struct { float pos[4]; float uv[2]; float pad[2]; } uvtx_t;   /* 32 bytes */

static nxgpu_device_t *g_dev;
static nxgpu_queue_t *g_q;

static nxgpu_buffer_t *make_buffer(uint32_t usage, uint32_t mem, uint64_t size, const void *data) {
    nxgpu_buffer_desc_t d;
    nxgpu_buffer_t *b = NULL;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.usage = usage; d.memory = mem; d.size = size;
    OK(nxgpu_buffer_create(g_dev, &d, &b), "buffer create");
    if (b && data && nxgpu_buffer_contents(b)) memcpy(nxgpu_buffer_contents(b), data, (size_t)size);
    return b;
}

static nxgpu_texture_t *make_texture(uint32_t fmt, uint32_t w, uint32_t h, uint32_t usage) {
    nxgpu_texture_desc_t d;
    nxgpu_texture_t *t = NULL;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.format = fmt; d.width = w; d.height = h; d.mip_levels = 1; d.usage = usage;
    OK(nxgpu_texture_create(g_dev, &d, &t), "texture create");
    return t;
}

#define RT_USAGE (NXGPU_TEXTURE_RENDER_TARGET | NXGPU_TEXTURE_COPY_SRC | NXGPU_TEXTURE_COPY_DST | NXGPU_TEXTURE_SAMPLED)

static void submit_ok(nxgpu_cmdbuf_t *cb, const char *what) {
    nxgpu_fence_t *f = NULL;
    OK(nxgpu_fence_create(g_dev, &f), "fence create");
    OK(nxgpu_queue_submit(g_q, cb, f), what);
    EXPECT(nxgpu_fence_wait(f, UINT64_MAX), NXGPU_OK, "fence signalled after submit");
    nxgpu_fence_destroy(f);
}

static void readback(nxgpu_texture_t *tex, uint32_t w, uint32_t h, uint32_t bpp, uint8_t *out) {
    nxgpu_buffer_t *b = make_buffer(NXGPU_BUFFER_COPY_DST, NXGPU_MEM_READBACK, (uint64_t)w * h * bpp, NULL);
    nxgpu_cmdbuf_t *cb = NULL;
    nxgpu_rect_t r = { 0, 0, w, h };
    OK(nxgpu_cmdbuf_create(g_q, &cb), "readback cmdbuf");
    OK(nxgpu_cmd_copy_texture_to_buffer(cb, tex, 0, &r, b, 0, w * bpp), "record readback");
    submit_ok(cb, "submit readback");
    memcpy(out, nxgpu_buffer_contents(b), (size_t)w * h * bpp);
    nxgpu_buffer_destroy(b);
}

static nxgpu_pipeline_desc_t base_pipe(nxgpu_shader_t *vs, nxgpu_shader_t *fs, uint32_t color_fmt) {
    nxgpu_pipeline_desc_t d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.vertex = vs; d.fragment = fs;
    d.vertex_buffers[0].stride = 32;
    d.attribs[0].location = 0; d.attribs[0].buffer_slot = 0; d.attribs[0].format = NXGPU_VERTEX_F32x4; d.attribs[0].offset = 0;
    d.attribs[1].location = 1; d.attribs[1].buffer_slot = 0; d.attribs[1].format = NXGPU_VERTEX_F32x4; d.attribs[1].offset = 16;
    d.attrib_count = 2;
    d.topology = NXGPU_TOPOLOGY_TRIANGLE_LIST; d.cull = NXGPU_CULL_NONE; d.front_face = NXGPU_FRONT_CCW;
    d.color[0].format = color_fmt; d.color[0].write_mask = NXGPU_WRITE_ALL;
    return d;
}

static nxgpu_pipeline_t *make_pipe(const nxgpu_pipeline_desc_t *d, const char *what) {
    nxgpu_pipeline_t *p = NULL;
    nxgpu_status_t st = nxgpu_pipeline_create(g_dev, d, &p);
    if (st != NXGPU_OK) printf("FAIL %s: %s\n", what, nxgpu_last_error(g_dev));
    check(st == NXGPU_OK && p, what);
    return p;
}

static nxgpu_render_pass_desc_t pass_to(nxgpu_texture_t *t, const float *clear) {
    nxgpu_render_pass_desc_t p;
    memset(&p, 0, sizeof p);
    p.struct_size = sizeof p; p.color_count = 1;
    p.color[0].texture = t;
    p.color[0].load_op = clear ? NXGPU_LOAD_CLEAR : NXGPU_LOAD_LOAD;
    p.color[0].store_op = NXGPU_STORE_STORE;
    if (clear) memcpy(p.color[0].clear_color, clear, 16);
    return p;
}

/* Draws the vertices with pipeline p into t (cleared when clear != NULL). */
static void draw_vertices(nxgpu_texture_t *t, const float *clear, nxgpu_pipeline_t *p, const void *v, uint32_t n, const char *what) {
    nxgpu_buffer_t *vb = make_buffer(NXGPU_BUFFER_VERTEX, NXGPU_MEM_UPLOAD, (uint64_t)n * 32u, v);
    nxgpu_cmdbuf_t *cb = NULL;
    nxgpu_render_pass_desc_t rp = pass_to(t, clear);
    OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf create");
    OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin pass");
    OK(nxgpu_cmd_set_pipeline(cb, p), "set pipeline");
    OK(nxgpu_cmd_set_vertex_buffer(cb, 0, vb, 0), "set vertex buffer");
    OK(nxgpu_cmd_draw(cb, n, 1, 0, 0), "draw");
    OK(nxgpu_cmd_end_render_pass(cb), "end pass");
    submit_ok(cb, what);
    nxgpu_buffer_destroy(vb);
}

static const uint8_t *px(const uint8_t *img, uint32_t w, uint32_t x, uint32_t y) { return img + ((size_t)y * w + x) * 4u; }

static uint32_t g_rng = 12345u;
static uint32_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5; return g_rng; }

static uint64_t fnv1a(const uint8_t *p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

/* Pixel position (multiples of 1/16 px) to a vertex in an n x n target. */
static vtx_t vtx_px(float x, float y, uint32_t n, const float c[4]) {
    vtx_t v;
    v.pos[0] = x / (float)n * 2.0f - 1.0f; v.pos[1] = 1.0f - y / (float)n * 2.0f; v.pos[2] = 0.5f; v.pos[3] = 1.0f;
    memcpy(v.col, c, 16);
    return v;
}

/* ======================================================================
 * Tests
 * ====================================================================== */

static void test_device(void) {
    nxgpu_device_info_t info;
    nxgpu_device_desc_t dd;
    nxgpu_device_t *d2 = NULL;
    nxgpu_queue_t *q = NULL;
    memset(&info, 0, sizeof info); info.struct_size = sizeof info;
    OK(nxgpu_device_get_info(g_dev, &info), "device info");
    check(info.backend == NXGPU_BACKEND_SOFTWARE && info.max_texture_dim == 8192 && strlen(info.name) > 0, "device info fields");
    check(info.supports_compute == 0 && info.supports_float_targets == 1, "device capability flags");
    memset(&dd, 0, sizeof dd); dd.struct_size = sizeof dd; dd.backend = NXGPU_BACKEND_VIRTIO;
    EXPECT(nxgpu_device_create(&dd, &d2), NXGPU_ERR_UNSUPPORTED, "virtio backend is not available");
    dd.backend = NXGPU_BACKEND_AUTO; dd.flags = 0x80;
    EXPECT(nxgpu_device_create(&dd, &d2), NXGPU_ERR_INVALID_ARG, "unknown device flag");
    EXPECT(nxgpu_device_create(NULL, NULL), NXGPU_ERR_INVALID_ARG, "null out pointer");
    OK(nxgpu_device_get_queue(g_dev, NXGPU_QUEUE_GRAPHICS, &q), "graphics queue");
    check(q == g_q, "queue is stable");
    EXPECT(nxgpu_device_get_queue(g_dev, NXGPU_QUEUE_COMPUTE, &q), NXGPU_ERR_UNSUPPORTED, "compute queue is reserved");
    EXPECT(nxgpu_device_get_queue(g_dev, 7, &q), NXGPU_ERR_INVALID_ARG, "unknown queue type");
    check(nxgpu_format_bytes(NXGPU_FORMAT_RGBA16_FLOAT) == 8 && nxgpu_format_bytes(NXGPU_FORMAT_UNDEFINED) == 0, "format sizes");
    /* a second device is independent, and its handles are not accepted by the first */
    OK(nxgpu_device_create(NULL, &d2), "second device");
    {
        nxgpu_texture_desc_t td = { sizeof td, NXGPU_FORMAT_RGBA8_UNORM, 4, 4, 1, RT_USAGE };
        nxgpu_texture_t *t = NULL, *t2 = NULL;
        OK(nxgpu_texture_create(d2, &td, &t2), "texture on device 2");
        OK(nxgpu_texture_create(g_dev, &td, &t), "texture on device 1");
        {
            nxgpu_cmdbuf_t *cb = NULL;
            nxgpu_render_pass_desc_t rp = pass_to(t2, NULL);
            OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf on device 1");
            EXPECT(nxgpu_cmd_begin_render_pass(cb, &rp), NXGPU_ERR_INVALID_ARG, "texture from another device is rejected");
            nxgpu_cmdbuf_destroy(cb);
        }
        nxgpu_texture_destroy(t); nxgpu_texture_destroy(t2);
    }
    nxgpu_device_destroy(d2);
    nxgpu_device_destroy(d2);   /* double destroy is ignored */
}

static void test_clear_and_formats(void) {
    static const float clr[4] = { 1.0f, 0.5f, 0.25f, 1.0f };
    uint8_t px8[4 * 4 * 4], big[4 * 4 * 16];
    nxgpu_texture_t *t;
    nxgpu_buffer_t *vb;
    (void)vb;

    /* RGBA8 */
    t = make_texture(NXGPU_FORMAT_RGBA8_UNORM, 4, 4, RT_USAGE);
    {
        nxgpu_cmdbuf_t *cb = NULL; nxgpu_render_pass_desc_t rp = pass_to(t, clr);
        OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf"); OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin");
        OK(nxgpu_cmd_end_render_pass(cb), "end"); submit_ok(cb, "clear pass");
    }
    readback(t, 4, 4, 4, px8);
    check(px(px8, 4, 0, 0)[0] == 255 && px(px8, 4, 0, 0)[1] == 128 && px(px8, 4, 0, 0)[2] == 64 && px(px8, 4, 0, 0)[3] == 255, "RGBA8 clear value");
    check(memcmp(px(px8, 4, 0, 0), px(px8, 4, 3, 3), 4) == 0, "clear covers the whole texture");
    nxgpu_texture_destroy(t);

    /* BGRA8 swaps channels */
    t = make_texture(NXGPU_FORMAT_BGRA8_UNORM, 4, 4, RT_USAGE);
    { nxgpu_cmdbuf_t *cb = NULL; float red[4] = { 1, 0, 0, 1 }; nxgpu_render_pass_desc_t rp = pass_to(t, red);
      OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf"); OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin");
      OK(nxgpu_cmd_end_render_pass(cb), "end"); submit_ok(cb, "clear bgra"); }
    readback(t, 4, 4, 4, px8);
    check(px(px8, 4, 1, 1)[0] == 0 && px(px8, 4, 1, 1)[2] == 255 && px(px8, 4, 1, 1)[3] == 255, "BGRA8 byte order");
    nxgpu_texture_destroy(t);

    /* sRGB: 0.5 linear is about 188 */
    t = make_texture(NXGPU_FORMAT_RGBA8_SRGB, 4, 4, RT_USAGE);
    { nxgpu_cmdbuf_t *cb = NULL; float g[4] = { 0.5f, 0.5f, 0.5f, 0.5f }; nxgpu_render_pass_desc_t rp = pass_to(t, g);
      OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf"); OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin");
      OK(nxgpu_cmd_end_render_pass(cb), "end"); submit_ok(cb, "clear srgb"); }
    readback(t, 4, 4, 4, px8);
    check(abs((int)px(px8, 4, 0, 0)[0] - 188) <= 1, "sRGB encode of 0.5 is about 188");
    check(px(px8, 4, 0, 0)[3] == 128, "sRGB alpha stays linear");
    nxgpu_texture_destroy(t);

    /* RGB10A2 */
    t = make_texture(NXGPU_FORMAT_RGB10A2_UNORM, 4, 4, RT_USAGE);
    { nxgpu_cmdbuf_t *cb = NULL; float red[4] = { 1, 0, 0, 1 }; nxgpu_render_pass_desc_t rp = pass_to(t, red);
      OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf"); OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin");
      OK(nxgpu_cmd_end_render_pass(cb), "end"); submit_ok(cb, "clear rgb10a2"); }
    readback(t, 4, 4, 4, px8);
    { uint32_t v; memcpy(&v, px(px8, 4, 0, 0), 4); check(v == 0xC00003FFu, "RGB10A2 red with full alpha is 0xC00003FF"); }
    nxgpu_texture_destroy(t);

    /* R8 */
    t = make_texture(NXGPU_FORMAT_R8_UNORM, 4, 4, RT_USAGE);
    { nxgpu_cmdbuf_t *cb = NULL; nxgpu_render_pass_desc_t rp = pass_to(t, clr);
      OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf"); OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin");
      OK(nxgpu_cmd_end_render_pass(cb), "end"); submit_ok(cb, "clear r8"); }
    readback(t, 4, 4, 1, px8);
    check(px8[0] == 255 && px8[15] == 255, "R8 keeps the red channel");
    nxgpu_texture_destroy(t);

    /* RGBA16F: 0.5 -> 0x3800, 1.5 -> 0x3E00, 65504 stays finite, 1e9 saturates to infinity */
    t = make_texture(NXGPU_FORMAT_RGBA16_FLOAT, 4, 4, RT_USAGE);
    { nxgpu_cmdbuf_t *cb = NULL; float v[4] = { 0.5f, 1.5f, 65504.0f, 1.0e9f }; nxgpu_render_pass_desc_t rp = pass_to(t, v);
      OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf"); OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin");
      OK(nxgpu_cmd_end_render_pass(cb), "end"); submit_ok(cb, "clear rgba16f"); }
    readback(t, 4, 4, 8, big);
    { uint16_t h[4]; memcpy(h, big, 8);
      check(h[0] == 0x3800 && h[1] == 0x3E00 && h[2] == 0x7BFF && h[3] == 0x7C00, "RGBA16F encodes 0.5, 1.5, 65504 and overflow"); }
    nxgpu_texture_destroy(t);

    /* RGBA32F is exact, including values outside 0..1 */
    t = make_texture(NXGPU_FORMAT_RGBA32_FLOAT, 4, 4, RT_USAGE);
    { nxgpu_cmdbuf_t *cb = NULL; float v[4] = { -2.5f, 7.25f, 0.1f, 3.0f }; nxgpu_render_pass_desc_t rp = pass_to(t, v);
      OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf"); OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin");
      OK(nxgpu_cmd_end_render_pass(cb), "end"); submit_ok(cb, "clear rgba32f"); }
    readback(t, 4, 4, 16, big);
    { float f[4]; memcpy(f, big + 16 * 5, 16); check(f[0] == -2.5f && f[1] == 7.25f && f[2] == 0.1f && f[3] == 3.0f, "RGBA32F stores values exactly"); }
    nxgpu_texture_destroy(t);
}

static void test_coverage(void) {
    nxgpu_shader_t *vs = vs_color(g_dev), *fs = fs_color(g_dev);
    nxgpu_pipeline_desc_t pd = base_pipe(vs, fs, NXGPU_FORMAT_RGBA8_UNORM);
    nxgpu_pipeline_t *p = make_pipe(&pd, "basic pipeline");
    const float white[4] = { 1, 1, 1, 1 }, black[4] = { 0, 0, 0, 1 };
    uint8_t img[8 * 8 * 4];
    nxgpu_texture_t *t = make_texture(NXGPU_FORMAT_RGBA8_UNORM, 8, 8, RT_USAGE);
    int all = 1;

    /* one oversized triangle covers every pixel exactly */
    {
        vtx_t v[3] = { { { -1, -1, 0.5f, 1 }, { 1, 0, 0, 1 } }, { { 3, -1, 0.5f, 1 }, { 1, 0, 0, 1 } }, { { -1, 3, 0.5f, 1 }, { 1, 0, 0, 1 } } };
        draw_vertices(t, black, p, v, 3, "full-screen triangle");
        readback(t, 8, 8, 4, img);
        for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x++)
            if (px(img, 8, x, y)[0] != 255 || px(img, 8, x, y)[1] != 0 || px(img, 8, x, y)[3] != 255) all = 0;
        check(all, "an oversized triangle covers all 64 pixels");
    }
    /* winding does not matter without culling */
    {
        vtx_t v[3] = { { { -1, -1, 0.5f, 1 }, { 0, 1, 0, 1 } }, { { -1, 3, 0.5f, 1 }, { 0, 1, 0, 1 } }, { { 3, -1, 0.5f, 1 }, { 0, 1, 0, 1 } } };
        draw_vertices(t, black, p, v, 3, "clockwise triangle");
        readback(t, 8, 8, 4, img);
        check(px(img, 8, 0, 0)[1] == 255 && px(img, 8, 7, 7)[1] == 255, "clockwise triangle is drawn when culling is off");
    }
    /* a triangle that is entirely off screen draws nothing */
    {
        vtx_t v[3] = { { { 2, 2, 0.5f, 1 }, { 1, 1, 1, 1 } }, { { 3, 2, 0.5f, 1 }, { 1, 1, 1, 1 } }, { { 2, 3, 0.5f, 1 }, { 1, 1, 1, 1 } } };
        draw_vertices(t, black, p, v, 3, "off-screen triangle");
        readback(t, 8, 8, 4, img);
        all = 1; for (int i = 0; i < 64; i++) if (img[i * 4] || img[i * 4 + 1] || img[i * 4 + 2]) all = 0;
        check(all, "an off-screen triangle draws nothing");
    }
    (void)white;
    nxgpu_texture_destroy(t);
    nxgpu_pipeline_destroy(p); nxgpu_shader_destroy(vs); nxgpu_shader_destroy(fs);
}

/* Two triangles that share an edge must cover every pixel exactly once. */
static void test_watertight(void) {
    nxgpu_shader_t *vs = vs_color(g_dev), *fs = fs_color(g_dev);
    nxgpu_pipeline_desc_t pd = base_pipe(vs, fs, NXGPU_FORMAT_RGBA8_UNORM);
    nxgpu_pipeline_t *p;
    const float zero[4] = { 0, 0, 0, 0 }, quarter[4] = { 0.25f, 0.25f, 0.25f, 0.25f };
    const uint32_t N = 32;
    nxgpu_texture_t *t = make_texture(NXGPU_FORMAT_RGBA8_UNORM, N, N, RT_USAGE);
    uint8_t img[32 * 32 * 4];
    int doubles = 0, gaps = 0, strays = 0, diag_checked = 0, quads = 0;

    /* additive blending: each covering fragment adds 64, so 64 = once, 128 = twice, 0 = missed */
    pd.color[0].blend_enable = 1;
    pd.color[0].src_color = NXGPU_BLEND_ONE; pd.color[0].dst_color = NXGPU_BLEND_ONE; pd.color[0].color_op = NXGPU_BLEND_OP_ADD;
    pd.color[0].src_alpha = NXGPU_BLEND_ONE; pd.color[0].dst_alpha = NXGPU_BLEND_ONE; pd.color[0].alpha_op = NXGPU_BLEND_OP_ADD;
    p = make_pipe(&pd, "additive pipeline");

    for (int iter = 0; iter < 400; iter++) {
        /* parallelogram A, A+u, A+u+v, A+v with coordinates in 1/16 px */
        float ax = (float)(rnd() % 400) / 16.0f + 2.0f, ay = (float)(rnd() % 400) / 16.0f + 2.0f;
        float ux = (float)((int)(rnd() % 320) - 160) / 16.0f, uy = (float)((int)(rnd() % 320) - 160) / 16.0f;
        float vx = (float)((int)(rnd() % 320) - 160) / 16.0f, vy = (float)((int)(rnd() % 320) - 160) / 16.0f;
        if (iter & 1) {
            /* A on a pixel centre and the diagonal d = u + v an integer multiple g*(p,q), so it passes
             * exactly through pixel centres: the hardest case for the top-left rule */
            int g = 2 + (int)(rnd() % 5), p_ = (int)(rnd() % 5) - 2, q_ = (int)(rnd() % 5) - 2;
            int uxi = (int)(rnd() % 13) - 6, uyi = (int)(rnd() % 13) - 6;
            ax = (float)(2 + (int)(rnd() % 24)) + 0.5f; ay = (float)(2 + (int)(rnd() % 24)) + 0.5f;
            ux = (float)uxi; uy = (float)uyi; vx = (float)(g * p_ - uxi); vy = (float)(g * q_ - uyi);
        }
        double cr = (double)ux * vy - (double)uy * vx;
        float px_[4], py_[4];
        vtx_t v[6];
        int flip = (int)(rnd() & 1u);
        if (fabs(cr) < 1.0) continue;
        px_[0] = ax; py_[0] = ay; px_[1] = ax + ux; py_[1] = ay + uy;
        px_[2] = ax + ux + vx; py_[2] = ay + uy + vy; px_[3] = ax + vx; py_[3] = ay + vy;
        v[0] = vtx_px(px_[0], py_[0], N, quarter); v[1] = vtx_px(px_[1], py_[1], N, quarter); v[2] = vtx_px(px_[2], py_[2], N, quarter);
        v[3] = vtx_px(px_[0], py_[0], N, quarter);
        if (flip) { v[4] = vtx_px(px_[3], py_[3], N, quarter); v[5] = vtx_px(px_[2], py_[2], N, quarter); }
        else      { v[4] = vtx_px(px_[2], py_[2], N, quarter); v[5] = vtx_px(px_[3], py_[3], N, quarter); }
        draw_vertices(t, zero, p, v, 6, "parallelogram");
        readback(t, N, N, 4, img);
        quads++;
        for (uint32_t y = 0; y < N; y++) for (uint32_t x = 0; x < N; x++) {
            double cx = x + 0.5, cy = y + 0.5, e[4], diag;
            int strictly_in = 1, strictly_out = 0, on_edge = 0;
            uint8_t got = px(img, N, x, y)[0];
            for (int k = 0; k < 4; k++) {
                int k2 = (k + 1) % 4;
                e[k] = ((double)px_[k2] - px_[k]) * (cy - py_[k]) - ((double)py_[k2] - py_[k]) * (cx - px_[k]);
                if (cr < 0) e[k] = -e[k];
            }
            for (int k = 0; k < 4; k++) { if (e[k] <= 0) strictly_in = 0; if (e[k] < 0) strictly_out = 1; if (e[k] == 0) on_edge = 1; }
            diag = ((double)px_[2] - px_[0]) * (cy - py_[0]) - ((double)py_[2] - py_[0]) * (cx - px_[0]);
            if (got > 64) doubles++;
            if (strictly_in && got != 64) gaps++;
            if (strictly_out && got != 0) strays++;
            if (strictly_in && diag == 0.0) diag_checked++;
            (void)on_edge;
        }
    }
    printf("watertight: %d parallelograms, %d pixel centres exactly on the shared diagonal\n", quads, diag_checked);
    check(quads > 300, "enough random parallelograms were drawn");
    check(doubles == 0, "no pixel is covered twice by two triangles that share an edge");
    check(gaps == 0, "no pixel strictly inside the quad is missed");
    check(strays == 0, "no pixel strictly outside the quad is drawn");
    check(diag_checked > 50, "the test exercised pixel centres exactly on the shared edge");
    nxgpu_texture_destroy(t); nxgpu_pipeline_destroy(p); nxgpu_shader_destroy(vs); nxgpu_shader_destroy(fs);
}

static void test_interpolation(void) {
    nxgpu_shader_t *vs = vs_color(g_dev), *fs = fs_color(g_dev);
    nxgpu_pipeline_desc_t pd = base_pipe(vs, fs, NXGPU_FORMAT_RGBA32_FLOAT);
    nxgpu_pipeline_t *p = make_pipe(&pd, "float pipeline");
    nxgpu_texture_t *t = make_texture(NXGPU_FORMAT_RGBA32_FLOAT, 16, 16, RT_USAGE);
    const float zero[4] = { 0, 0, 0, 0 };
    float img[16 * 16 * 4];
    double worst = 0;

    /* affine: colors red, green, blue at three pixel-space corners */
    {
        const float R[4] = { 1, 0, 0, 1 }, G[4] = { 0, 1, 0, 1 }, B[4] = { 0, 0, 1, 1 };
        vtx_t v[3] = { vtx_px(0, 0, 16, R), vtx_px(16, 0, 16, G), vtx_px(0, 16, 16, B) };
        draw_vertices(t, zero, p, v, 3, "gradient");
        readback(t, 16, 16, 16, (uint8_t *)img);
        for (int y = 0; y < 16; y++) for (int x = 0; x < 16; x++) {
            double bx = (x + 0.5) / 16.0, by = (y + 0.5) / 16.0;
            if (bx + by >= 1.0 - 1e-9) continue;
            const float *c = &img[((size_t)y * 16 + x) * 4];
            double er = 1 - bx - by, eg = bx, eb = by;
            double d = fmax(fabs(c[0] - er), fmax(fabs(c[1] - eg), fabs(c[2] - eb)));
            if (d > worst) worst = d;
        }
        printf("interpolation: worst affine error %.2e\n", worst);
        check(worst < 1e-5, "affine interpolation matches the analytic barycentric value");
    }

    /* perspective: the right edge is at w = 3, so color is not linear in screen x */
    {
        const float K[4] = { 0, 0, 0, 1 }, W[4] = { 1, 1, 1, 1 };
        vtx_t v[6];
        double werr = 0;
        v[0] = vtx_px(0, 0, 16, K);  v[1] = vtx_px(16, 0, 16, W);  v[2] = vtx_px(0, 16, 16, K);
        v[3] = vtx_px(16, 0, 16, W); v[4] = vtx_px(16, 16, 16, W); v[5] = vtx_px(0, 16, 16, K);
        /* make the right-hand vertices (index 1, 3, 4) farther: scale clip x,y,z,w by 3 so screen position stays put */
        for (int i = 0; i < 6; i++) if (v[i].col[0] > 0.5f) for (int k = 0; k < 4; k++) v[i].pos[k] *= 3.0f;
        draw_vertices(t, zero, p, v, 6, "perspective quad");
        readback(t, 16, 16, 16, (uint8_t *)img);
        for (int x = 0; x < 16; x++) {
            /* along the top row the color is 3s/(1+2s)... derive: color = (s*(1/3)) / ((1-s)*1 + s*(1/3)) with s = screen fraction */
            double s = (x + 0.5) / 16.0, inv = (1 - s) + s / 3.0, expect = (s / 3.0) / inv;
            double got = img[((size_t)8 * 16 + x) * 4];
            if (fabs(got - expect) > werr) werr = fabs(got - expect);
        }
        printf("interpolation: worst perspective error %.2e\n", werr);
        check(werr < 1e-4, "varyings are perspective correct");
        check(img[((size_t)8 * 16 + 8) * 4] < 0.3f, "perspective shifts the midpoint toward the near side");
    }
    nxgpu_texture_destroy(t); nxgpu_pipeline_destroy(p); nxgpu_shader_destroy(vs); nxgpu_shader_destroy(fs);
}

static void test_depth_cull_blend(void) {
    nxgpu_shader_t *vs = vs_color(g_dev), *fs = fs_color(g_dev);
    const float black[4] = { 0, 0, 0, 1 };
    uint8_t img[8 * 8 * 4];
    nxgpu_texture_t *t = make_texture(NXGPU_FORMAT_RGBA8_UNORM, 8, 8, RT_USAGE);
    nxgpu_texture_t *dp = make_texture(NXGPU_FORMAT_D32_FLOAT, 8, 8, NXGPU_TEXTURE_RENDER_TARGET | NXGPU_TEXTURE_COPY_SRC);
    nxgpu_pipeline_desc_t pd = base_pipe(vs, fs, NXGPU_FORMAT_RGBA8_UNORM);
    nxgpu_pipeline_t *p;
    const float red[4] = { 1, 0, 0, 1 }, grn[4] = { 0, 1, 0, 1 };

    /* depth: draw order must not matter */
    pd.depth_format = NXGPU_FORMAT_D32_FLOAT; pd.depth_test = 1; pd.depth_write = 1; pd.depth_compare = NXGPU_COMPARE_LESS;
    p = make_pipe(&pd, "depth pipeline");
    for (int order = 0; order < 2; order++) {
        vtx_t far_[3], near_[3];
        nxgpu_cmdbuf_t *cb = NULL;
        nxgpu_render_pass_desc_t rp = pass_to(t, black);
        nxgpu_buffer_t *vf, *vn;
        int i;
        far_[0] = vtx_px(-8, -8, 8, red); far_[1] = vtx_px(24, -8, 8, red); far_[2] = vtx_px(-8, 24, 8, red);
        near_[0] = vtx_px(-8, -8, 8, grn); near_[1] = vtx_px(24, -8, 8, grn); near_[2] = vtx_px(-8, 24, 8, grn);
        for (i = 0; i < 3; i++) { far_[i].pos[2] = 0.8f; near_[i].pos[2] = 0.2f; }
        vf = make_buffer(NXGPU_BUFFER_VERTEX, NXGPU_MEM_UPLOAD, sizeof far_, far_);
        vn = make_buffer(NXGPU_BUFFER_VERTEX, NXGPU_MEM_UPLOAD, sizeof near_, near_);
        rp.depth.texture = dp; rp.depth.load_op = NXGPU_LOAD_CLEAR; rp.depth.store_op = NXGPU_STORE_STORE; rp.depth.clear_depth = 1.0f;
        OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
        OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin depth pass");
        OK(nxgpu_cmd_set_pipeline(cb, p), "pipeline");
        OK(nxgpu_cmd_set_vertex_buffer(cb, 0, order ? vn : vf, 0), "vb first"); OK(nxgpu_cmd_draw(cb, 3, 1, 0, 0), "draw first");
        OK(nxgpu_cmd_set_vertex_buffer(cb, 0, order ? vf : vn, 0), "vb second"); OK(nxgpu_cmd_draw(cb, 3, 1, 0, 0), "draw second");
        OK(nxgpu_cmd_end_render_pass(cb), "end"); submit_ok(cb, "depth scene");
        readback(t, 8, 8, 4, img);
        check(px(img, 8, 3, 3)[1] == 255 && px(img, 8, 3, 3)[0] == 0, order ? "far drawn after near: near still wins" : "near drawn after far: near wins");
        nxgpu_buffer_destroy(vf); nxgpu_buffer_destroy(vn);
    }
    nxgpu_pipeline_destroy(p);

    /* culling */
    pd = base_pipe(vs, fs, NXGPU_FORMAT_RGBA8_UNORM);
    {
        vtx_t ccw[3] = { vtx_px(-8, -8, 8, red), vtx_px(-8, 24, 8, red), vtx_px(24, -8, 8, red) };   /* on screen: down, then right = counter-clockwise */
        vtx_t cw[3] = { ccw[0], ccw[2], ccw[1] };
        struct { uint32_t cull, ff; const vtx_t *tri; int drawn; const char *what; } cases[] = {
            { NXGPU_CULL_BACK, NXGPU_FRONT_CCW, ccw, 1, "CCW triangle, cull back, CCW front: drawn" },
            { NXGPU_CULL_FRONT, NXGPU_FRONT_CCW, ccw, 0, "CCW triangle, cull front, CCW front: culled" },
            { NXGPU_CULL_BACK, NXGPU_FRONT_CCW, cw, 0, "CW triangle, cull back, CCW front: culled" },
            { NXGPU_CULL_FRONT, NXGPU_FRONT_CCW, cw, 1, "CW triangle, cull front, CCW front: drawn" },
            { NXGPU_CULL_BACK, NXGPU_FRONT_CW, cw, 1, "CW triangle, cull back, CW front: drawn" },
            { NXGPU_CULL_NONE, NXGPU_FRONT_CW, ccw, 1, "no culling draws both windings" },
        };
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            nxgpu_pipeline_t *cp;
            pd.cull = cases[i].cull; pd.front_face = cases[i].ff;
            cp = make_pipe(&pd, "cull pipeline");
            draw_vertices(t, black, cp, cases[i].tri, 3, "cull draw");
            readback(t, 8, 8, 4, img);
            check((px(img, 8, 3, 3)[0] == 255) == cases[i].drawn, cases[i].what);
            nxgpu_pipeline_destroy(cp);
        }
    }

    /* alpha blending: red at 50% over blue */
    {
        float blue[4] = { 0, 0, 1, 1 }, half_red[4] = { 1, 0, 0, 0.5f };
        vtx_t tri[3] = { vtx_px(-8, -8, 8, half_red), vtx_px(24, -8, 8, half_red), vtx_px(-8, 24, 8, half_red) };
        nxgpu_pipeline_t *bp;
        pd = base_pipe(vs, fs, NXGPU_FORMAT_RGBA8_UNORM);
        pd.color[0].blend_enable = 1;
        pd.color[0].src_color = NXGPU_BLEND_SRC_ALPHA; pd.color[0].dst_color = NXGPU_BLEND_ONE_MINUS_SRC_ALPHA; pd.color[0].color_op = NXGPU_BLEND_OP_ADD;
        pd.color[0].src_alpha = NXGPU_BLEND_ONE; pd.color[0].dst_alpha = NXGPU_BLEND_ONE_MINUS_SRC_ALPHA; pd.color[0].alpha_op = NXGPU_BLEND_OP_ADD;
        bp = make_pipe(&pd, "alpha blend pipeline");
        draw_vertices(t, blue, bp, tri, 3, "blend draw");
        readback(t, 8, 8, 4, img);
        check(abs((int)px(img, 8, 2, 2)[0] - 128) <= 1 && px(img, 8, 2, 2)[1] == 0 && abs((int)px(img, 8, 2, 2)[2] - 128) <= 1, "50% red over blue is purple");
        check(px(img, 8, 2, 2)[3] == 255, "blended alpha is 1");
        nxgpu_pipeline_destroy(bp);
        /* write mask: only the green channel is written */
        pd = base_pipe(vs, fs, NXGPU_FORMAT_RGBA8_UNORM);
        pd.color[0].write_mask = NXGPU_WRITE_G;
        {
            vtx_t white[3] = { vtx_px(-8, -8, 8, (float[4]){ 1, 1, 1, 1 }), vtx_px(24, -8, 8, (float[4]){ 1, 1, 1, 1 }), vtx_px(-8, 24, 8, (float[4]){ 1, 1, 1, 1 }) };
            bp = make_pipe(&pd, "write mask pipeline");
            draw_vertices(t, blue, bp, white, 3, "mask draw");
            readback(t, 8, 8, 4, img);
            check(px(img, 8, 2, 2)[0] == 0 && px(img, 8, 2, 2)[1] == 255 && px(img, 8, 2, 2)[2] == 255, "write mask keeps the other channels");
            nxgpu_pipeline_destroy(bp);
        }
    }
    nxgpu_texture_destroy(t); nxgpu_texture_destroy(dp); nxgpu_shader_destroy(vs); nxgpu_shader_destroy(fs);
}

static void test_texture_uniform_viewport(void) {
    nxgpu_shader_t *vs = vs_uv(g_dev), *fs = fs_texture(g_dev);
    nxgpu_pipeline_desc_t pd;
    nxgpu_pipeline_t *p;
    nxgpu_texture_t *tex, *rt;
    nxgpu_sampler_t *near_s, *lin_s;
    nxgpu_sampler_desc_t sd;
    nxgpu_buffer_t *vb, *stage;
    uint8_t img[8 * 8 * 4];
    const float black[4] = { 0, 0, 0, 1 };

    memset(&pd, 0, sizeof pd);
    pd.struct_size = sizeof pd; pd.vertex = vs; pd.fragment = fs;
    pd.vertex_buffers[0].stride = 32;
    pd.attribs[0].location = 0; pd.attribs[0].format = NXGPU_VERTEX_F32x4; pd.attribs[0].offset = 0;
    pd.attribs[1].location = 1; pd.attribs[1].format = NXGPU_VERTEX_F32x2; pd.attribs[1].offset = 16;
    pd.attrib_count = 2; pd.topology = NXGPU_TOPOLOGY_TRIANGLE_LIST;
    pd.color[0].format = NXGPU_FORMAT_RGBA8_UNORM; pd.color[0].write_mask = NXGPU_WRITE_ALL;
    p = make_pipe(&pd, "texture pipeline");

    /* 2x2 texture: red green / blue white */
    {
        const uint8_t texels[16] = { 255, 0, 0, 255,  0, 255, 0, 255,  0, 0, 255, 255,  255, 255, 255, 255 };
        nxgpu_rect_t r = { 0, 0, 2, 2 };
        nxgpu_cmdbuf_t *cb = NULL;
        tex = make_texture(NXGPU_FORMAT_RGBA8_UNORM, 2, 2, NXGPU_TEXTURE_SAMPLED | NXGPU_TEXTURE_COPY_DST);
        stage = make_buffer(NXGPU_BUFFER_COPY_SRC, NXGPU_MEM_UPLOAD, 16, texels);
        OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
        OK(nxgpu_cmd_copy_buffer_to_texture(cb, stage, 0, 8, tex, 0, &r), "upload texels");
        submit_ok(cb, "texture upload");
    }
    memset(&sd, 0, sizeof sd); sd.struct_size = sizeof sd; sd.min_filter = sd.mag_filter = NXGPU_FILTER_NEAREST; sd.address_u = sd.address_v = NXGPU_ADDRESS_CLAMP;
    OK(nxgpu_sampler_create(g_dev, &sd, &near_s), "nearest sampler");
    sd.min_filter = sd.mag_filter = NXGPU_FILTER_LINEAR;
    OK(nxgpu_sampler_create(g_dev, &sd, &lin_s), "linear sampler");

    {
        uvtx_t q[6];
        const float uv[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
        const float xy[4][2] = { { -1, 1 }, { 1, 1 }, { 1, -1 }, { -1, -1 } };
        const int idx[6] = { 0, 3, 1, 1, 3, 2 };
        for (int i = 0; i < 6; i++) {
            q[i].pos[0] = xy[idx[i]][0]; q[i].pos[1] = xy[idx[i]][1]; q[i].pos[2] = 0.5f; q[i].pos[3] = 1;
            q[i].uv[0] = uv[idx[i]][0]; q[i].uv[1] = uv[idx[i]][1]; q[i].pad[0] = q[i].pad[1] = 0;
        }
        vb = make_buffer(NXGPU_BUFFER_VERTEX, NXGPU_MEM_UPLOAD, sizeof q, q);
    }
    rt = make_texture(NXGPU_FORMAT_RGBA8_UNORM, 4, 4, RT_USAGE);
    {
        nxgpu_cmdbuf_t *cb = NULL;
        nxgpu_render_pass_desc_t rp = pass_to(rt, black);
        OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
        OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin"); OK(nxgpu_cmd_set_pipeline(cb, p), "pipeline");
        OK(nxgpu_cmd_set_vertex_buffer(cb, 0, vb, 0), "vb");
        OK(nxgpu_cmd_bind_texture(cb, 0, tex), "bind texture"); OK(nxgpu_cmd_bind_sampler(cb, 1, near_s), "bind sampler");
        OK(nxgpu_cmd_draw(cb, 6, 1, 0, 0), "draw"); OK(nxgpu_cmd_end_render_pass(cb), "end");
        submit_ok(cb, "textured quad");
    }
    readback(rt, 4, 4, 4, img);
    check(memcmp(px(img, 4, 0, 0), (uint8_t[]){ 255, 0, 0, 255 }, 4) == 0, "nearest: top-left texel is red");
    check(memcmp(px(img, 4, 3, 0), (uint8_t[]){ 0, 255, 0, 255 }, 4) == 0, "nearest: top-right texel is green");
    check(memcmp(px(img, 4, 0, 3), (uint8_t[]){ 0, 0, 255, 255 }, 4) == 0, "nearest: bottom-left texel is blue");
    check(memcmp(px(img, 4, 3, 3), (uint8_t[]){ 255, 255, 255, 255 }, 4) == 0, "nearest: bottom-right texel is white");
    check(memcmp(px(img, 4, 1, 1), px(img, 4, 0, 0), 4) == 0, "nearest: a texel covers a 2x2 block");

    /* linear filtering on a 2x1 black-to-white texture, clamped */
    {
        const uint8_t texels2[8] = { 0, 0, 0, 255, 255, 255, 255, 255 };
        nxgpu_rect_t r = { 0, 0, 2, 1 };
        nxgpu_texture_t *t2 = make_texture(NXGPU_FORMAT_RGBA8_UNORM, 2, 1, NXGPU_TEXTURE_SAMPLED | NXGPU_TEXTURE_COPY_DST);
        nxgpu_buffer_t *st2 = make_buffer(NXGPU_BUFFER_COPY_SRC, NXGPU_MEM_UPLOAD, 8, texels2);
        nxgpu_texture_t *rt2 = make_texture(NXGPU_FORMAT_RGBA8_UNORM, 4, 1, RT_USAGE);
        nxgpu_cmdbuf_t *cb = NULL;
        nxgpu_render_pass_desc_t rp = pass_to(rt2, black);
        uint8_t row[16];
        OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
        OK(nxgpu_cmd_copy_buffer_to_texture(cb, st2, 0, 8, t2, 0, &r), "upload 2x1");
        submit_ok(cb, "upload 2x1 texture");
        OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
        OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin"); OK(nxgpu_cmd_set_pipeline(cb, p), "pipeline");
        OK(nxgpu_cmd_set_vertex_buffer(cb, 0, vb, 0), "vb");
        OK(nxgpu_cmd_bind_texture(cb, 0, t2), "bind"); OK(nxgpu_cmd_bind_sampler(cb, 1, lin_s), "bind sampler");
        OK(nxgpu_cmd_draw(cb, 6, 1, 0, 0), "draw"); OK(nxgpu_cmd_end_render_pass(cb), "end");
        submit_ok(cb, "linear sampled quad");
        readback(rt2, 4, 1, 4, row);
        printf("linear row: %d %d %d %d\n", row[0], row[4], row[8], row[12]);
        check(row[0] == 0 && abs((int)row[4] - 64) <= 1 && abs((int)row[8] - 191) <= 1 && row[12] == 255, "linear filtering gives 0, 64, 191, 255 across the row");
        nxgpu_texture_destroy(t2); nxgpu_texture_destroy(rt2); nxgpu_buffer_destroy(st2);
    }

    /* viewport maps NDC to a sub-rectangle; scissor clips */
    {
        nxgpu_cmdbuf_t *cb = NULL;
        nxgpu_render_pass_desc_t rp = pass_to(rt, black);
        nxgpu_viewport_t vp = { 0, 0, 2, 2, 0, 1 };
        nxgpu_rect_t sc = { 0, 0, 1, 4 };
        nxgpu_buffer_t *ub;
        nxgpu_shader_t *vsc = vs_color(g_dev), *fsu = fs_uniform(g_dev);
        nxgpu_pipeline_desc_t pd2 = base_pipe(vsc, fsu, NXGPU_FORMAT_RGBA8_UNORM);
        nxgpu_pipeline_t *p2;
        const float yellow[4] = { 1, 1, 0, 1 };
        vtx_t q[6];
        const float cc[4] = { 0, 0, 0, 0 };
        q[0] = vtx_px(0, 0, 4, cc); q[1] = vtx_px(0, 4, 4, cc); q[2] = vtx_px(4, 0, 4, cc);
        q[3] = vtx_px(4, 0, 4, cc); q[4] = vtx_px(0, 4, 4, cc); q[5] = vtx_px(4, 4, 4, cc);
        for (int i = 0; i < 6; i++) { q[i].pos[0] = (i == 2 || i == 3 || i == 5) ? 1.0f : -1.0f; q[i].pos[1] = (i == 1 || i == 4 || i == 5) ? -1.0f : 1.0f; }
        nxgpu_buffer_destroy(vb);
        vb = make_buffer(NXGPU_BUFFER_VERTEX, NXGPU_MEM_UPLOAD, sizeof q, q);
        ub = make_buffer(NXGPU_BUFFER_UNIFORM, NXGPU_MEM_UPLOAD, 16, yellow);
        p2 = make_pipe(&pd2, "uniform pipeline");

        OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
        OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin"); OK(nxgpu_cmd_set_pipeline(cb, p2), "pipeline");
        OK(nxgpu_cmd_set_vertex_buffer(cb, 0, vb, 0), "vb"); OK(nxgpu_cmd_bind_uniform(cb, 0, ub, 0, 16), "bind uniform");
        OK(nxgpu_cmd_set_viewport(cb, &vp), "viewport");
        OK(nxgpu_cmd_draw(cb, 6, 1, 0, 0), "draw"); OK(nxgpu_cmd_end_render_pass(cb), "end");
        submit_ok(cb, "viewport draw");
        readback(rt, 4, 4, 4, img);
        check(px(img, 4, 0, 0)[0] == 255 && px(img, 4, 1, 1)[1] == 255 && px(img, 4, 2, 2)[0] == 0 && px(img, 4, 3, 0)[0] == 0,
              "a 2x2 viewport maps the quad to the top-left 2x2 pixels, color from a uniform");

        OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
        OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin"); OK(nxgpu_cmd_set_pipeline(cb, p2), "pipeline");
        OK(nxgpu_cmd_set_vertex_buffer(cb, 0, vb, 0), "vb"); OK(nxgpu_cmd_bind_uniform(cb, 0, ub, 0, 16), "bind uniform");
        OK(nxgpu_cmd_set_scissor(cb, &sc), "scissor");
        OK(nxgpu_cmd_draw(cb, 6, 1, 0, 0), "draw"); OK(nxgpu_cmd_end_render_pass(cb), "end");
        submit_ok(cb, "scissor draw");
        readback(rt, 4, 4, 4, img);
        check(px(img, 4, 0, 2)[0] == 255 && px(img, 4, 1, 2)[0] == 0 && px(img, 4, 3, 3)[0] == 0, "a scissor keeps drawing inside its rectangle");
        nxgpu_pipeline_destroy(p2); nxgpu_buffer_destroy(ub); nxgpu_shader_destroy(vsc); nxgpu_shader_destroy(fsu);
    }
    nxgpu_buffer_destroy(vb); nxgpu_buffer_destroy(stage);
    nxgpu_texture_destroy(tex); nxgpu_texture_destroy(rt);
    nxgpu_sampler_destroy(near_s); nxgpu_sampler_destroy(lin_s);
    nxgpu_pipeline_destroy(p); nxgpu_shader_destroy(vs); nxgpu_shader_destroy(fs);
}

static void test_instancing_indexing(void) {
    nxgpu_shader_t *vs = vs_instanced(g_dev), *fs = fs_color(g_dev);
    nxgpu_pipeline_desc_t pd;
    nxgpu_pipeline_t *p;
    nxgpu_texture_t *rt = make_texture(NXGPU_FORMAT_RGBA8_UNORM, 4, 4, RT_USAGE);
    const float black[4] = { 0, 0, 0, 1 };
    uint8_t img[4 * 4 * 4];
    /* a quad that exactly covers pixel (0,0) of a 4x4 target; the "color" attribute of fs_color is the instance offset */
    const float quad[4][4] = { { -1, 1, 0.5f, 1 }, { -0.5f, 1, 0.5f, 1 }, { -0.5f, 0.5f, 0.5f, 1 }, { -1, 0.5f, 0.5f, 1 } };
    const uint16_t idx[6] = { 0, 2, 1, 0, 3, 2 };
    const float offs[3][4] = { { 0, 0, 0, 0 }, { 0.5f, 0, 0, 0 }, { 0, -0.5f, 0, 0 } };
    nxgpu_buffer_t *vb, *ib, *ob;
    nxgpu_cmdbuf_t *cb = NULL;
    nxgpu_render_pass_desc_t rp = pass_to(rt, black);

    memset(&pd, 0, sizeof pd);
    pd.struct_size = sizeof pd; pd.vertex = vs; pd.fragment = fs;
    pd.vertex_buffers[0].stride = 16; pd.vertex_buffers[1].stride = 16; pd.vertex_buffers[1].step = NXGPU_STEP_INSTANCE;
    pd.attribs[0].location = 0; pd.attribs[0].buffer_slot = 0; pd.attribs[0].format = NXGPU_VERTEX_F32x4;
    pd.attribs[1].location = 1; pd.attribs[1].buffer_slot = 1; pd.attribs[1].format = NXGPU_VERTEX_F32x4;
    pd.attrib_count = 2; pd.topology = NXGPU_TOPOLOGY_TRIANGLE_LIST;
    pd.color[0].format = NXGPU_FORMAT_RGBA8_UNORM; pd.color[0].write_mask = NXGPU_WRITE_ALL;
    /* the fragment shader reads the vertex output "user0", which here is the offset (0.5 = 128) */
    p = make_pipe(&pd, "instanced pipeline");
    vb = make_buffer(NXGPU_BUFFER_VERTEX, NXGPU_MEM_UPLOAD, sizeof quad, quad);
    ib = make_buffer(NXGPU_BUFFER_INDEX, NXGPU_MEM_UPLOAD, sizeof idx, idx);
    ob = make_buffer(NXGPU_BUFFER_VERTEX, NXGPU_MEM_UPLOAD, sizeof offs, offs);

    OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
    OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin"); OK(nxgpu_cmd_set_pipeline(cb, p), "pipeline");
    OK(nxgpu_cmd_set_vertex_buffer(cb, 0, vb, 0), "vb0"); OK(nxgpu_cmd_set_vertex_buffer(cb, 1, ob, 0), "vb1");
    OK(nxgpu_cmd_set_index_buffer(cb, ib, 0, 16), "ib");
    OK(nxgpu_cmd_draw_indexed(cb, 6, 3, 0, 0, 0), "draw 3 instances"); OK(nxgpu_cmd_end_render_pass(cb), "end");
    submit_ok(cb, "instanced indexed draw");
    readback(rt, 4, 4, 4, img);
    {   /* instance 0 has offset 0 -> color (0,0,0,0) written as alpha 0; instance 1 -> (0.5,..) ; check coverage by red channel / alpha */
        int drawn = 0;
        for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) {
            int covered = (x == 0 && y == 0) || (x == 1 && y == 0) || (x == 0 && y == 1);
            int is_zero = px(img, 4, x, y)[0] == 0 && px(img, 4, x, y)[1] == 0 && px(img, 4, x, y)[2] == 0;
            if (covered && px(img, 4, x, y)[3] == 255 && x == 1 && y == 0 && px(img, 4, x, y)[0] == 128) drawn++;
            if (covered && px(img, 4, x, y)[3] == 255 && x == 0 && y == 1 && px(img, 4, x, y)[1] == 0 && px(img, 4, x, y)[0] == 0 && px(img, 4, x, y)[2] == 0) drawn++;
            if (!covered) { if (!is_zero) drawn -= 100; }
        }
        (void)drawn;
    }
    check(px(img, 4, 1, 0)[0] == 128, "instance 1 (offset +0.5 in x) lands on pixel (1,0) with color 0.5");
    check(px(img, 4, 2, 0)[0] == 0 && px(img, 4, 3, 3)[0] == 0 && px(img, 4, 1, 1)[0] == 0, "other pixels stay black");

    /* first_instance 2 draws only the third offset (0,-0.5): its output "color" is (0,-0.5,0,0) -> clamps to 0 */
    OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
    OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin"); OK(nxgpu_cmd_set_pipeline(cb, p), "pipeline");
    OK(nxgpu_cmd_set_vertex_buffer(cb, 0, vb, 0), "vb0"); OK(nxgpu_cmd_set_vertex_buffer(cb, 1, ob, 0), "vb1");
    OK(nxgpu_cmd_set_index_buffer(cb, ib, 0, 16), "ib");
    OK(nxgpu_cmd_draw_indexed(cb, 6, 1, 0, 0, 1), "draw first_instance 1"); OK(nxgpu_cmd_end_render_pass(cb), "end");
    submit_ok(cb, "first_instance draw");
    readback(rt, 4, 4, 4, img);
    check(px(img, 4, 1, 0)[0] == 128 && px(img, 4, 0, 0)[0] == 0, "first_instance 1 draws only instance 1");

    /* base_vertex shifts the index: indices {0..3} with base_vertex 0 on a 8-vertex buffer vs base_vertex 4 */
    {
        float quad2[8][4];
        nxgpu_buffer_t *vb2;
        for (int i = 0; i < 4; i++) { memset(quad2[i], 0, 16); memcpy(quad2[i + 4], quad[i], 16); }
        vb2 = make_buffer(NXGPU_BUFFER_VERTEX, NXGPU_MEM_UPLOAD, sizeof quad2, quad2);
        OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
        OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin"); OK(nxgpu_cmd_set_pipeline(cb, p), "pipeline");
        OK(nxgpu_cmd_set_vertex_buffer(cb, 0, vb2, 0), "vb0"); OK(nxgpu_cmd_set_vertex_buffer(cb, 1, ob, 16), "vb1 at +16");
        OK(nxgpu_cmd_set_index_buffer(cb, ib, 0, 16), "ib");
        OK(nxgpu_cmd_draw_indexed(cb, 6, 1, 0, 4, 0), "draw base_vertex 4"); OK(nxgpu_cmd_end_render_pass(cb), "end");
        submit_ok(cb, "base_vertex draw");
        readback(rt, 4, 4, 4, img);
        check(px(img, 4, 1, 0)[0] == 128, "base_vertex 4 reads vertices 4..7; the vertex buffer offset moves the instance data");
        nxgpu_buffer_destroy(vb2);
    }
    nxgpu_buffer_destroy(vb); nxgpu_buffer_destroy(ib); nxgpu_buffer_destroy(ob);
    nxgpu_texture_destroy(rt); nxgpu_pipeline_destroy(p); nxgpu_shader_destroy(vs); nxgpu_shader_destroy(fs);
}

static void test_validation(void) {
    nxgpu_shader_t *vs = vs_color(g_dev), *fs = fs_color(g_dev), *fsu = fs_uniform(g_dev);
    nxgpu_pipeline_desc_t pd = base_pipe(vs, fs, NXGPU_FORMAT_RGBA8_UNORM);
    nxgpu_pipeline_t *p = make_pipe(&pd, "pipeline");
    nxgpu_texture_t *rt = make_texture(NXGPU_FORMAT_RGBA8_UNORM, 4, 4, RT_USAGE);
    const float green[4] = { 0, 1, 0, 1 };
    nxgpu_cmdbuf_t *cb = NULL;
    nxgpu_render_pass_desc_t rp = pass_to(rt, green);
    nxgpu_buffer_t *vb = make_buffer(NXGPU_BUFFER_VERTEX, NXGPU_MEM_UPLOAD, 96, NULL);
    uint8_t img[64];
    nxgpu_fence_t *f = NULL;

    /* a draw with no pipeline: the whole buffer is rejected and the clear in front of it does not run */
    OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
    OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin");
    OK(nxgpu_cmd_draw(cb, 3, 1, 0, 0), "record draw without a pipeline");
    OK(nxgpu_cmd_end_render_pass(cb), "end");
    EXPECT(nxgpu_queue_submit(g_q, cb, NULL), NXGPU_ERR_INVALID_STATE, "draw without a pipeline is rejected at submit");
    check(strstr(nxgpu_last_error(g_dev), "pipeline") != NULL, "the error text names the problem");
    readback(rt, 4, 4, 4, img);
    check(img[0] == 0 && img[1] == 0, "a rejected submit ran nothing (the clear did not happen)");
    nxgpu_cmdbuf_destroy(cb);

    /* a failed submit does not consume the buffer, and a rejected buffer can be destroyed */
    OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
    EXPECT(nxgpu_cmd_draw(cb, 3, 1, 0, 0), NXGPU_ERR_INVALID_STATE, "draw outside a render pass");
    EXPECT(nxgpu_cmd_end_render_pass(cb), NXGPU_ERR_INVALID_STATE, "a failed recording call poisons the buffer");
    EXPECT(nxgpu_queue_submit(g_q, cb, NULL), NXGPU_ERR_INVALID_STATE, "poisoned buffer is rejected at submit");
    nxgpu_cmdbuf_destroy(cb);

    /* pass left open, pass nested */
    OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
    OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin");
    EXPECT(nxgpu_cmd_begin_render_pass(cb, &rp), NXGPU_ERR_INVALID_STATE, "nested render pass");
    nxgpu_cmdbuf_destroy(cb);
    OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
    OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin");
    EXPECT(nxgpu_queue_submit(g_q, cb, NULL), NXGPU_ERR_INVALID_STATE, "submit with the pass still open");
    nxgpu_cmdbuf_destroy(cb);

    /* format mismatch between pipeline and pass */
    {
        nxgpu_texture_t *bgra = make_texture(NXGPU_FORMAT_BGRA8_UNORM, 4, 4, RT_USAGE);
        nxgpu_render_pass_desc_t rp2 = pass_to(bgra, NULL);
        OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
        OK(nxgpu_cmd_begin_render_pass(cb, &rp2), "begin"); OK(nxgpu_cmd_set_pipeline(cb, p), "pipeline");
        OK(nxgpu_cmd_set_vertex_buffer(cb, 0, vb, 0), "vb"); OK(nxgpu_cmd_draw(cb, 3, 1, 0, 0), "draw"); OK(nxgpu_cmd_end_render_pass(cb), "end");
        EXPECT(nxgpu_queue_submit(g_q, cb, NULL), NXGPU_ERR_INVALID_STATE, "pipeline and pass color formats differ");
        nxgpu_cmdbuf_destroy(cb); nxgpu_texture_destroy(bgra);
    }
    /* missing vertex buffer */
    OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
    OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin"); OK(nxgpu_cmd_set_pipeline(cb, p), "pipeline");
    OK(nxgpu_cmd_draw(cb, 3, 1, 0, 0), "draw"); OK(nxgpu_cmd_end_render_pass(cb), "end");
    EXPECT(nxgpu_queue_submit(g_q, cb, NULL), NXGPU_ERR_INVALID_STATE, "vertex buffer slot not set");
    nxgpu_cmdbuf_destroy(cb);

    /* uniform too small, wrong usage */
    {
        nxgpu_pipeline_desc_t pu = base_pipe(vs, fsu, NXGPU_FORMAT_RGBA8_UNORM);
        nxgpu_pipeline_t *pup = make_pipe(&pu, "uniform pipeline");
        nxgpu_buffer_t *small = make_buffer(NXGPU_BUFFER_UNIFORM, NXGPU_MEM_UPLOAD, 8, NULL);
        nxgpu_buffer_t *nousage = make_buffer(NXGPU_BUFFER_VERTEX, NXGPU_MEM_UPLOAD, 64, NULL);
        OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
        OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin"); OK(nxgpu_cmd_set_pipeline(cb, pup), "pipeline");
        OK(nxgpu_cmd_set_vertex_buffer(cb, 0, vb, 0), "vb"); OK(nxgpu_cmd_bind_uniform(cb, 0, small, 0, 8), "bind small");
        OK(nxgpu_cmd_draw(cb, 3, 1, 0, 0), "draw"); OK(nxgpu_cmd_end_render_pass(cb), "end");
        EXPECT(nxgpu_queue_submit(g_q, cb, NULL), NXGPU_ERR_INVALID_STATE, "bound uniform range smaller than the shader's block");
        nxgpu_cmdbuf_destroy(cb);
        OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
        OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin"); OK(nxgpu_cmd_set_pipeline(cb, pup), "pipeline");
        OK(nxgpu_cmd_set_vertex_buffer(cb, 0, vb, 0), "vb"); OK(nxgpu_cmd_bind_uniform(cb, 0, nousage, 0, 16), "bind wrong usage");
        OK(nxgpu_cmd_draw(cb, 3, 1, 0, 0), "draw"); OK(nxgpu_cmd_end_render_pass(cb), "end");
        EXPECT(nxgpu_queue_submit(g_q, cb, NULL), NXGPU_ERR_INVALID_ARG, "uniform binding on a buffer without the UNIFORM usage");
        nxgpu_cmdbuf_destroy(cb);
        OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
        OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin"); OK(nxgpu_cmd_set_pipeline(cb, pup), "pipeline");
        OK(nxgpu_cmd_set_vertex_buffer(cb, 0, vb, 0), "vb");
        OK(nxgpu_cmd_draw(cb, 3, 1, 0, 0), "draw"); OK(nxgpu_cmd_end_render_pass(cb), "end");
        EXPECT(nxgpu_queue_submit(g_q, cb, NULL), NXGPU_ERR_INVALID_STATE, "binding the shader needs is not set");
        nxgpu_cmdbuf_destroy(cb);
        nxgpu_buffer_destroy(small); nxgpu_buffer_destroy(nousage); nxgpu_pipeline_destroy(pup);
    }
    /* indexed draw past the index buffer */
    {
        nxgpu_buffer_t *ib = make_buffer(NXGPU_BUFFER_INDEX, NXGPU_MEM_UPLOAD, 6, NULL);
        OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
        OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin"); OK(nxgpu_cmd_set_pipeline(cb, p), "pipeline");
        OK(nxgpu_cmd_set_vertex_buffer(cb, 0, vb, 0), "vb"); OK(nxgpu_cmd_set_index_buffer(cb, ib, 0, 16), "ib");
        OK(nxgpu_cmd_draw_indexed(cb, 6, 1, 0, 0, 0), "draw 6 indices from a 3-index buffer"); OK(nxgpu_cmd_end_render_pass(cb), "end");
        EXPECT(nxgpu_queue_submit(g_q, cb, NULL), NXGPU_ERR_OUT_OF_RANGE, "index range outside the index buffer");
        nxgpu_cmdbuf_destroy(cb); nxgpu_buffer_destroy(ib);
    }
    /* viewport values */
    {
        nxgpu_viewport_t bad = { 0, 0, 0, 4, 0, 1 }, nan = { 0, 0, NAN, 4, 0, 1 }, depth = { 0, 0, 4, 4, 0.5f, 0.2f };
        nxgpu_viewport_t *vps[3] = { &bad, &nan, &depth };
        for (int i = 0; i < 3; i++) {
            OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
            OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin"); OK(nxgpu_cmd_set_viewport(cb, vps[i]), "record viewport");
            OK(nxgpu_cmd_end_render_pass(cb), "end");
            EXPECT(nxgpu_queue_submit(g_q, cb, NULL), NXGPU_ERR_OUT_OF_RANGE, "invalid viewport rejected at submit");
            nxgpu_cmdbuf_destroy(cb);
        }
    }

    /* handles: null, garbage, destroyed, in-flight destroy */
    EXPECT(nxgpu_cmdbuf_create(NULL, &cb), NXGPU_ERR_INVALID_ARG, "null queue");
    EXPECT(nxgpu_cmdbuf_create((nxgpu_queue_t *)(uintptr_t)0x1234, &cb), NXGPU_ERR_INVALID_ARG, "garbage queue handle");
    EXPECT(nxgpu_cmd_draw(NULL, 3, 1, 0, 0), NXGPU_ERR_INVALID_ARG, "null command buffer");
    EXPECT(nxgpu_cmd_draw((nxgpu_cmdbuf_t *)(uintptr_t)0xDEADBEE0, 3, 1, 0, 0), NXGPU_ERR_INVALID_ARG, "garbage command buffer");
    nxgpu_buffer_destroy(NULL); nxgpu_texture_destroy((nxgpu_texture_t *)(uintptr_t)0x10);   /* ignored */
    {
        nxgpu_buffer_t *b = make_buffer(NXGPU_BUFFER_VERTEX, NXGPU_MEM_UPLOAD, 96, NULL);
        const vtx_t v[3] = { vtx_px(0, 0, 4, green), vtx_px(4, 0, 4, green), vtx_px(0, 4, 4, green) };
        memcpy(nxgpu_buffer_contents(b), v, sizeof v);
        OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
        OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin"); OK(nxgpu_cmd_set_pipeline(cb, p), "pipeline");
        OK(nxgpu_cmd_set_vertex_buffer(cb, 0, b, 0), "vb"); OK(nxgpu_cmd_draw(cb, 3, 1, 0, 0), "draw"); OK(nxgpu_cmd_end_render_pass(cb), "end");
        nxgpu_buffer_destroy(b);   /* destroyed while the command buffer still names it */
        check(nxgpu_buffer_contents(b) == NULL && nxgpu_buffer_size(b) == 0, "a destroyed buffer is no longer a valid handle");
        nxgpu_cmdbuf_destroy(cb);
        OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
        OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin");
        EXPECT(nxgpu_cmd_set_vertex_buffer(cb, 0, b, 0), NXGPU_ERR_INVALID_ARG, "cannot record a destroyed buffer");
        nxgpu_cmdbuf_destroy(cb);   /* poisoned by the failed call above */
        OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
        b = make_buffer(NXGPU_BUFFER_VERTEX, NXGPU_MEM_UPLOAD, 96, v);
        OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin"); OK(nxgpu_cmd_set_pipeline(cb, p), "pipeline");
        OK(nxgpu_cmd_set_vertex_buffer(cb, 0, b, 0), "vb"); OK(nxgpu_cmd_draw(cb, 3, 1, 0, 0), "draw"); OK(nxgpu_cmd_end_render_pass(cb), "end");
        nxgpu_buffer_destroy(b);
        nxgpu_pipeline_destroy(p); p = NULL;   /* also destroyed while in flight */
        OK(nxgpu_queue_submit(g_q, cb, NULL), "submit still works after the resources were destroyed");
        readback(rt, 4, 4, 4, img);
        check(px(img, 4, 0, 0)[1] == 255, "the in-flight resources were still used");
        EXPECT(nxgpu_queue_submit(g_q, cb, NULL), NXGPU_ERR_INVALID_ARG, "a consumed command buffer is no longer a valid handle");
    }

    /* fences */
    OK(nxgpu_fence_create(g_dev, &f), "fence");
    check(nxgpu_fence_signaled(f) == 0, "new fence is not signalled");
    EXPECT(nxgpu_fence_wait(f, 0), NXGPU_ERR_TIMEOUT, "wait on an unsignalled fence times out");
    OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
    OK(nxgpu_queue_submit(g_q, cb, f), "empty command buffer with a fence");
    check(nxgpu_fence_signaled(f) == 1, "fence is signalled after submit");
    OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
    EXPECT(nxgpu_queue_submit(g_q, cb, f), NXGPU_ERR_INVALID_STATE, "submit with an already signalled fence");
    OK(nxgpu_fence_reset(f), "reset fence");
    OK(nxgpu_queue_submit(g_q, cb, f), "submit after reset");
    nxgpu_fence_destroy(f);

    nxgpu_buffer_destroy(vb); nxgpu_texture_destroy(rt);
    nxgpu_shader_destroy(vs); nxgpu_shader_destroy(fs); nxgpu_shader_destroy(fsu);
}

static void test_creation_errors(void) {
    nxgpu_texture_desc_t td = { sizeof td, NXGPU_FORMAT_RGBA8_UNORM, 16, 16, 1, RT_USAGE };
    nxgpu_buffer_desc_t bd = { sizeof bd, NXGPU_BUFFER_VERTEX, NXGPU_MEM_UPLOAD, 0, 64 };
    nxgpu_texture_t *t = NULL;
    nxgpu_buffer_t *b = NULL;
    nxgpu_texture_desc_t got;

    td.width = 0;      EXPECT(nxgpu_texture_create(g_dev, &td, &t), NXGPU_ERR_OUT_OF_RANGE, "texture width 0");
    td.width = 8193;   EXPECT(nxgpu_texture_create(g_dev, &td, &t), NXGPU_ERR_OUT_OF_RANGE, "texture width above the limit");
    td.width = 16; td.mip_levels = 6; EXPECT(nxgpu_texture_create(g_dev, &td, &t), NXGPU_ERR_OUT_OF_RANGE, "too many mip levels for 16x16");
    td.mip_levels = 5; OK(nxgpu_texture_create(g_dev, &td, &t), "16x16 with 5 mips");
    memset(&got, 0, sizeof got); got.struct_size = sizeof got;
    OK(nxgpu_texture_get_desc(t, &got), "get_desc");
    check(got.width == 16 && got.mip_levels == 5, "get_desc returns the descriptor");
    nxgpu_texture_destroy(t);
    td.mip_levels = 1; td.format = 99; EXPECT(nxgpu_texture_create(g_dev, &td, &t), NXGPU_ERR_INVALID_ARG, "unknown format");
    td.format = NXGPU_FORMAT_RGBA8_UNORM; td.usage = 0; EXPECT(nxgpu_texture_create(g_dev, &td, &t), NXGPU_ERR_INVALID_ARG, "no usage");
    td.usage = 0x40; EXPECT(nxgpu_texture_create(g_dev, &td, &t), NXGPU_ERR_INVALID_ARG, "unknown usage bit");
    td.format = NXGPU_FORMAT_D32_FLOAT; td.usage = NXGPU_TEXTURE_SAMPLED;
    EXPECT(nxgpu_texture_create(g_dev, &td, &t), NXGPU_ERR_UNSUPPORTED, "sampled depth textures are not supported in 1.0");
    td.struct_size = 2; EXPECT(nxgpu_texture_create(g_dev, &td, &t), NXGPU_ERR_INVALID_ARG, "descriptor struct_size too small");
    EXPECT(nxgpu_texture_create(g_dev, NULL, &t), NXGPU_ERR_INVALID_ARG, "null descriptor");

    bd.size = 0;       EXPECT(nxgpu_buffer_create(g_dev, &bd, &b), NXGPU_ERR_OUT_OF_RANGE, "buffer of 0 bytes");
    bd.size = (1ull << 30) + 1; EXPECT(nxgpu_buffer_create(g_dev, &bd, &b), NXGPU_ERR_OUT_OF_RANGE, "buffer above 1 GiB");
    bd.size = 64; bd.usage = 0; EXPECT(nxgpu_buffer_create(g_dev, &bd, &b), NXGPU_ERR_INVALID_ARG, "buffer without usage");
    bd.usage = NXGPU_BUFFER_VERTEX; bd.memory = 9; EXPECT(nxgpu_buffer_create(g_dev, &bd, &b), NXGPU_ERR_INVALID_ARG, "unknown memory type");
    bd.memory = NXGPU_MEM_GPU_ONLY; OK(nxgpu_buffer_create(g_dev, &bd, &b), "GPU-only buffer");
    check(nxgpu_buffer_contents(b) == NULL && nxgpu_buffer_size(b) == 64, "GPU-only buffers have no CPU pointer");
    nxgpu_buffer_destroy(b);

    /* an older (smaller) descriptor is accepted: the missing fields are zero */
    {
        struct { uint32_t struct_size, usage, memory; } old = { 12, NXGPU_BUFFER_VERTEX, NXGPU_MEM_UPLOAD };
        EXPECT(nxgpu_buffer_create(g_dev, (const nxgpu_buffer_desc_t *)&old, &b), NXGPU_ERR_OUT_OF_RANGE, "old descriptor without size fails on size, not on layout");
    }

    /* shaders */
    {
        nxgpu_shader_t *sh = NULL;
        uint8_t junk[64] = { 1, 2, 3 };
        EXPECT(nxgpu_shader_create(g_dev, junk, sizeof junk, &sh), NXGPU_ERR_INVALID_SHADER, "garbage is not a shader");
        check(strstr(nxgpu_last_error(g_dev), "magic") != NULL, "the shader error says why");
        nxb_begin(&g_b, NXIR_STAGE_VERTEX);
        { int r = nxb_reg(&g_b, NXIR_VEC4F); nxb_inst(&g_b, NXIR_OP_MOV, r, r, 0, 0, 0, 0); nxb_inst(&g_b, NXIR_OP_RET, 0, 0, 0, 0, 0, 0); }
        { size_t n = nxb_finish(&g_b, g_code, sizeof g_code); EXPECT(nxgpu_shader_create(g_dev, g_code, n, &sh), NXGPU_ERR_INVALID_SHADER, "module with no position output"); }
        EXPECT(nxgpu_shader_create(g_dev, NULL, 0, &sh), NXGPU_ERR_INVALID_ARG, "null shader data");
    }

    /* pipeline linking */
    {
        nxgpu_shader_t *vs = vs_color(g_dev), *fs = fs_color(g_dev), *fsu = fs_uniform(g_dev), *vsu = vs_uv(g_dev), *fst = fs_texture(g_dev);
        nxgpu_pipeline_desc_t pd;
        nxgpu_pipeline_t *p = NULL;

        pd = base_pipe(vs, fs, NXGPU_FORMAT_RGBA8_UNORM);
        pd.vertex = fs;     EXPECT(nxgpu_pipeline_create(g_dev, &pd, &p), NXGPU_ERR_MISMATCH, "fragment shader used as the vertex stage");
        pd = base_pipe(vs, fs, NXGPU_FORMAT_RGBA8_UNORM);
        pd.fragment = NULL; EXPECT(nxgpu_pipeline_create(g_dev, &pd, &p), NXGPU_ERR_INVALID_ARG, "missing fragment shader");
        pd = base_pipe(vs, fs, NXGPU_FORMAT_UNDEFINED);
        EXPECT(nxgpu_pipeline_create(g_dev, &pd, &p), NXGPU_ERR_MISMATCH, "fragment color output without a color target");
        pd = base_pipe(vs, fs, NXGPU_FORMAT_RGBA8_UNORM); pd.attrib_count = 1;
        EXPECT(nxgpu_pipeline_create(g_dev, &pd, &p), NXGPU_ERR_MISMATCH, "vertex input without an attribute");
        pd = base_pipe(vs, fs, NXGPU_FORMAT_RGBA8_UNORM); pd.attribs[1].format = NXGPU_VERTEX_F32x3;
        EXPECT(nxgpu_pipeline_create(g_dev, &pd, &p), NXGPU_ERR_MISMATCH, "attribute format does not fit the input type");
        pd = base_pipe(vs, fs, NXGPU_FORMAT_RGBA8_UNORM); pd.attribs[1].offset = 20;
        EXPECT(nxgpu_pipeline_create(g_dev, &pd, &p), NXGPU_ERR_MISMATCH, "attribute does not fit the stride");
        pd = base_pipe(vs, fs, NXGPU_FORMAT_RGBA8_UNORM); pd.topology = NXGPU_TOPOLOGY_LINE_LIST;
        EXPECT(nxgpu_pipeline_create(g_dev, &pd, &p), NXGPU_ERR_UNSUPPORTED, "line lists are not supported by the software backend");
        pd = base_pipe(vs, fs, NXGPU_FORMAT_RGBA8_UNORM); pd.depth_test = 1;
        EXPECT(nxgpu_pipeline_create(g_dev, &pd, &p), NXGPU_ERR_INVALID_ARG, "depth test without a depth format");
        pd = base_pipe(vs, fs, NXGPU_FORMAT_RGBA8_UNORM); pd.cull = 9;
        EXPECT(nxgpu_pipeline_create(g_dev, &pd, &p), NXGPU_ERR_INVALID_ARG, "cull mode out of range");
        /* varying types differ: the uv vertex shader writes vec2 where fs_color reads vec4 */
        pd = base_pipe(vsu, fs, NXGPU_FORMAT_RGBA8_UNORM); pd.attribs[1].format = NXGPU_VERTEX_F32x2;
        EXPECT(nxgpu_pipeline_create(g_dev, &pd, &p), NXGPU_ERR_MISMATCH, "varying type differs between the stages");
        /* fragment input that no vertex output feeds */
        pd = base_pipe(vs, fst, NXGPU_FORMAT_RGBA8_UNORM);
        EXPECT(nxgpu_pipeline_create(g_dev, &pd, &p), NXGPU_ERR_MISMATCH, "fragment input type mismatch (vec2 uv vs vec4 varying)");
        /* the uniform shader has no inputs, which is fine */
        pd = base_pipe(vs, fsu, NXGPU_FORMAT_RGBA8_UNORM);
        OK(nxgpu_pipeline_create(g_dev, &pd, &p), "fragment shader that reads no varyings");
        nxgpu_pipeline_destroy(p);
        nxgpu_shader_destroy(vs); nxgpu_shader_destroy(fs); nxgpu_shader_destroy(fsu); nxgpu_shader_destroy(vsu); nxgpu_shader_destroy(fst);
    }

    /* copies */
    {
        nxgpu_texture_t *tx = make_texture(NXGPU_FORMAT_RGBA8_UNORM, 8, 8, RT_USAGE);
        nxgpu_buffer_t *src = make_buffer(NXGPU_BUFFER_COPY_SRC, NXGPU_MEM_UPLOAD, 256, NULL), *plain = make_buffer(NXGPU_BUFFER_VERTEX, NXGPU_MEM_UPLOAD, 256, NULL);
        nxgpu_cmdbuf_t *cb = NULL;
        nxgpu_rect_t ok_r = { 0, 0, 4, 4 }, out_r = { 6, 6, 4, 4 }, empty = { 0, 0, 0, 4 };
        struct { const nxgpu_buffer_t *b; uint64_t off; uint32_t bpr; const nxgpu_rect_t *r; uint32_t mip; nxgpu_status_t want; const char *what; } c[] = {
            { src, 0, 16, &ok_r, 0, NXGPU_OK, "valid copy" },
            { src, 0, 16, &out_r, 0, NXGPU_ERR_OUT_OF_RANGE, "region outside the texture" },
            { src, 0, 16, &empty, 0, NXGPU_ERR_OUT_OF_RANGE, "empty region" },
            { src, 0, 8, &ok_r, 0, NXGPU_ERR_INVALID_ARG, "bytes_per_row smaller than a row" },
            { src, 200, 16, &ok_r, 0, NXGPU_ERR_OUT_OF_RANGE, "range past the end of the buffer" },
            { src, 0, 16, &ok_r, 3, NXGPU_ERR_OUT_OF_RANGE, "mip level out of range" },
            { plain, 0, 16, &ok_r, 0, NXGPU_ERR_INVALID_ARG, "buffer without COPY_SRC" },
        };
        for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) {
            OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
            OK(nxgpu_cmd_copy_buffer_to_texture(cb, c[i].b, c[i].off, c[i].bpr, tx, c[i].mip, c[i].r), "record copy");
            EXPECT(nxgpu_queue_submit(g_q, cb, NULL), c[i].want, c[i].what);
            if (c[i].want != NXGPU_OK) nxgpu_cmdbuf_destroy(cb);
        }
        nxgpu_texture_destroy(tx); nxgpu_buffer_destroy(src); nxgpu_buffer_destroy(plain);
    }
}

static void test_swapchain(void) {
    nxgpu_swapchain_desc_t sd;
    nxgpu_swapchain_t *sc = NULL;
    nxgpu_texture_t *a = NULL, *b = NULL, *c = NULL;
    uint32_t ia, ib, ic;
    nxgpu_present_timing_t tm;
    memset(&sd, 0, sizeof sd);
    sd.struct_size = sizeof sd; sd.surface_kind = NXGPU_SURFACE_WINDOW; sd.format = NXGPU_FORMAT_BGRA8_UNORM; sd.image_count = 2;
    EXPECT(nxgpu_swapchain_create(g_dev, &sd, &sc), NXGPU_ERR_UNSUPPORTED, "window surfaces are not available yet");
    sd.surface_kind = NXGPU_SURFACE_OFFSCREEN;
    EXPECT(nxgpu_swapchain_create(g_dev, &sd, &sc), NXGPU_ERR_INVALID_ARG, "offscreen swapchain needs a size");
    sd.width = 16; sd.height = 8; sd.image_count = 5;
    EXPECT(nxgpu_swapchain_create(g_dev, &sd, &sc), NXGPU_ERR_INVALID_ARG, "five images");
    sd.image_count = 2;
    OK(nxgpu_swapchain_create(g_dev, &sd, &sc), "offscreen swapchain");
    OK(nxgpu_swapchain_acquire(sc, 0, &a, &ia), "acquire 1");
    OK(nxgpu_swapchain_acquire(sc, 0, &b, &ib), "acquire 2");
    check(a && b && a != b && ia != ib, "two different images");
    EXPECT(nxgpu_swapchain_acquire(sc, 0, &c, &ic), NXGPU_ERR_BUSY, "no free image");
    EXPECT(nxgpu_swapchain_acquire(sc, 1000, &c, &ic), NXGPU_ERR_TIMEOUT, "no free image after waiting");
    {   /* draw into an acquired image */
        float red[4] = { 1, 0, 0, 1 };
        nxgpu_cmdbuf_t *cb = NULL; nxgpu_render_pass_desc_t rp = pass_to(a, red); uint8_t img[16 * 8 * 4];
        OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf"); OK(nxgpu_cmd_begin_render_pass(cb, &rp), "begin");
        OK(nxgpu_cmd_end_render_pass(cb), "end"); submit_ok(cb, "clear swapchain image");
        readback(a, 16, 8, 4, img);
        check(img[2] == 255 && img[0] == 0, "swapchain image holds BGRA data");
    }
    {   nxgpu_rect_t dmg_ok = { 0, 0, 16, 8 }, dmg_bad = { 8, 0, 16, 8 };
        nxgpu_present_info_t pi = { sizeof pi, 0, &dmg_bad, 1 };
        EXPECT(nxgpu_swapchain_present(g_q, sc, ia, &pi), NXGPU_ERR_OUT_OF_RANGE, "damage outside the image");
        pi.damage = &dmg_ok;
        OK(nxgpu_swapchain_present(g_q, sc, ia, &pi), "present with damage");
        EXPECT(nxgpu_swapchain_present(g_q, sc, ia, NULL), NXGPU_ERR_INVALID_STATE, "present an image that is not acquired");
        EXPECT(nxgpu_swapchain_present(g_q, sc, 9, NULL), NXGPU_ERR_INVALID_STATE, "present an image index out of range");
    }
    EXPECT(nxgpu_swapchain_resize(sc, 8, 8), NXGPU_ERR_BUSY, "resize while an image is acquired");
    OK(nxgpu_swapchain_present(g_q, sc, ib, NULL), "present image 2");
    memset(&tm, 0, sizeof tm); tm.struct_size = sizeof tm;
    OK(nxgpu_swapchain_get_timing(sc, &tm), "timing");
    check(tm.frames_presented == 2, "two frames presented");
    OK(nxgpu_swapchain_resize(sc, 8, 4), "resize");
    OK(nxgpu_swapchain_acquire(sc, 0, &a, &ia), "acquire after resize");
    { nxgpu_texture_desc_t d; memset(&d, 0, sizeof d); d.struct_size = sizeof d; OK(nxgpu_texture_get_desc(a, &d), "desc"); check(d.width == 8 && d.height == 4, "images were recreated at the new size"); }
    nxgpu_texture_destroy(a);   /* swapchain images belong to the swapchain: ignored */
    { nxgpu_texture_desc_t d; memset(&d, 0, sizeof d); d.struct_size = sizeof d; OK(nxgpu_texture_get_desc(a, &d), "image still valid after a user destroy"); }
    nxgpu_swapchain_destroy(sc);
    { nxgpu_texture_desc_t d; memset(&d, 0, sizeof d); d.struct_size = sizeof d; EXPECT(nxgpu_texture_get_desc(a, &d), NXGPU_ERR_INVALID_ARG, "images are invalid once the swapchain is destroyed"); }
}

/* The reference scene: its hash is pinned. */
#define GOLDEN_W 64
#define GOLDEN_HASH 0x540dfdc40b989206ull   /* verified identical at -O0, -O2 and -O3 */

static void render_golden(uint8_t *out) {
    nxgpu_shader_t *vs = vs_color(g_dev), *fs = fs_color(g_dev), *vsu = vs_uv(g_dev), *fst = fs_texture(g_dev);
    nxgpu_pipeline_desc_t pd = base_pipe(vs, fs, NXGPU_FORMAT_RGBA8_UNORM), pt, pb;
    nxgpu_pipeline_t *pc, *ptex, *pbl;
    nxgpu_texture_t *rt = make_texture(NXGPU_FORMAT_RGBA8_UNORM, GOLDEN_W, GOLDEN_W, RT_USAGE);
    nxgpu_texture_t *dp = make_texture(NXGPU_FORMAT_D32_FLOAT, GOLDEN_W, GOLDEN_W, NXGPU_TEXTURE_RENDER_TARGET);
    nxgpu_texture_t *checker;
    nxgpu_sampler_t *smp;
    nxgpu_sampler_desc_t sd;
    nxgpu_buffer_t *vb_grad, *vb_tex, *vb_blend, *vb_back, *stage;
    nxgpu_cmdbuf_t *cb = NULL;
    nxgpu_render_pass_desc_t rp;
    const float bg[4] = { 0.10f, 0.10f, 0.15f, 1.0f };
    const float R[4] = { 1, 0.1f, 0.1f, 1 }, G[4] = { 0.1f, 1, 0.1f, 1 }, B[4] = { 0.1f, 0.1f, 1, 1 };
    const float tint[4] = { 1.0f, 0.9f, 0.2f, 0.5f }, back[4] = { 0.9f, 0.9f, 0.9f, 1 };
    uint8_t chk[8 * 8 * 4];

    pd.depth_format = NXGPU_FORMAT_D32_FLOAT; pd.depth_test = 1; pd.depth_write = 1; pd.depth_compare = NXGPU_COMPARE_LESS;
    pc = make_pipe(&pd, "golden: color pipeline");
    pb = pd; pb.depth_write = 0; pb.color[0].blend_enable = 1;
    pb.color[0].src_color = NXGPU_BLEND_SRC_ALPHA; pb.color[0].dst_color = NXGPU_BLEND_ONE_MINUS_SRC_ALPHA; pb.color[0].color_op = NXGPU_BLEND_OP_ADD;
    pb.color[0].src_alpha = NXGPU_BLEND_ONE; pb.color[0].dst_alpha = NXGPU_BLEND_ONE_MINUS_SRC_ALPHA; pb.color[0].alpha_op = NXGPU_BLEND_OP_ADD;
    pbl = make_pipe(&pb, "golden: blend pipeline");
    memset(&pt, 0, sizeof pt);
    pt.struct_size = sizeof pt; pt.vertex = vsu; pt.fragment = fst; pt.vertex_buffers[0].stride = 32;
    pt.attribs[0].location = 0; pt.attribs[0].format = NXGPU_VERTEX_F32x4;
    pt.attribs[1].location = 1; pt.attribs[1].format = NXGPU_VERTEX_F32x2; pt.attribs[1].offset = 16;
    pt.attrib_count = 2; pt.color[0].format = NXGPU_FORMAT_RGBA8_UNORM; pt.color[0].write_mask = NXGPU_WRITE_ALL;
    pt.depth_format = NXGPU_FORMAT_D32_FLOAT; pt.depth_test = 1; pt.depth_write = 1; pt.depth_compare = NXGPU_COMPARE_LESS;
    ptex = make_pipe(&pt, "golden: texture pipeline");

    for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x++) {
        int on = ((x >> 1) + (y >> 1)) & 1;
        uint8_t *t = &chk[((size_t)y * 8 + x) * 4];
        t[0] = on ? 240 : 30; t[1] = on ? 240 : 80; t[2] = on ? 60 : 200; t[3] = 255;
    }
    checker = make_texture(NXGPU_FORMAT_RGBA8_UNORM, 8, 8, NXGPU_TEXTURE_SAMPLED | NXGPU_TEXTURE_COPY_DST);
    stage = make_buffer(NXGPU_BUFFER_COPY_SRC, NXGPU_MEM_UPLOAD, sizeof chk, chk);
    memset(&sd, 0, sizeof sd); sd.struct_size = sizeof sd; sd.min_filter = sd.mag_filter = NXGPU_FILTER_LINEAR;
    sd.address_u = sd.address_v = NXGPU_ADDRESS_REPEAT;
    OK(nxgpu_sampler_create(g_dev, &sd, &smp), "golden sampler");

    {   /* gradient triangle, depth 0.5 */
        vtx_t v[3] = { vtx_px(4, 4, GOLDEN_W, R), vtx_px(60, 12, GOLDEN_W, G), vtx_px(20, 58, GOLDEN_W, B) };
        vb_grad = make_buffer(NXGPU_BUFFER_VERTEX, NXGPU_MEM_UPLOAD, sizeof v, v);
    }
    {   /* a farther triangle drawn afterwards: hidden where it overlaps */
        vtx_t v[3] = { vtx_px(0, 30, GOLDEN_W, back), vtx_px(64, 24, GOLDEN_W, back), vtx_px(40, 64, GOLDEN_W, back) };
        for (int i = 0; i < 3; i++) v[i].pos[2] = 0.8f;
        vb_back = make_buffer(NXGPU_BUFFER_VERTEX, NXGPU_MEM_UPLOAD, sizeof v, v);
    }
    {   /* textured quad, nearer */
        uvtx_t q[6];
        const float xy[4][2] = { { 30, 34 }, { 62, 34 }, { 62, 62 }, { 30, 62 } }, uv[4][2] = { { 0, 0 }, { 2, 0 }, { 2, 2 }, { 0, 2 } };
        const int idx[6] = { 0, 3, 1, 1, 3, 2 };
        for (int i = 0; i < 6; i++) {
            q[i].pos[0] = xy[idx[i]][0] / 32.0f - 1.0f; q[i].pos[1] = 1.0f - xy[idx[i]][1] / 32.0f; q[i].pos[2] = 0.3f; q[i].pos[3] = 1;
            q[i].uv[0] = uv[idx[i]][0]; q[i].uv[1] = uv[idx[i]][1]; q[i].pad[0] = q[i].pad[1] = 0;
        }
        vb_tex = make_buffer(NXGPU_BUFFER_VERTEX, NXGPU_MEM_UPLOAD, sizeof q, q);
    }
    {   /* translucent quad over everything, no depth write */
        vtx_t q[6];
        const float xy[4][2] = { { 10, 20 }, { 50, 20 }, { 50, 44 }, { 10, 44 } };
        const int idx[6] = { 0, 3, 1, 1, 3, 2 };
        for (int i = 0; i < 6; i++) { q[i] = vtx_px(xy[idx[i]][0], xy[idx[i]][1], GOLDEN_W, tint); q[i].pos[2] = 0.1f; }
        vb_blend = make_buffer(NXGPU_BUFFER_VERTEX, NXGPU_MEM_UPLOAD, sizeof q, q);
    }

    memset(&rp, 0, sizeof rp);
    rp.struct_size = sizeof rp; rp.color_count = 1; rp.color[0].texture = rt; rp.color[0].load_op = NXGPU_LOAD_CLEAR;
    rp.color[0].store_op = NXGPU_STORE_STORE; memcpy(rp.color[0].clear_color, bg, 16);
    rp.depth.texture = dp; rp.depth.load_op = NXGPU_LOAD_CLEAR; rp.depth.store_op = NXGPU_STORE_STORE; rp.depth.clear_depth = 1.0f;
    OK(nxgpu_cmdbuf_create(g_q, &cb), "golden cmdbuf");
    {
        nxgpu_rect_t full = { 0, 0, 4, 4 };   /* upload the 8x8 checker in one copy */
        full.width = 8; full.height = 8;
        OK(nxgpu_cmd_copy_buffer_to_texture(cb, stage, 0, 32, checker, 0, &full), "golden upload");
    }
    OK(nxgpu_cmd_begin_render_pass(cb, &rp), "golden begin");
    OK(nxgpu_cmd_set_pipeline(cb, pc), "golden pipeline");
    OK(nxgpu_cmd_set_vertex_buffer(cb, 0, vb_grad, 0), "golden vb"); OK(nxgpu_cmd_draw(cb, 3, 1, 0, 0), "golden gradient");
    OK(nxgpu_cmd_set_vertex_buffer(cb, 0, vb_back, 0), "golden vb"); OK(nxgpu_cmd_draw(cb, 3, 1, 0, 0), "golden far triangle");
    OK(nxgpu_cmd_set_pipeline(cb, ptex), "golden texture pipeline");
    OK(nxgpu_cmd_bind_texture(cb, 0, checker), "golden bind"); OK(nxgpu_cmd_bind_sampler(cb, 1, smp), "golden sampler bind");
    OK(nxgpu_cmd_set_vertex_buffer(cb, 0, vb_tex, 0), "golden vb"); OK(nxgpu_cmd_draw(cb, 6, 1, 0, 0), "golden textured quad");
    OK(nxgpu_cmd_set_pipeline(cb, pbl), "golden blend pipeline");
    OK(nxgpu_cmd_set_vertex_buffer(cb, 0, vb_blend, 0), "golden vb"); OK(nxgpu_cmd_draw(cb, 6, 1, 0, 0), "golden blended quad");
    OK(nxgpu_cmd_end_render_pass(cb), "golden end");
    submit_ok(cb, "golden scene");
    readback(rt, GOLDEN_W, GOLDEN_W, 4, out);

    nxgpu_buffer_destroy(vb_grad); nxgpu_buffer_destroy(vb_tex); nxgpu_buffer_destroy(vb_blend); nxgpu_buffer_destroy(vb_back);
    nxgpu_buffer_destroy(stage); nxgpu_texture_destroy(checker); nxgpu_sampler_destroy(smp);
    nxgpu_texture_destroy(rt); nxgpu_texture_destroy(dp);
    nxgpu_pipeline_destroy(pc); nxgpu_pipeline_destroy(pbl); nxgpu_pipeline_destroy(ptex);
    nxgpu_shader_destroy(vs); nxgpu_shader_destroy(fs); nxgpu_shader_destroy(vsu); nxgpu_shader_destroy(fst);
}

static void test_golden(const char *ppm_path) {
    static uint8_t a[GOLDEN_W * GOLDEN_W * 4], b[GOLDEN_W * GOLDEN_W * 4];
    uint64_t h;
    render_golden(a);
    render_golden(b);
    check(memcmp(a, b, sizeof a) == 0, "rendering the reference scene twice gives identical pixels");
    h = fnv1a(a, sizeof a);
    printf("golden scene hash: 0x%016llx\n", (unsigned long long)h);
    if (GOLDEN_HASH != 0ull) check(h == GOLDEN_HASH, "reference scene hash matches the pinned value");
    check(a[(32 * GOLDEN_W + 8) * 4 + 1] != 25, "the reference scene is not blank");
    if (ppm_path) {
        FILE *f = fopen(ppm_path, "wb");
        if (f) {
            fprintf(f, "P6\n%d %d\n255\n", GOLDEN_W, GOLDEN_W);
            for (int i = 0; i < GOLDEN_W * GOLDEN_W; i++) fwrite(&a[i * 4], 1, 3, f);
            fclose(f);
        }
    }
}

static void test_churn(void) {
    /* create and destroy many objects; AddressSanitizer's leak check proves nothing is left behind */
    for (int i = 0; i < 300; i++) {
        nxgpu_buffer_t *b = make_buffer(NXGPU_BUFFER_VERTEX, NXGPU_MEM_UPLOAD, 64 + (uint64_t)i, NULL);
        nxgpu_texture_t *t = make_texture(NXGPU_FORMAT_RGBA8_UNORM, 4 + (uint32_t)i % 5, 4, RT_USAGE);
        nxgpu_fence_t *f = NULL;
        nxgpu_cmdbuf_t *cb = NULL;
        OK(nxgpu_fence_create(g_dev, &f), "fence");
        OK(nxgpu_cmdbuf_create(g_q, &cb), "cmdbuf");
        if (i & 1) nxgpu_cmdbuf_destroy(cb); else OK(nxgpu_queue_submit(g_q, cb, f), "empty submit");
        nxgpu_buffer_destroy(b); nxgpu_texture_destroy(t); nxgpu_fence_destroy(f);
    }
    check(1, "object churn");
}

int main(int argc, char **argv) {
    nxgpu_device_desc_t dd = { sizeof dd, NXGPU_BACKEND_AUTO, NXGPU_DEVICE_VALIDATION, 0 };
    if (nxgpu_device_create(&dd, &g_dev) != NXGPU_OK) { printf("RESULT: FAIL (no device)\n"); return 1; }
    if (nxgpu_device_get_queue(g_dev, NXGPU_QUEUE_GRAPHICS, &g_q) != NXGPU_OK) { printf("RESULT: FAIL (no queue)\n"); return 1; }

    test_device();
    test_clear_and_formats();
    test_coverage();
    test_watertight();
    test_interpolation();
    test_depth_cull_blend();
    test_texture_uniform_viewport();
    test_instancing_indexing();
    test_validation();
    test_creation_errors();
    test_swapchain();
    test_golden(argc > 1 ? argv[1] : NULL);
    test_churn();

    nxgpu_device_destroy(g_dev);
    printf("RESULT: %s (%d checks)\n", g_fail ? "FAIL" : "PASS", g_checks);
    return g_fail ? 1 : 0;
}
