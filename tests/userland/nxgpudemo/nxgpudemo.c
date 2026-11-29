/*
 * NeolyxOS nxgpudemo - a spinning, lit, textured cube drawn by NXGPU
 *
 * Phase G2 of docs/desktop/proposals/nxgpu-architecture.md. The program is a
 * separate process: it opens a window with libnxwindow, renders each frame
 * with the NXGPU software backend (sdk/nxgpu/soft) into an offscreen target,
 * copies the pixels into the window's shared buffer and commits. It uses only
 * the public NXGPU API, so the same program will run on a hardware backend.
 *
 * What it exercises, end to end, on NeolyxOS itself: shader validation, a
 * pipeline with depth test and back-face culling, an indexed draw with a
 * vertex and an index buffer, a uniform block that changes every frame, a
 * texture upload and linear/repeat sampling, a render pass with clears, a
 * texture-to-buffer copy, and the window server's frame pacing.
 *
 * Output (serial log): "[NXGPUDEMO] ..." lines.
 *   - every 30 frames: average and worst render time and present time, and fps
 *   - after 60 frames and the pixel checks: "[NXGPUDEMO] RESULT: PASS"
 *     ("RESULT: FAIL" and exit 1 on any failure)
 * The window then keeps animating until it is closed or 120 s have passed.
 *
 * Time is clock(): milliseconds, so a single frame is measured to 1 ms; the
 * averages over 30 frames are the figures to read.
 *
 * Build: tests/userland/nxgpudemo/Makefile. Install as /apps/nxgpudemo
 * (config/image-apps.list).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "nxgpu.h"
#include "nxir_build.h"
#include "nxwindow.h"

#define WIN_W         320u
#define WIN_H         240u
#define TEX_N         64u
#define LOG_EVERY     30u
#define PASS_FRAMES   60u
#define MAX_RUN_MS    120000

static nxgpu_device_t *g_dev;

#define CK(call) do { nxgpu_status_t s_ = (call); if (s_ != NXGPU_OK) { \
    printf("[NXGPUDEMO] FAIL %s: status %d (%s)\n", #call, (int)s_, nxgpu_last_error(g_dev)); return -1; } } while (0)

/* ======================================================================
 * Shaders
 * ====================================================================== */

static nxb_t g_b;
static uint8_t g_code[4096];

#define V2F NXIR_TYPE(NXIR_F32, 2)
#define V3F NXIR_TYPE(NXIR_F32, 3)
#define V4F NXIR_VEC4F
#define S_F NXIR_TYPE(NXIR_F32, 1)
#define I nxb_inst

/* Uniform block (128 bytes): mvp rows 0..3, rotation rows 0..2 (w = 0), light direction (w = 0). */
static int make_vs(nxgpu_shader_t **out) {
    int pos3, nrm3, uv, px, py, pz, nx, ny, nz, one, zero, p4, n4;
    int m[4], q[3], ld, c[4], clip, t[3], tn, d, k08, k02, lit;
    int i_pos, i_nrm, i_uv, o_pos, o_uv, o_lit, ub;
    size_t n;
    nxb_begin(&g_b, NXIR_STAGE_VERTEX);
    pos3 = nxb_reg(&g_b, V3F); nrm3 = nxb_reg(&g_b, V3F); uv = nxb_reg(&g_b, V2F);
    px = nxb_reg(&g_b, S_F); py = nxb_reg(&g_b, S_F); pz = nxb_reg(&g_b, S_F);
    nx = nxb_reg(&g_b, S_F); ny = nxb_reg(&g_b, S_F); nz = nxb_reg(&g_b, S_F);
    one = nxb_reg(&g_b, S_F); zero = nxb_reg(&g_b, S_F); p4 = nxb_reg(&g_b, V4F); n4 = nxb_reg(&g_b, V4F);
    for (int k = 0; k < 4; k++) m[k] = nxb_reg(&g_b, V4F);
    for (int k = 0; k < 3; k++) q[k] = nxb_reg(&g_b, V4F);
    ld = nxb_reg(&g_b, V4F);
    for (int k = 0; k < 4; k++) c[k] = nxb_reg(&g_b, S_F);
    clip = nxb_reg(&g_b, V4F);
    for (int k = 0; k < 3; k++) t[k] = nxb_reg(&g_b, S_F);
    tn = nxb_reg(&g_b, V4F); d = nxb_reg(&g_b, S_F); k08 = nxb_reg(&g_b, S_F); k02 = nxb_reg(&g_b, S_F); lit = nxb_reg(&g_b, S_F);
    i_pos = nxb_io(&g_b, NXIR_IO_IN, NXIR_SEM_USER, 0, V3F);
    i_nrm = nxb_io(&g_b, NXIR_IO_IN, NXIR_SEM_USER, 1, V3F);
    i_uv  = nxb_io(&g_b, NXIR_IO_IN, NXIR_SEM_USER, 2, V2F);
    o_pos = nxb_io(&g_b, NXIR_IO_OUT, NXIR_SEM_POSITION, 0, V4F);
    o_uv  = nxb_io(&g_b, NXIR_IO_OUT, NXIR_SEM_USER, 0, V2F);
    o_lit = nxb_io(&g_b, NXIR_IO_OUT, NXIR_SEM_USER, 1, S_F);
    ub = nxb_bind(&g_b, NXIR_BIND_UNIFORM, 0, 128);

    I(&g_b, NXIR_OP_LOAD_IN, pos3, 0, 0, 0, i_pos, 0);
    I(&g_b, NXIR_OP_LOAD_IN, nrm3, 0, 0, 0, i_nrm, 0);
    I(&g_b, NXIR_OP_LOAD_IN, uv, 0, 0, 0, i_uv, 0);
    I(&g_b, NXIR_OP_EXTRACT, px, pos3, 0, 0, 0, 0); I(&g_b, NXIR_OP_EXTRACT, py, pos3, 0, 0, 1, 0); I(&g_b, NXIR_OP_EXTRACT, pz, pos3, 0, 0, 2, 0);
    I(&g_b, NXIR_OP_EXTRACT, nx, nrm3, 0, 0, 0, 0); I(&g_b, NXIR_OP_EXTRACT, ny, nrm3, 0, 0, 1, 0); I(&g_b, NXIR_OP_EXTRACT, nz, nrm3, 0, 0, 2, 0);
    I(&g_b, NXIR_OP_CONST, one, 0, 0, 0, 0, nxb_f32(1.0f)); I(&g_b, NXIR_OP_CONST, zero, 0, 0, 0, 0, nxb_f32(0.0f));
    I(&g_b, NXIR_OP_COMPOSE, p4, px, py, pz, one, 0);
    I(&g_b, NXIR_OP_COMPOSE, n4, nx, ny, nz, zero, 0);
    for (int k = 0; k < 4; k++) I(&g_b, NXIR_OP_LOAD_UNI, m[k], 0, 0, 0, ub, 16u * (uint32_t)k);
    for (int k = 0; k < 3; k++) I(&g_b, NXIR_OP_LOAD_UNI, q[k], 0, 0, 0, ub, 64u + 16u * (uint32_t)k);
    I(&g_b, NXIR_OP_LOAD_UNI, ld, 0, 0, 0, ub, 112);
    for (int k = 0; k < 4; k++) I(&g_b, NXIR_OP_DOT, c[k], m[k], p4, 0, 0, 0);
    I(&g_b, NXIR_OP_COMPOSE, clip, c[0], c[1], c[2], c[3], 0);
    for (int k = 0; k < 3; k++) I(&g_b, NXIR_OP_DOT, t[k], q[k], n4, 0, 0, 0);
    I(&g_b, NXIR_OP_COMPOSE, tn, t[0], t[1], t[2], zero, 0);
    I(&g_b, NXIR_OP_DOT, d, tn, ld, 0, 0, 0);
    I(&g_b, NXIR_OP_MAX, d, d, zero, 0, 0, 0);
    I(&g_b, NXIR_OP_CONST, k08, 0, 0, 0, 0, nxb_f32(0.8f)); I(&g_b, NXIR_OP_CONST, k02, 0, 0, 0, 0, nxb_f32(0.2f));
    I(&g_b, NXIR_OP_FMA, lit, d, k08, k02, 0, 0);
    I(&g_b, NXIR_OP_STORE_OUT, 0, clip, 0, 0, o_pos, 0);
    I(&g_b, NXIR_OP_STORE_OUT, 0, uv, 0, 0, o_uv, 0);
    I(&g_b, NXIR_OP_STORE_OUT, 0, lit, 0, 0, o_lit, 0);
    I(&g_b, NXIR_OP_RET, 0, 0, 0, 0, 0, 0);
    n = nxb_finish(&g_b, g_code, sizeof g_code);
    if (!n) { printf("[NXGPUDEMO] FAIL vertex shader does not fit the builder\n"); return -1; }
    CK(nxgpu_shader_create(g_dev, g_code, n, out));
    return 0;
}

static int make_fs(nxgpu_shader_t **out) {
    int uv, lit, c, l4, one, i_uv, i_lit, o_c, bt, bs;
    size_t n;
    nxb_begin(&g_b, NXIR_STAGE_FRAGMENT);
    uv = nxb_reg(&g_b, V2F); lit = nxb_reg(&g_b, S_F); c = nxb_reg(&g_b, V4F); l4 = nxb_reg(&g_b, V4F); one = nxb_reg(&g_b, S_F);
    i_uv = nxb_io(&g_b, NXIR_IO_IN, NXIR_SEM_USER, 0, V2F);
    i_lit = nxb_io(&g_b, NXIR_IO_IN, NXIR_SEM_USER, 1, S_F);
    o_c = nxb_io(&g_b, NXIR_IO_OUT, NXIR_SEM_COLOR, 0, V4F);
    bt = nxb_bind(&g_b, NXIR_BIND_TEXTURE2D, 1, 0);   /* binding numbers are one namespace across both stages: the vertex uniform is 0 */
    bs = nxb_bind(&g_b, NXIR_BIND_SAMPLER, 2, 0);
    I(&g_b, NXIR_OP_LOAD_IN, uv, 0, 0, 0, i_uv, 0);
    I(&g_b, NXIR_OP_LOAD_IN, lit, 0, 0, 0, i_lit, 0);
    I(&g_b, NXIR_OP_SAMPLE, c, uv, 0, 0, bt, (uint32_t)bs);
    I(&g_b, NXIR_OP_CONST, one, 0, 0, 0, 0, nxb_f32(1.0f));
    I(&g_b, NXIR_OP_COMPOSE, l4, lit, lit, lit, one, 0);
    I(&g_b, NXIR_OP_MUL, c, c, l4, 0, 0, 0);
    I(&g_b, NXIR_OP_STORE_OUT, 0, c, 0, 0, o_c, 0);
    I(&g_b, NXIR_OP_RET, 0, 0, 0, 0, 0, 0);
    n = nxb_finish(&g_b, g_code, sizeof g_code);
    if (!n) { printf("[NXGPUDEMO] FAIL fragment shader does not fit the builder\n"); return -1; }
    CK(nxgpu_shader_create(g_dev, g_code, n, out));
    return 0;
}

/* ======================================================================
 * Mesh and matrices
 * ====================================================================== */

typedef struct { float p[3], n[3], uv[2]; } vertex_t;   /* 32 bytes */

static void build_cube(vertex_t *v, uint16_t *idx) {
    /* normal, tangent, bitangent with tangent x bitangent = normal; the corners
     * (-t,-b) (t,-b) (t,b) (-t,b) are counter-clockwise seen from outside */
    static const float faces[6][9] = {
        {  0, 0, 1,   1, 0, 0,   0, 1, 0 }, {  0, 0, -1, -1, 0, 0,   0, 1, 0 },
        {  1, 0, 0,   0, 0, -1,  0, 1, 0 }, { -1, 0, 0,   0, 0, 1,   0, 1, 0 },
        {  0, 1, 0,   1, 0, 0,   0, 0, -1 }, {  0, -1, 0,  1, 0, 0,   0, 0, 1 },
    };
    static const float cs[4][2] = { { -1, -1 }, { 1, -1 }, { 1, 1 }, { -1, 1 } };
    static const float cuv[4][2] = { { 0, 1 }, { 1, 1 }, { 1, 0 }, { 0, 0 } };
    for (int f = 0; f < 6; f++) {
        const float *n = &faces[f][0], *t = &faces[f][3], *b = &faces[f][6];
        for (int c = 0; c < 4; c++) {
            vertex_t *o = &v[f * 4 + c];
            for (int k = 0; k < 3; k++) { o->p[k] = 0.5f * (n[k] + cs[c][0] * t[k] + cs[c][1] * b[k]); o->n[k] = n[k]; }
            o->uv[0] = cuv[c][0]; o->uv[1] = cuv[c][1];
        }
        idx[f * 6 + 0] = (uint16_t)(f * 4); idx[f * 6 + 1] = (uint16_t)(f * 4 + 1); idx[f * 6 + 2] = (uint16_t)(f * 4 + 2);
        idx[f * 6 + 3] = (uint16_t)(f * 4); idx[f * 6 + 4] = (uint16_t)(f * 4 + 2); idx[f * 6 + 5] = (uint16_t)(f * 4 + 3);
    }
}

static void mat_mul(const float *a, const float *b, float *o) {   /* o = a * b, row-major 4x4 */
    float r[16];
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) {
        float s = 0.0f;
        for (int k = 0; k < 4; k++) s += a[i * 4 + k] * b[k * 4 + j];
        r[i * 4 + j] = s;
    }
    memcpy(o, r, sizeof r);
}

/* uniform block for rotation angles ay (about Y) and ax (about X) */
static void make_uniforms(float ay, float ax, float out[32]) {
    const float cy = cosf(ay), sy = sinf(ay), cx = cosf(ax), sx = sinf(ax);
    const float ry[16] = { cy, 0, sy, 0,  0, 1, 0, 0,  -sy, 0, cy, 0,  0, 0, 0, 1 };
    const float rx[16] = { 1, 0, 0, 0,  0, cx, -sx, 0,  0, sx, cx, 0,  0, 0, 0, 1 };
    const float view[16] = { 1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, -2.6f,  0, 0, 0, 1 };
    const float zn = 0.1f, zf = 10.0f, f = 1.0f / tanf(25.0f * 3.14159265f / 180.0f);
    const float a = zf / (zf - zn), b = -zn * zf / (zf - zn);
    const float proj[16] = { f / ((float)WIN_W / (float)WIN_H), 0, 0, 0,  0, f, 0, 0,  0, 0, -a, b,  0, 0, -1, 0 };
    float model[16], mv[16], mvp[16];
    const float ln = 1.0f / sqrtf(0.5f * 0.5f + 0.8f * 0.8f + 0.6f * 0.6f);
    mat_mul(ry, rx, model);
    mat_mul(view, model, mv);
    mat_mul(proj, mv, mvp);
    memcpy(out, mvp, 64);
    for (int r = 0; r < 3; r++) { out[16 + r * 4 + 0] = model[r * 4 + 0]; out[16 + r * 4 + 1] = model[r * 4 + 1]; out[16 + r * 4 + 2] = model[r * 4 + 2]; out[16 + r * 4 + 3] = 0.0f; }
    out[28] = 0.5f * ln; out[29] = 0.8f * ln; out[30] = 0.6f * ln; out[31] = 0.0f;
}

/* ======================================================================
 * Scene
 * ====================================================================== */

typedef struct {
    nxgpu_queue_t *q;
    nxgpu_shader_t *vs, *fs;
    nxgpu_pipeline_t *pipe;
    nxgpu_buffer_t *vb, *ib, *ub, *rb;
    nxgpu_texture_t *tex, *rt, *depth;
    nxgpu_sampler_t *smp;
} scene_t;

static int scene_init(scene_t *s) {
    vertex_t verts[24];
    uint16_t idx[36];
    uint8_t texels[TEX_N * TEX_N * 4];
    nxgpu_buffer_desc_t bd;
    nxgpu_buffer_t *stage = NULL;
    nxgpu_texture_desc_t td;
    nxgpu_sampler_desc_t sd;
    nxgpu_pipeline_desc_t pd;
    nxgpu_cmdbuf_t *cb = NULL;
    nxgpu_rect_t full = { 0, 0, TEX_N, TEX_N };
    nxgpu_device_desc_t dd = { sizeof dd, NXGPU_BACKEND_AUTO, 0, 0 };
    nxgpu_device_info_t info;
    memset(s, 0, sizeof *s);

    CK(nxgpu_device_create(&dd, &g_dev));
    memset(&info, 0, sizeof info); info.struct_size = sizeof info;
    CK(nxgpu_device_get_info(g_dev, &info));
    printf("[NXGPUDEMO] device: %s, max texture %u\n", info.name, (unsigned)info.max_texture_dim);
    CK(nxgpu_device_get_queue(g_dev, NXGPU_QUEUE_GRAPHICS, &s->q));
    if (make_vs(&s->vs) || make_fs(&s->fs)) return -1;

    /* geometry */
    build_cube(verts, idx);
    memset(&bd, 0, sizeof bd); bd.struct_size = sizeof bd; bd.memory = NXGPU_MEM_UPLOAD;
    bd.usage = NXGPU_BUFFER_VERTEX; bd.size = sizeof verts; CK(nxgpu_buffer_create(g_dev, &bd, &s->vb));
    memcpy(nxgpu_buffer_contents(s->vb), verts, sizeof verts);
    bd.usage = NXGPU_BUFFER_INDEX; bd.size = sizeof idx; CK(nxgpu_buffer_create(g_dev, &bd, &s->ib));
    memcpy(nxgpu_buffer_contents(s->ib), idx, sizeof idx);
    bd.usage = NXGPU_BUFFER_UNIFORM; bd.size = 128; CK(nxgpu_buffer_create(g_dev, &bd, &s->ub));
    bd.usage = NXGPU_BUFFER_COPY_DST; bd.memory = NXGPU_MEM_READBACK; bd.size = (uint64_t)WIN_W * WIN_H * 4u;
    CK(nxgpu_buffer_create(g_dev, &bd, &s->rb));

    /* texture: 8x8 checker, a diagonal tint and a dark border, uploaded through a staging buffer */
    for (uint32_t y = 0; y < TEX_N; y++) for (uint32_t x = 0; x < TEX_N; x++) {
        uint8_t *t = &texels[((size_t)y * TEX_N + x) * 4];
        int on = (int)(((x / 8u) + (y / 8u)) & 1u);
        uint32_t tint = (x + y) * 90u / (2u * TEX_N);
        int edge = x < 2 || y < 2 || x >= TEX_N - 2 || y >= TEX_N - 2;
        t[0] = edge ? 20 : (uint8_t)(on ? 235 : 40 + tint);
        t[1] = edge ? 20 : (uint8_t)(on ? 200 - tint : 90 + tint);
        t[2] = edge ? 20 : (uint8_t)(on ? 40 : 200 - tint);
        t[3] = 255;
    }
    memset(&bd, 0, sizeof bd); bd.struct_size = sizeof bd; bd.usage = NXGPU_BUFFER_COPY_SRC; bd.memory = NXGPU_MEM_UPLOAD; bd.size = sizeof texels;
    CK(nxgpu_buffer_create(g_dev, &bd, &stage));
    memcpy(nxgpu_buffer_contents(stage), texels, sizeof texels);
    memset(&td, 0, sizeof td); td.struct_size = sizeof td; td.format = NXGPU_FORMAT_RGBA8_UNORM; td.width = TEX_N; td.height = TEX_N;
    td.mip_levels = 1; td.usage = NXGPU_TEXTURE_SAMPLED | NXGPU_TEXTURE_COPY_DST;
    CK(nxgpu_texture_create(g_dev, &td, &s->tex));
    CK(nxgpu_cmdbuf_create(s->q, &cb));
    CK(nxgpu_cmd_copy_buffer_to_texture(cb, stage, 0, TEX_N * 4u, s->tex, 0, &full));
    CK(nxgpu_queue_submit(s->q, cb, NULL));
    nxgpu_buffer_destroy(stage);   /* safe: the copy already ran, and would be kept alive if it had not */

    /* render target (BGRA8 matches the window's XRGB8888 byte order) and depth */
    td.format = NXGPU_FORMAT_BGRA8_UNORM; td.width = WIN_W; td.height = WIN_H;
    td.usage = NXGPU_TEXTURE_RENDER_TARGET | NXGPU_TEXTURE_COPY_SRC;
    CK(nxgpu_texture_create(g_dev, &td, &s->rt));
    td.format = NXGPU_FORMAT_D32_FLOAT; td.usage = NXGPU_TEXTURE_RENDER_TARGET;
    CK(nxgpu_texture_create(g_dev, &td, &s->depth));

    memset(&sd, 0, sizeof sd); sd.struct_size = sizeof sd;
    sd.min_filter = sd.mag_filter = NXGPU_FILTER_LINEAR; sd.address_u = sd.address_v = NXGPU_ADDRESS_REPEAT;
    CK(nxgpu_sampler_create(g_dev, &sd, &s->smp));

    memset(&pd, 0, sizeof pd);
    pd.struct_size = sizeof pd; pd.vertex = s->vs; pd.fragment = s->fs;
    pd.vertex_buffers[0].stride = sizeof(vertex_t);
    pd.attribs[0].location = 0; pd.attribs[0].format = NXGPU_VERTEX_F32x3; pd.attribs[0].offset = 0;
    pd.attribs[1].location = 1; pd.attribs[1].format = NXGPU_VERTEX_F32x3; pd.attribs[1].offset = 12;
    pd.attribs[2].location = 2; pd.attribs[2].format = NXGPU_VERTEX_F32x2; pd.attribs[2].offset = 24;
    pd.attrib_count = 3;
    pd.topology = NXGPU_TOPOLOGY_TRIANGLE_LIST; pd.cull = NXGPU_CULL_BACK; pd.front_face = NXGPU_FRONT_CCW;
    pd.color[0].format = NXGPU_FORMAT_BGRA8_UNORM; pd.color[0].write_mask = NXGPU_WRITE_ALL;
    pd.depth_format = NXGPU_FORMAT_D32_FLOAT; pd.depth_test = 1; pd.depth_write = 1; pd.depth_compare = NXGPU_COMPARE_LESS;
    CK(nxgpu_pipeline_create(g_dev, &pd, &s->pipe));
    return 0;
}

/* Renders one frame into s->rt and copies it to s->rb. */
static int scene_render(scene_t *s, float ay, float ax) {
    static const float clear[4] = { 0.08f, 0.09f, 0.12f, 1.0f };
    nxgpu_render_pass_desc_t rp;
    nxgpu_rect_t full = { 0, 0, WIN_W, WIN_H };
    nxgpu_cmdbuf_t *cb = NULL;
    float u[32];
    make_uniforms(ay, ax, u);
    memcpy(nxgpu_buffer_contents(s->ub), u, sizeof u);

    memset(&rp, 0, sizeof rp);
    rp.struct_size = sizeof rp; rp.color_count = 1;
    rp.color[0].texture = s->rt; rp.color[0].load_op = NXGPU_LOAD_CLEAR; rp.color[0].store_op = NXGPU_STORE_STORE;
    memcpy(rp.color[0].clear_color, clear, sizeof clear);
    rp.depth.texture = s->depth; rp.depth.load_op = NXGPU_LOAD_CLEAR; rp.depth.store_op = NXGPU_STORE_STORE; rp.depth.clear_depth = 1.0f;

    CK(nxgpu_cmdbuf_create(s->q, &cb));
    CK(nxgpu_cmd_begin_render_pass(cb, &rp));
    CK(nxgpu_cmd_set_pipeline(cb, s->pipe));
    CK(nxgpu_cmd_set_vertex_buffer(cb, 0, s->vb, 0));
    CK(nxgpu_cmd_set_index_buffer(cb, s->ib, 0, 16));
    CK(nxgpu_cmd_bind_uniform(cb, 0, s->ub, 0, 128));
    CK(nxgpu_cmd_bind_texture(cb, 1, s->tex));
    CK(nxgpu_cmd_bind_sampler(cb, 2, s->smp));
    CK(nxgpu_cmd_draw_indexed(cb, 36, 1, 0, 0, 0));
    CK(nxgpu_cmd_end_render_pass(cb));
    CK(nxgpu_cmd_copy_texture_to_buffer(cb, s->rt, 0, &full, s->rb, 0, WIN_W * 4u));
    CK(nxgpu_queue_submit(s->q, cb, NULL));
    return 0;
}

static void scene_destroy(scene_t *s) {
    nxgpu_pipeline_destroy(s->pipe); nxgpu_sampler_destroy(s->smp);
    nxgpu_texture_destroy(s->depth); nxgpu_texture_destroy(s->rt); nxgpu_texture_destroy(s->tex);
    nxgpu_buffer_destroy(s->rb); nxgpu_buffer_destroy(s->ub); nxgpu_buffer_destroy(s->ib); nxgpu_buffer_destroy(s->vb);
    nxgpu_shader_destroy(s->fs); nxgpu_shader_destroy(s->vs);
    nxgpu_device_destroy(g_dev);
}

/* ======================================================================
 * Window loop
 * ====================================================================== */

typedef struct { long sum_render, sum_present, max_render, max_present; unsigned n; long t0; } stats_t;

static void stats_report(stats_t *st, unsigned frame, long now) {
    long span = now - st->t0;
    printf("[NXGPUDEMO] frame %u: render avg %ld ms (max %ld), present avg %ld ms (max %ld), %ld.%ld fps over the last %u frames\n",
           frame, st->sum_render / (long)st->n, st->max_render, st->sum_present / (long)st->n, st->max_present,
           span > 0 ? (long)st->n * 1000 / span : 0, span > 0 ? ((long)st->n * 10000 / span) % 10 : 0, st->n);
    memset(st, 0, sizeof *st);
    st->t0 = now;
}

int main(void) {
    scene_t sc;
    nxw_display_info_t info;
    nxw_window_t *win = NULL;
    nxw_window_desc_t wd;
    nxw_event_t ev;
    stats_t st;
    unsigned frame = 0, checked = 0;
    int busy = 0, quit = 0, passed = 0, r;
    long start, now;

    printf("[NXGPUDEMO] start\n");
    if (scene_init(&sc) != 0) { printf("[NXGPUDEMO] RESULT: FAIL (setup)\n"); return 1; }
    r = nxw_connect(&info);
    if (r != 0) { printf("[NXGPUDEMO] RESULT: FAIL (nxw_connect %d)\n", r); return 1; }
    printf("[NXGPUDEMO] connected: screen %ux%u, protocol %u.%u\n", (unsigned)info.screen_w, (unsigned)info.screen_h,
           (unsigned)info.proto_major, (unsigned)info.proto_minor);
    memset(&wd, 0, sizeof wd);
    wd.title = "NXGPU demo (software backend)"; wd.width = WIN_W; wd.height = WIN_H; wd.x = NXW_POS_AUTO; wd.y = NXW_POS_AUTO;
    r = nxw_window_create(&wd, &win);
    if (r != 0) { printf("[NXGPUDEMO] RESULT: FAIL (window create %d)\n", r); return 1; }

    memset(&st, 0, sizeof st);
    start = clock();
    st.t0 = start;
    while (!quit) {
        long t_render0, t_render1, t_present1;
        float ang;
        nxw_frame_t f;
        now = clock();
        if (now - start > MAX_RUN_MS) break;

        while ((r = nxw_poll_event(&ev)) > 0) {
            if (ev.type == NXW_EV_CLOSE) quit = 1;
            else if (ev.type == NXW_EV_FRAME) busy = 0;
            else if (ev.type == NXW_EV_DISCONNECTED) { quit = 1; busy = 0; }
        }
        if (quit) break;
        if (busy) {   /* the last commit is still on its way to the screen */
            if (nxw_wait_event(&ev, 8) > 0) {
                if (ev.type == NXW_EV_FRAME) busy = 0;
                else if (ev.type == NXW_EV_CLOSE || ev.type == NXW_EV_DISCONNECTED) quit = 1;
            }
            continue;
        }

        ang = (float)(now - start) * 0.0011f;
        t_render0 = clock();
        if (scene_render(&sc, ang, ang * 0.6f + 0.4f) != 0) { printf("[NXGPUDEMO] RESULT: FAIL (render)\n"); return 1; }
        t_render1 = clock();

        r = nxw_frame_begin(win, &f);
        if (r == -NXW_EBUSY) { busy = 1; continue; }
        if (r != 0) { printf("[NXGPUDEMO] RESULT: FAIL (frame_begin %d)\n", r); return 1; }
        {
            const uint8_t *src = (const uint8_t *)nxgpu_buffer_contents(sc.rb);
            uint32_t w = f.width < WIN_W ? f.width : WIN_W, h = f.height < WIN_H ? f.height : WIN_H;
            for (uint32_t y = 0; y < h; y++) memcpy((uint8_t *)f.pixels + (size_t)y * f.stride, src + (size_t)y * WIN_W * 4u, (size_t)w * 4u);

            if (frame == 10 && !checked) {   /* the cube covers the centre; the corner is background */
                const uint8_t *c = src + ((size_t)(WIN_H / 2) * WIN_W + WIN_W / 2) * 4u, *k = src;
                int centre_is_bg = c[0] == 31 && c[1] == 23 && c[2] == 20;
                int corner_is_bg = k[0] == 31 && k[1] == 23 && k[2] == 20;
                printf("[NXGPUDEMO] pixels: centre B%u G%u R%u, corner B%u G%u R%u\n", c[0], c[1], c[2], k[0], k[1], k[2]);
                if (centre_is_bg || !corner_is_bg) { printf("[NXGPUDEMO] FAIL the cube is not where it should be\n"); printf("[NXGPUDEMO] RESULT: FAIL\n"); return 1; }
                checked = 1;
            }
        }
        r = nxw_frame_commit(win, NULL, 0);
        if (r != 0) { printf("[NXGPUDEMO] RESULT: FAIL (frame_commit %d)\n", r); return 1; }
        busy = 1;
        t_present1 = clock();

        st.sum_render += t_render1 - t_render0; st.sum_present += t_present1 - t_render1; st.n++;
        if (t_render1 - t_render0 > st.max_render) st.max_render = t_render1 - t_render0;
        if (t_present1 - t_render1 > st.max_present) st.max_present = t_present1 - t_render1;
        frame++;
        if (frame % LOG_EVERY == 0) stats_report(&st, frame, t_present1);
        if (frame >= PASS_FRAMES && checked && !passed) { printf("[NXGPUDEMO] RESULT: PASS\n"); passed = 1; }
    }
    printf("[NXGPUDEMO] done after %u frames%s\n", frame, passed ? "" : " (not enough for a result)");
    nxw_window_destroy(win);
    nxw_disconnect();
    scene_destroy(&sc);
    if (!passed) { printf("[NXGPUDEMO] RESULT: FAIL\n"); return 1; }
    return 0;
}
