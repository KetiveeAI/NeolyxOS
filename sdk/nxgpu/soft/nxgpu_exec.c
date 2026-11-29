/*
 * NXGPU software backend - executor
 *
 * Texel formats, the NXIR interpreter, texture sampling, the triangle
 * rasterizer, depth test and blending. Everything here runs on commands that
 * nxgpu_soft.c has already validated, but it is still defensive about memory:
 * vertex fetches outside a buffer read zeros (robust buffer access), texel
 * coordinates are clamped or wrapped, and the interpreter stops at the
 * validator's cost bound.
 *
 * Rasterization rules (these define the reference image):
 *   - Screen origin top-left, y down. NDC +y is up, so
 *       sy = viewport.y + (0.5 - ndc_y * 0.5) * viewport.height.
 *   - Depth is 0..1 (Direct3D/Metal style): z_ndc = clip.z / clip.w, mapped
 *     to [min_depth, max_depth]. A fragment outside [0, 1] is discarded.
 *   - Triangles are clipped against clip.z >= 0 and clip.w >= 1e-6 only; the
 *     side planes are handled by the pixel bounds. Vertex positions are
 *     snapped to 1/256 pixel and limited to +-2^20 pixels.
 *   - Pixel centres are at +0.5. Edge ties follow the top-left rule, so two
 *     triangles that share an edge cover every pixel exactly once.
 *   - Varyings are perspective correct. Depth is interpolated linearly in
 *     screen space.
 *   - Texture sampling uses mip level 0 and the sampler's mag_filter
 *     (NXIR 1.0 has no derivatives, so there is no level selection yet).
 *
 * Uses libc only for malloc-free math (floorf, sqrtf, powf, fabsf) and
 * memcpy/memset. sdk/libc provides them.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxgpu_soft.h"

#include <math.h>
#include <string.h>

/* ====================================================================== */
/* Float helpers                                                           */
/* ====================================================================== */

static float as_f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static uint32_t as_u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

static float clampf(float x, float lo, float hi) {
    if (x != x) return lo;
    return x < lo ? lo : (x > hi ? hi : x);
}

static uint16_t f32_to_f16(float f) {
    uint32_t x = as_u(f);
    uint32_t sign = (x >> 16) & 0x8000u, exp = (x >> 23) & 0xFFu, man = x & 0x7FFFFFu, half;
    int e;
    if (exp == 0xFFu) return (uint16_t)(sign | 0x7C00u | (man ? (0x200u | (man >> 13)) : 0u));
    e = (int)exp - 127 + 15;
    if (e >= 31) return (uint16_t)(sign | 0x7C00u);
    if (e <= 0) {
        uint32_t shift, rem, mid;
        if (e < -10) return (uint16_t)sign;
        man |= 0x800000u;
        shift = (uint32_t)(14 - e);
        half = man >> shift;
        rem = man & ((1u << shift) - 1u);
        mid = 1u << (shift - 1u);
        if (rem > mid || (rem == mid && (half & 1u))) half++;
        return (uint16_t)(sign | half);
    }
    half = ((uint32_t)e << 10) | (man >> 13);
    {
        uint32_t rem = man & 0x1FFFu;
        if (rem > 0x1000u || (rem == 0x1000u && (half & 1u))) half++;
    }
    return (uint16_t)(sign | half);
}

static float f16_to_f32(uint16_t h) {
    uint32_t sign = ((uint32_t)h & 0x8000u) << 16, exp = (h >> 10) & 0x1Fu, man = h & 0x3FFu;
    if (exp == 0u) {
        if (man == 0u) return as_f(sign);
        {   /* denormal: normalise */
            float v = (float)man * (1.0f / 16777216.0f);   /* man * 2^-24 */
            return sign ? -v : v;
        }
    }
    if (exp == 31u) return as_f(sign | 0x7F800000u | (man << 13));
    return as_f(sign | ((exp + 112u) << 23) | (man << 13));
}

static float srgb_encode(float c) {
    c = clampf(c, 0.0f, 1.0f);
    return c <= 0.0031308f ? 12.92f * c : 1.055f * powf(c, 1.0f / 2.4f) - 0.055f;
}

static float srgb_decode_u8(uint32_t v) {
    static float lut[256];
    static int ready;
    if (!ready) {
        for (uint32_t i = 0; i < 256u; i++) {
            float c = (float)i / 255.0f;
            lut[i] = c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
        }
        ready = 1;
    }
    return lut[v & 255u];
}

static uint32_t unorm(float x, float scale) { return (uint32_t)floorf(clampf(x, 0.0f, 1.0f) * scale + 0.5f); }

/* ====================================================================== */
/* Pixel formats                                                           */
/* ====================================================================== */

uint32_t nxgpu_format_bytes(uint32_t f) {
    switch (f) {
    case NXGPU_FORMAT_R8_UNORM: return 1;
    case NXGPU_FORMAT_RG8_UNORM: return 2;
    case NXGPU_FORMAT_RGBA8_UNORM: case NXGPU_FORMAT_RGBA8_SRGB:
    case NXGPU_FORMAT_BGRA8_UNORM: case NXGPU_FORMAT_BGRA8_SRGB:
    case NXGPU_FORMAT_RGB10A2_UNORM: case NXGPU_FORMAT_D32_FLOAT: return 4;
    case NXGPU_FORMAT_RGBA16_FLOAT: return 8;
    case NXGPU_FORMAT_RGBA32_FLOAT: return 16;
    default: return 0;
    }
}

uint32_t nxg_format_is_color(uint32_t f) {
    return f >= NXGPU_FORMAT_R8_UNORM && f <= NXGPU_FORMAT_RGBA32_FLOAT;
}

void nxg_pixel_pack(uint32_t f, const float c[4], uint8_t *o) {
    switch (f) {
    case NXGPU_FORMAT_R8_UNORM: o[0] = (uint8_t)unorm(c[0], 255.0f); break;
    case NXGPU_FORMAT_RG8_UNORM: o[0] = (uint8_t)unorm(c[0], 255.0f); o[1] = (uint8_t)unorm(c[1], 255.0f); break;
    case NXGPU_FORMAT_RGBA8_UNORM:
        o[0] = (uint8_t)unorm(c[0], 255.0f); o[1] = (uint8_t)unorm(c[1], 255.0f);
        o[2] = (uint8_t)unorm(c[2], 255.0f); o[3] = (uint8_t)unorm(c[3], 255.0f); break;
    case NXGPU_FORMAT_RGBA8_SRGB:
        o[0] = (uint8_t)unorm(srgb_encode(c[0]), 255.0f); o[1] = (uint8_t)unorm(srgb_encode(c[1]), 255.0f);
        o[2] = (uint8_t)unorm(srgb_encode(c[2]), 255.0f); o[3] = (uint8_t)unorm(c[3], 255.0f); break;
    case NXGPU_FORMAT_BGRA8_UNORM:
        o[2] = (uint8_t)unorm(c[0], 255.0f); o[1] = (uint8_t)unorm(c[1], 255.0f);
        o[0] = (uint8_t)unorm(c[2], 255.0f); o[3] = (uint8_t)unorm(c[3], 255.0f); break;
    case NXGPU_FORMAT_BGRA8_SRGB:
        o[2] = (uint8_t)unorm(srgb_encode(c[0]), 255.0f); o[1] = (uint8_t)unorm(srgb_encode(c[1]), 255.0f);
        o[0] = (uint8_t)unorm(srgb_encode(c[2]), 255.0f); o[3] = (uint8_t)unorm(c[3], 255.0f); break;
    case NXGPU_FORMAT_RGB10A2_UNORM: {
        uint32_t v = unorm(c[0], 1023.0f) | (unorm(c[1], 1023.0f) << 10) |
                     (unorm(c[2], 1023.0f) << 20) | (unorm(c[3], 3.0f) << 30);
        memcpy(o, &v, 4); break;
    }
    case NXGPU_FORMAT_RGBA16_FLOAT:
        for (int i = 0; i < 4; i++) { uint16_t h = f32_to_f16(c[i]); memcpy(o + 2 * i, &h, 2); } break;
    case NXGPU_FORMAT_RGBA32_FLOAT: memcpy(o, c, 16); break;
    case NXGPU_FORMAT_D32_FLOAT: memcpy(o, &c[0], 4); break;
    default: break;
    }
}

void nxg_pixel_unpack(uint32_t f, const uint8_t *i, float c[4]) {
    c[0] = c[1] = c[2] = 0.0f; c[3] = 1.0f;
    switch (f) {
    case NXGPU_FORMAT_R8_UNORM: c[0] = (float)i[0] / 255.0f; break;
    case NXGPU_FORMAT_RG8_UNORM: c[0] = (float)i[0] / 255.0f; c[1] = (float)i[1] / 255.0f; break;
    case NXGPU_FORMAT_RGBA8_UNORM:
        c[0] = (float)i[0] / 255.0f; c[1] = (float)i[1] / 255.0f; c[2] = (float)i[2] / 255.0f; c[3] = (float)i[3] / 255.0f; break;
    case NXGPU_FORMAT_RGBA8_SRGB:
        c[0] = srgb_decode_u8(i[0]); c[1] = srgb_decode_u8(i[1]); c[2] = srgb_decode_u8(i[2]); c[3] = (float)i[3] / 255.0f; break;
    case NXGPU_FORMAT_BGRA8_UNORM:
        c[0] = (float)i[2] / 255.0f; c[1] = (float)i[1] / 255.0f; c[2] = (float)i[0] / 255.0f; c[3] = (float)i[3] / 255.0f; break;
    case NXGPU_FORMAT_BGRA8_SRGB:
        c[0] = srgb_decode_u8(i[2]); c[1] = srgb_decode_u8(i[1]); c[2] = srgb_decode_u8(i[0]); c[3] = (float)i[3] / 255.0f; break;
    case NXGPU_FORMAT_RGB10A2_UNORM: {
        uint32_t v; memcpy(&v, i, 4);
        c[0] = (float)(v & 1023u) / 1023.0f; c[1] = (float)((v >> 10) & 1023u) / 1023.0f;
        c[2] = (float)((v >> 20) & 1023u) / 1023.0f; c[3] = (float)(v >> 30) / 3.0f; break;
    }
    case NXGPU_FORMAT_RGBA16_FLOAT:
        for (int k = 0; k < 4; k++) { uint16_t h; memcpy(&h, i + 2 * k, 2); c[k] = f16_to_f32(h); } break;
    case NXGPU_FORMAT_RGBA32_FLOAT: memcpy(c, i, 16); break;
    case NXGPU_FORMAT_D32_FLOAT: memcpy(&c[0], i, 4); break;
    default: break;
    }
}

static uint8_t *texel_ptr(const struct nxgpu_texture *t, uint32_t mip, uint32_t x, uint32_t y) {
    return t->mip[mip] + ((size_t)y * t->mip_w[mip] + x) * t->bpp;
}

void nxg_texture_fill(struct nxgpu_texture *t, uint32_t mip, const float rgba[4]) {
    uint8_t px[16];
    size_t n = (size_t)t->mip_w[mip] * t->mip_h[mip];
    nxg_pixel_pack(t->desc.format, rgba, px);
    for (size_t i = 0; i < n; i++) memcpy(t->mip[mip] + i * t->bpp, px, t->bpp);
}

void nxg_texture_fill_depth(struct nxgpu_texture *t, uint32_t mip, float depth) {
    float c[4] = { depth, 0, 0, 0 };
    nxg_texture_fill(t, mip, c);
}

void nxg_exec_copy_b2t(const nxg_cmd_t *cmd) {
    const struct nxgpu_texture *t = cmd->u.ctex.tex;
    const nxgpu_rect_t *r = &cmd->u.ctex.region;
    for (uint32_t y = 0; y < r->height; y++)
        memcpy(texel_ptr(t, cmd->u.ctex.mip, (uint32_t)r->x, (uint32_t)r->y + y),
               cmd->u.ctex.buf->data + cmd->u.ctex.offset + (uint64_t)y * cmd->u.ctex.bytes_per_row,
               (size_t)r->width * t->bpp);
}

void nxg_exec_copy_t2b(const nxg_cmd_t *cmd) {
    const struct nxgpu_texture *t = cmd->u.ctex.tex;
    const nxgpu_rect_t *r = &cmd->u.ctex.region;
    for (uint32_t y = 0; y < r->height; y++)
        memcpy(cmd->u.ctex.buf->data + cmd->u.ctex.offset + (uint64_t)y * cmd->u.ctex.bytes_per_row,
               texel_ptr(t, cmd->u.ctex.mip, (uint32_t)r->x, (uint32_t)r->y + y),
               (size_t)r->width * t->bpp);
}

/* ---- Vertex formats ---- */

uint32_t nxg_vertex_format_size(uint32_t f) {
    switch (f) {
    case NXGPU_VERTEX_F32x1: case NXGPU_VERTEX_I32x1: case NXGPU_VERTEX_U32x1: case NXGPU_VERTEX_U8x4_NORM: return 4;
    case NXGPU_VERTEX_F32x2: case NXGPU_VERTEX_I32x2: case NXGPU_VERTEX_U32x2: return 8;
    case NXGPU_VERTEX_F32x3: case NXGPU_VERTEX_I32x3: case NXGPU_VERTEX_U32x3: return 12;
    case NXGPU_VERTEX_F32x4: case NXGPU_VERTEX_I32x4: case NXGPU_VERTEX_U32x4: return 16;
    default: return 0;
    }
}

/* The NXIR type a vertex format feeds, 0 for an unknown format. */
uint8_t nxg_vertex_format_type(uint32_t f) {
    switch (f) {
    case NXGPU_VERTEX_F32x1: return NXIR_TYPE(NXIR_F32, 1);
    case NXGPU_VERTEX_F32x2: return NXIR_TYPE(NXIR_F32, 2);
    case NXGPU_VERTEX_F32x3: return NXIR_TYPE(NXIR_F32, 3);
    case NXGPU_VERTEX_F32x4: case NXGPU_VERTEX_U8x4_NORM: return NXIR_TYPE(NXIR_F32, 4);
    case NXGPU_VERTEX_I32x1: return NXIR_TYPE(NXIR_I32, 1);
    case NXGPU_VERTEX_I32x2: return NXIR_TYPE(NXIR_I32, 2);
    case NXGPU_VERTEX_I32x3: return NXIR_TYPE(NXIR_I32, 3);
    case NXGPU_VERTEX_I32x4: return NXIR_TYPE(NXIR_I32, 4);
    case NXGPU_VERTEX_U32x1: return NXIR_TYPE(NXIR_U32, 1);
    case NXGPU_VERTEX_U32x2: return NXIR_TYPE(NXIR_U32, 2);
    case NXGPU_VERTEX_U32x3: return NXIR_TYPE(NXIR_U32, 3);
    case NXGPU_VERTEX_U32x4: return NXIR_TYPE(NXIR_U32, 4);
    default: return 0;
    }
}

/* ====================================================================== */
/* NXIR interpreter                                                        */
/* ====================================================================== */

void nxg_shader_link(struct nxgpu_shader *sh) {
    const uint8_t *ins = sh->code + sh->info.inst_off;
    uint32_t n = sh->info.n_inst;
    int32_t st[NXIR_MAX_NEST + 1];
    int sp = 0;
    for (uint32_t i = 0; i < n; i++) { sh->else_of[i] = -1; sh->end_of[i] = -1; }
    for (uint32_t i = 0; i < n; i++) {
        uint32_t op = nxir_rd16(ins + (size_t)i * NXIR_INST_SIZE);
        if (op == NXIR_OP_IF || op == NXIR_OP_LOOP) {
            if (sp < (int)NXIR_MAX_NEST) st[sp++] = (int32_t)i;
        } else if (op == NXIR_OP_ELSE) {
            if (sp > 0) sh->else_of[st[sp - 1]] = (int32_t)i;
        } else if (op == NXIR_OP_ENDIF || op == NXIR_OP_ENDLOOP) {
            if (sp > 0) {
                int32_t s = st[--sp];
                sh->end_of[s] = (int32_t)i;
                if (sh->else_of[s] >= 0) sh->end_of[sh->else_of[s]] = (int32_t)i;
            }
        }
    }
}

static uint32_t f2i_sat(float f) {
    if (f != f) return 0u;
    if (f >= 2147483648.0f) return 0x7FFFFFFFu;
    if (f <= -2147483648.0f) return 0x80000000u;
    return (uint32_t)(int32_t)f;
}
static uint32_t f2u_sat(float f) {
    if (f != f || f <= 0.0f) return 0u;
    if (f >= 4294967296.0f) return 0xFFFFFFFFu;
    return (uint32_t)f;
}

static uint32_t bin_op(uint32_t op, uint32_t base, uint32_t x, uint32_t y) {
    if (base == NXIR_F32) {
        float a = as_f(x), b = as_f(y);
        switch (op) {
        case NXIR_OP_ADD: return as_u(a + b);
        case NXIR_OP_SUB: return as_u(a - b);
        case NXIR_OP_MUL: return as_u(a * b);
        case NXIR_OP_DIV: return as_u(a / b);
        case NXIR_OP_MIN: return as_u(a < b ? a : b);
        default:          return as_u(a > b ? a : b);
        }
    } else {
        int sgn = base == NXIR_I32;
        switch (op) {
        case NXIR_OP_ADD: return x + y;
        case NXIR_OP_SUB: return x - y;
        case NXIR_OP_MUL: return x * y;
        case NXIR_OP_DIV:
            if (y == 0u) return 0u;
            if (sgn) {
                if ((int32_t)x == INT32_MIN && (int32_t)y == -1) return x;
                return (uint32_t)((int32_t)x / (int32_t)y);
            }
            return x / y;
        case NXIR_OP_MIN: return sgn ? ((int32_t)x < (int32_t)y ? x : y) : (x < y ? x : y);
        default:          return sgn ? ((int32_t)x > (int32_t)y ? x : y) : (x > y ? x : y);
        }
    }
}

static uint32_t cmp_op(uint32_t op, uint32_t base, uint32_t x, uint32_t y) {
    if (base == NXIR_F32) {
        float a = as_f(x), b = as_f(y);
        switch (op) { case NXIR_OP_EQ: return a == b; case NXIR_OP_NE: return a != b;
                      case NXIR_OP_LT: return a < b; default: return a <= b; }
    }
    if (base == NXIR_I32) {
        int32_t a = (int32_t)x, b = (int32_t)y;
        switch (op) { case NXIR_OP_EQ: return a == b; case NXIR_OP_NE: return a != b;
                      case NXIR_OP_LT: return a < b; default: return a <= b; }
    }
    switch (op) { case NXIR_OP_EQ: return x == y; case NXIR_OP_NE: return x != y;
                  case NXIR_OP_LT: return x < y; default: return x <= y; }
}

static int wrap_coord(int64_t i, int64_t n, uint32_t mode) {
    if (mode == NXGPU_ADDRESS_REPEAT) { i %= n; if (i < 0) i += n; return (int)i; }
    if (mode == NXGPU_ADDRESS_MIRROR) {
        int64_t m = i % (2 * n);
        if (m < 0) m += 2 * n;
        return (int)(m >= n ? 2 * n - 1 - m : m);
    }
    return (int)(i < 0 ? 0 : (i >= n ? n - 1 : i));
}

static void fetch_texel(const struct nxgpu_texture *t, const struct nxgpu_sampler *s, int64_t x, int64_t y, float o[4]) {
    uint32_t xi = (uint32_t)wrap_coord(x, t->mip_w[0], s->desc.address_u);
    uint32_t yi = (uint32_t)wrap_coord(y, t->mip_h[0], s->desc.address_v);
    nxg_pixel_unpack(t->desc.format, texel_ptr(t, 0, xi, yi), o);
}

static void sample_tex(const struct nxgpu_texture *t, const struct nxgpu_sampler *s, float u, float v, float out[4]) {
    float fu = clampf(u, -1.0e6f, 1.0e6f) * (float)t->mip_w[0];
    float fv = clampf(v, -1.0e6f, 1.0e6f) * (float)t->mip_h[0];
    if (s->desc.mag_filter == NXGPU_FILTER_NEAREST) {
        fetch_texel(t, s, (int64_t)floorf(fu), (int64_t)floorf(fv), out);
    } else {
        float x = fu - 0.5f, y = fv - 0.5f, x0f = floorf(x), y0f = floorf(y);
        float fx = x - x0f, fy = y - y0f, a[4], b[4], c[4], d[4];
        int64_t x0 = (int64_t)x0f, y0 = (int64_t)y0f;
        fetch_texel(t, s, x0, y0, a);         fetch_texel(t, s, x0 + 1, y0, b);
        fetch_texel(t, s, x0, y0 + 1, c);     fetch_texel(t, s, x0 + 1, y0 + 1, d);
        for (int k = 0; k < 4; k++) {
            float top = a[k] + (b[k] - a[k]) * fx, bot = c[k] + (d[k] - c[k]) * fx;
            out[k] = top + (bot - top) * fy;
        }
    }
}

int nxg_run_shader(nxg_shader_ctx_t *c) {
    const struct nxgpu_shader *sh = c->sh;
    const uint8_t *regty = sh->code + sh->info.reg_off;
    const uint8_t *ins = sh->code + sh->info.inst_off;
    uint32_t n = sh->info.n_inst, pc = 0;
    uint64_t steps = 0;
    nxg_val R[NXIR_MAX_REGS];
    int32_t ls[NXIR_MAX_NEST + 1];
    uint32_t lc[NXIR_MAX_NEST + 1], lb[NXIR_MAX_NEST + 1];
    int lsp = 0;

    for (uint32_t i = 0; i < sh->info.n_regs; i++) { R[i].v[0] = R[i].v[1] = R[i].v[2] = R[i].v[3] = 0; }

    for (;;) {
        const uint8_t *ip;
        uint32_t op, dst, a, b, cc, aux, imm, td, base, lanes;
        nxg_val o;
        if (pc >= n || ++steps > sh->info.cost) return -1;
        ip = ins + (size_t)pc * NXIR_INST_SIZE;
        op = nxir_rd16(ip); dst = nxir_rd16(ip + 2); a = nxir_rd16(ip + 4); b = nxir_rd16(ip + 6);
        cc = nxir_rd16(ip + 8); aux = nxir_rd16(ip + 10); imm = nxir_rd32(ip + 12);
        td = dst < sh->info.n_regs ? regty[dst] : 0u;
        base = NXIR_TYPE_BASE(td); lanes = NXIR_TYPE_LANES(td);
        o.v[0] = o.v[1] = o.v[2] = o.v[3] = 0;

        switch (op) {
        case NXIR_OP_CONST: o.v[0] = imm; break;
        case NXIR_OP_MOV: o = R[a]; break;
        case NXIR_OP_ADD: case NXIR_OP_SUB: case NXIR_OP_MUL: case NXIR_OP_DIV:
        case NXIR_OP_MIN: case NXIR_OP_MAX:
            for (uint32_t k = 0; k < lanes; k++) o.v[k] = bin_op(op, base, R[a].v[k], R[b].v[k]);
            break;
        case NXIR_OP_NEG:
            for (uint32_t k = 0; k < lanes; k++) o.v[k] = base == NXIR_F32 ? as_u(-as_f(R[a].v[k])) : 0u - R[a].v[k];
            break;
        case NXIR_OP_ABS:
            for (uint32_t k = 0; k < lanes; k++)
                o.v[k] = base == NXIR_F32 ? as_u(fabsf(as_f(R[a].v[k])))
                                          : ((int32_t)R[a].v[k] < 0 ? 0u - R[a].v[k] : R[a].v[k]);
            break;
        case NXIR_OP_SQRT: for (uint32_t k = 0; k < lanes; k++) o.v[k] = as_u(sqrtf(as_f(R[a].v[k]))); break;
        case NXIR_OP_FLOOR: for (uint32_t k = 0; k < lanes; k++) o.v[k] = as_u(floorf(as_f(R[a].v[k]))); break;
        case NXIR_OP_FMA:
            for (uint32_t k = 0; k < lanes; k++) o.v[k] = as_u(as_f(R[a].v[k]) * as_f(R[b].v[k]) + as_f(R[cc].v[k]));
            break;
        case NXIR_OP_DOT: {
            float s = 0.0f;
            for (uint32_t k = 0; k < NXIR_TYPE_LANES(regty[a]); k++) s += as_f(R[a].v[k]) * as_f(R[b].v[k]);
            o.v[0] = as_u(s);
            break;
        }
        case NXIR_OP_EQ: case NXIR_OP_NE: case NXIR_OP_LT: case NXIR_OP_LE:
            for (uint32_t k = 0; k < lanes; k++) o.v[k] = cmp_op(op, NXIR_TYPE_BASE(regty[a]), R[a].v[k], R[b].v[k]);
            break;
        case NXIR_OP_AND: for (uint32_t k = 0; k < lanes; k++) o.v[k] = R[a].v[k] & R[b].v[k]; break;
        case NXIR_OP_OR:  for (uint32_t k = 0; k < lanes; k++) o.v[k] = R[a].v[k] | R[b].v[k]; break;
        case NXIR_OP_NOT: for (uint32_t k = 0; k < lanes; k++) o.v[k] = !R[a].v[k]; break;
        case NXIR_OP_SELECT:
            for (uint32_t k = 0; k < lanes; k++) o.v[k] = R[a].v[k] ? R[b].v[k] : R[cc].v[k];
            break;
        case NXIR_OP_CAST: {
            uint32_t sb = NXIR_TYPE_BASE(regty[a]);
            for (uint32_t k = 0; k < lanes; k++) {
                uint32_t v = R[a].v[k];
                if (sb == NXIR_F32) o.v[k] = base == NXIR_I32 ? f2i_sat(as_f(v)) : f2u_sat(as_f(v));
                else if (base == NXIR_F32) o.v[k] = as_u(sb == NXIR_I32 ? (float)(int32_t)v : (float)v);
                else o.v[k] = v;
            }
            break;
        }
        case NXIR_OP_EXTRACT: o.v[0] = R[a].v[aux]; break;
        case NXIR_OP_COMPOSE: {
            uint32_t srcs[4]; srcs[0] = a; srcs[1] = b; srcs[2] = cc; srcs[3] = aux;
            for (uint32_t k = 0; k < lanes; k++) o.v[k] = R[srcs[k]].v[0];
            break;
        }
        case NXIR_OP_LOAD_IN: o = c->in[aux]; break;
        case NXIR_OP_STORE_OUT: c->out[aux] = R[a]; pc++; continue;
        case NXIR_OP_LOAD_UNI:
            for (uint32_t k = 0; k < lanes; k++) memcpy(&o.v[k], c->uni[aux] + imm + 4u * k, 4);
            break;
        case NXIR_OP_SAMPLE: {
            float rgba[4];
            sample_tex(c->tex[aux], c->samp[imm], as_f(R[a].v[0]), as_f(R[a].v[1]), rgba);
            for (uint32_t k = 0; k < 4; k++) o.v[k] = as_u(rgba[k]);
            break;
        }
        case NXIR_OP_IF:
            if (!R[a].v[0]) pc = sh->else_of[pc] >= 0 ? (uint32_t)sh->else_of[pc] + 1u : (uint32_t)sh->end_of[pc];
            else pc++;
            continue;
        case NXIR_OP_ELSE: pc = (uint32_t)sh->end_of[pc]; continue;
        case NXIR_OP_ENDIF: pc++; continue;
        case NXIR_OP_LOOP: ls[lsp] = (int32_t)pc; lc[lsp] = 0; lb[lsp] = imm; lsp++; pc++; continue;
        case NXIR_OP_ENDLOOP:
            if (++lc[lsp - 1] < lb[lsp - 1]) pc = (uint32_t)ls[lsp - 1] + 1u; else { lsp--; pc++; }
            continue;
        case NXIR_OP_BREAK_IF:
            if (R[a].v[0]) { pc = (uint32_t)sh->end_of[ls[lsp - 1]] + 1u; lsp--; } else pc++;
            continue;
        case NXIR_OP_RET: return 0;
        default: return -1;
        }
        R[dst] = o;
        pc++;
    }
}

/* ====================================================================== */
/* Drawing                                                                 */
/* ====================================================================== */

#define MAX_IO NXIR_MAX_IO
#define EPS_W 1.0e-6f

typedef struct {
    float pos[4];
    float vary[NXIR_MAX_USER_SLOT][4];
} vtx_t;

typedef struct { uint8_t dir, sem, slot, type; } ioent_t;

typedef struct {
    nxg_state_t *s;
    const struct nxgpu_pipeline *p;
    nxg_shader_ctx_t vs, fs;
    ioent_t vio[MAX_IO], fio[MAX_IO];
    uint32_t n_vio, n_fio;
    nxg_val vin[MAX_IO], vout[MAX_IO], fin[MAX_IO], fout[MAX_IO];
    int32_t vpos_io;
    nxgpu_viewport_t vp;
    int32_t sx0, sy0, sx1, sy1;          /* pixel bounds: scissor and target */
    int tri_count;
} draw_t;

static void read_io(const struct nxgpu_shader *sh, ioent_t *io, uint32_t *n) {
    const uint8_t *t = sh->code + sh->info.io_off;
    *n = sh->info.n_io;
    for (uint32_t i = 0; i < *n; i++) {
        io[i].dir = t[i * 4]; io[i].sem = t[i * 4 + 1]; io[i].slot = t[i * 4 + 2]; io[i].type = t[i * 4 + 3];
    }
}

static void bind_stage(nxg_shader_ctx_t *c, const struct nxgpu_shader *sh, const nxg_state_t *s) {
    const uint8_t *t = sh->code + sh->info.bind_off;
    c->sh = sh;
    for (uint32_t i = 0; i < sh->info.n_bind; i++) {
        uint32_t kind = t[i * NXIR_BIND_SIZE], num = nxir_rd16(t + i * NXIR_BIND_SIZE + 2);
        c->uni[i] = NULL; c->tex[i] = NULL; c->samp[i] = NULL;
        if (kind == NXIR_BIND_UNIFORM) c->uni[i] = s->bind[num].buf->data + s->bind[num].offset;
        else if (kind == NXIR_BIND_TEXTURE2D) c->tex[i] = s->bind[num].tex;
        else c->samp[i] = s->bind[num].samp;
    }
}

/* Reads one vertex attribute; outside the buffer it reads zeros. */
static void fetch_attrib(const struct nxgpu_buffer *buf, int64_t off, uint32_t format, nxg_val *o) {
    uint32_t size = nxg_vertex_format_size(format);
    uint8_t raw[16];
    o->v[0] = o->v[1] = o->v[2] = o->v[3] = 0;
    if (!buf || off < 0 || (uint64_t)off > buf->size || buf->size - (uint64_t)off < size) return;
    memcpy(raw, buf->data + off, size);
    if (format == NXGPU_VERTEX_U8x4_NORM) {
        for (int k = 0; k < 4; k++) o->v[k] = as_u((float)raw[k] / 255.0f);
    } else {
        for (uint32_t k = 0; k < size / 4u; k++) memcpy(&o->v[k], raw + 4u * k, 4);
    }
}

static int run_vertex(draw_t *d, int64_t vertex_id, int64_t instance_id, vtx_t *out) {
    const struct nxgpu_pipeline *p = d->p;
    for (uint32_t i = 0; i < d->n_vio; i++) {
        d->vin[i].v[0] = d->vin[i].v[1] = d->vin[i].v[2] = d->vin[i].v[3] = 0;
        if (d->vio[i].dir != NXIR_IO_IN) continue;
        for (uint32_t a = 0; a < p->desc.attrib_count; a++) {
            const nxgpu_vertex_attrib_t *at = &p->desc.attribs[a];
            const nxgpu_vertex_buffer_layout_t *vb;
            int64_t idx, off;
            if (at->location != d->vio[i].slot) continue;
            vb = &p->desc.vertex_buffers[at->buffer_slot];
            idx = vb->step == NXGPU_STEP_INSTANCE ? instance_id : vertex_id;
            off = (int64_t)d->s->vb[at->buffer_slot].offset + idx * (int64_t)vb->stride + (int64_t)at->offset;
            fetch_attrib(d->s->vb[at->buffer_slot].buf, off, at->format, &d->vin[i]);
            break;
        }
    }
    d->vs.in = d->vin; d->vs.out = d->vout;
    if (nxg_run_shader(&d->vs) != 0) return -1;
    for (int k = 0; k < 4; k++) out->pos[k] = 0.0f;
    for (uint32_t i = 0; i < d->n_vio; i++) {
        if (d->vio[i].dir != NXIR_IO_OUT) continue;
        if (d->vio[i].sem == NXIR_SEM_POSITION) {
            for (int k = 0; k < 4; k++) out->pos[k] = as_f(d->vout[i].v[k]);
        } else {
            for (int k = 0; k < 4; k++) out->vary[d->vio[i].slot][k] = as_f(d->vout[i].v[k]);
        }
    }
    return 0;
}

/* ---- Clipping ---- */

static float plane_dist(const vtx_t *v, int plane) { return plane == 0 ? v->pos[2] : v->pos[3] - EPS_W; }

static void lerp_vtx(const vtx_t *a, const vtx_t *b, float t, vtx_t *o) {
    for (int k = 0; k < 4; k++) o->pos[k] = a->pos[k] + (b->pos[k] - a->pos[k]) * t;
    for (int s = 0; s < (int)NXIR_MAX_USER_SLOT; s++)
        for (int k = 0; k < 4; k++) o->vary[s][k] = a->vary[s][k] + (b->vary[s][k] - a->vary[s][k]) * t;
}

static int clip_poly(const vtx_t *in, int n, vtx_t *out, int plane) {
    int m = 0;
    for (int i = 0; i < n; i++) {
        const vtx_t *a = &in[i], *b = &in[(i + 1) % n];
        float da = plane_dist(a, plane), db = plane_dist(b, plane);
        int ina = da >= 0.0f, inb = db >= 0.0f;
        if (ina) out[m++] = *a;
        if (ina != inb) lerp_vtx(a, b, da / (da - db), &out[m++]);
    }
    return m;
}

/* ---- Triangle setup and pixel work ---- */

typedef struct {
    int64_t x, y;                        /* 24.8 fixed point */
    float z, invw;
    const float (*vary)[4];
} sv_t;

static int64_t to_fixed(float v) {
    if (v != v) return 0;
    v = v < -1048576.0f ? -1048576.0f : (v > 1048576.0f ? 1048576.0f : v);
    return (int64_t)floorf(v * 256.0f + 0.5f);
}

static int64_t orient(int64_t ax, int64_t ay, int64_t bx, int64_t by, int64_t px, int64_t py) {
    return (bx - ax) * (py - ay) - (by - ay) * (px - ax);
}

static int top_left(int64_t ax, int64_t ay, int64_t bx, int64_t by) {
    int64_t dx = bx - ax, dy = by - ay;
    return dy < 0 || (dy == 0 && dx > 0);
}

static float blend_factor(uint32_t f, const float s[4], const float dd[4], int ch) {
    switch (f) {
    case NXGPU_BLEND_ZERO: return 0.0f;
    case NXGPU_BLEND_ONE: return 1.0f;
    case NXGPU_BLEND_SRC_ALPHA: return s[3];
    case NXGPU_BLEND_ONE_MINUS_SRC_ALPHA: return 1.0f - s[3];
    case NXGPU_BLEND_DST_ALPHA: return dd[3];
    case NXGPU_BLEND_ONE_MINUS_DST_ALPHA: return 1.0f - dd[3];
    case NXGPU_BLEND_SRC_COLOR: return s[ch];
    default: return dd[ch];
    }
}

static float blend_op(uint32_t op, float sv, float dv, float ss, float ds) {
    switch (op) {
    case NXGPU_BLEND_OP_ADD: return sv + dv;
    case NXGPU_BLEND_OP_SUBTRACT: return sv - dv;
    case NXGPU_BLEND_OP_REV_SUBTRACT: return dv - sv;
    case NXGPU_BLEND_OP_MIN: return ss < ds ? ss : ds;
    default: return ss > ds ? ss : ds;
    }
}

static void write_color(draw_t *d, uint32_t slot, int32_t px, int32_t py, const float src[4]) {
    const nxgpu_color_target_t *ct = &d->p->desc.color[slot];
    struct nxgpu_texture *t = d->s->color[slot];
    uint8_t *dst = texel_ptr(t, d->s->color_mip[slot], (uint32_t)px, (uint32_t)py);
    float old[4], res[4];
    uint32_t mask = ct->write_mask ? ct->write_mask : NXGPU_WRITE_ALL;
    if (ct->blend_enable || mask != NXGPU_WRITE_ALL) nxg_pixel_unpack(t->desc.format, dst, old);
    if (ct->blend_enable) {
        for (int k = 0; k < 4; k++) {
            int a = k == 3;
            float fs = blend_factor(a ? ct->src_alpha : ct->src_color, src, old, k);
            float fd = blend_factor(a ? ct->dst_alpha : ct->dst_color, src, old, k);
            res[k] = blend_op(a ? ct->alpha_op : ct->color_op, src[k] * fs, old[k] * fd, src[k], old[k]);
        }
    } else {
        for (int k = 0; k < 4; k++) res[k] = src[k];
    }
    if (mask != NXGPU_WRITE_ALL)
        for (int k = 0; k < 4; k++) if (!(mask & (1u << k))) res[k] = old[k];
    nxg_pixel_pack(t->desc.format, res, dst);
}

static int depth_pass(uint32_t cmp, float z, float cur) {
    switch (cmp) {
    case NXGPU_COMPARE_NEVER: return 0;
    case NXGPU_COMPARE_LESS: return z < cur;
    case NXGPU_COMPARE_EQUAL: return z == cur;
    case NXGPU_COMPARE_LESS_EQUAL: return z <= cur;
    case NXGPU_COMPARE_GREATER: return z > cur;
    case NXGPU_COMPARE_NOT_EQUAL: return z != cur;
    case NXGPU_COMPARE_GREATER_EQUAL: return z >= cur;
    default: return 1;
    }
}

static void raster_tri(draw_t *d, sv_t v[3]) {
    const nxgpu_pipeline_desc_t *pd = &d->p->desc;
    int64_t area = orient(v[0].x, v[0].y, v[1].x, v[1].y, v[2].x, v[2].y);
    int64_t minx, maxx, miny, maxy;
    int front;
    int32_t x0, x1, y0, y1;
    double inv_area;
    int tl[3];

    if (area == 0) return;
    /* In y-down screen space a counter-clockwise triangle (as seen with NDC +y up) has negative area. */
    front = pd->front_face == NXGPU_FRONT_CCW ? area < 0 : area > 0;
    if ((pd->cull == NXGPU_CULL_BACK && !front) || (pd->cull == NXGPU_CULL_FRONT && front)) return;
    if (area < 0) { sv_t t = v[1]; v[1] = v[2]; v[2] = t; area = -area; }

    minx = v[0].x; maxx = v[0].x; miny = v[0].y; maxy = v[0].y;
    for (int i = 1; i < 3; i++) {
        if (v[i].x < minx) minx = v[i].x;
        if (v[i].x > maxx) maxx = v[i].x;
        if (v[i].y < miny) miny = v[i].y;
        if (v[i].y > maxy) maxy = v[i].y;
    }
    x0 = (int32_t)(minx >> 8); x1 = (int32_t)(maxx >> 8);
    y0 = (int32_t)(miny >> 8); y1 = (int32_t)(maxy >> 8);
    if (x0 < d->sx0) x0 = d->sx0;
    if (y0 < d->sy0) y0 = d->sy0;
    if (x1 > d->sx1 - 1) x1 = d->sx1 - 1;
    if (y1 > d->sy1 - 1) y1 = d->sy1 - 1;
    if (x0 > x1 || y0 > y1) return;

    tl[0] = top_left(v[1].x, v[1].y, v[2].x, v[2].y);
    tl[1] = top_left(v[2].x, v[2].y, v[0].x, v[0].y);
    tl[2] = top_left(v[0].x, v[0].y, v[1].x, v[1].y);
    inv_area = 1.0 / (double)area;
    d->tri_count++;

    for (int32_t py = y0; py <= y1; py++) {
        for (int32_t px = x0; px <= x1; px++) {
            int64_t cx = (int64_t)px * 256 + 128, cy = (int64_t)py * 256 + 128;
            int64_t w0 = orient(v[1].x, v[1].y, v[2].x, v[2].y, cx, cy);
            int64_t w1 = orient(v[2].x, v[2].y, v[0].x, v[0].y, cx, cy);
            int64_t w2 = orient(v[0].x, v[0].y, v[1].x, v[1].y, cx, cy);
            double l0, l1, l2, ip0, ip1, ip2, sum;
            float z, a0, a1, a2;
            int has_depth = d->s->depth != NULL && pd->depth_format != NXGPU_FORMAT_UNDEFINED;
            uint8_t *dp = NULL;

            if (!(w0 > 0 || (w0 == 0 && tl[0]))) continue;
            if (!(w1 > 0 || (w1 == 0 && tl[1]))) continue;
            if (!(w2 > 0 || (w2 == 0 && tl[2]))) continue;
            l0 = (double)w0 * inv_area; l1 = (double)w1 * inv_area; l2 = (double)w2 * inv_area;
            z = (float)(l0 * v[0].z + l1 * v[1].z + l2 * v[2].z);
            if (!(z >= 0.0f && z <= 1.0f)) continue;
            if (has_depth) {
                float cur;
                dp = texel_ptr(d->s->depth, 0, (uint32_t)px, (uint32_t)py);
                memcpy(&cur, dp, 4);
                if (pd->depth_test && !depth_pass(pd->depth_compare, z, cur)) continue;
            }

            ip0 = l0 * v[0].invw; ip1 = l1 * v[1].invw; ip2 = l2 * v[2].invw;
            sum = ip0 + ip1 + ip2;
            if (!(sum > 0.0)) continue;
            a0 = (float)(ip0 / sum); a1 = (float)(ip1 / sum); a2 = (float)(ip2 / sum);

            for (uint32_t i = 0; i < d->n_fio; i++) {
                d->fin[i].v[0] = d->fin[i].v[1] = d->fin[i].v[2] = d->fin[i].v[3] = 0;
                if (d->fio[i].dir != NXIR_IO_IN) continue;
                for (int k = 0; k < 4; k++)
                    d->fin[i].v[k] = as_u(a0 * v[0].vary[d->fio[i].slot][k] +
                                          a1 * v[1].vary[d->fio[i].slot][k] +
                                          a2 * v[2].vary[d->fio[i].slot][k]);
            }
            d->fs.in = d->fin; d->fs.out = d->fout;
            if (nxg_run_shader(&d->fs) != 0) continue;

            if (has_depth && pd->depth_write) memcpy(dp, &z, 4);
            for (uint32_t i = 0; i < d->n_fio; i++) {
                float rgba[4];
                uint32_t slot;
                if (d->fio[i].dir != NXIR_IO_OUT || d->fio[i].sem != NXIR_SEM_COLOR) continue;
                slot = d->fio[i].slot;
                if (slot >= d->s->color_count || pd->color[slot].format == NXGPU_FORMAT_UNDEFINED) continue;
                for (int k = 0; k < 4; k++) rgba[k] = as_f(d->fout[i].v[k]);
                write_color(d, slot, px, py, rgba);
            }
        }
    }
}

static void screen_vertex(const draw_t *d, const vtx_t *v, sv_t *o) {
    float invw = 1.0f / v->pos[3];
    float nx = v->pos[0] * invw, ny = v->pos[1] * invw, nz = v->pos[2] * invw;
    o->x = to_fixed(d->vp.x + (nx * 0.5f + 0.5f) * d->vp.width);
    o->y = to_fixed(d->vp.y + (0.5f - ny * 0.5f) * d->vp.height);
    o->z = d->vp.min_depth + nz * (d->vp.max_depth - d->vp.min_depth);
    o->invw = invw;
    o->vary = v->vary;
}

static void draw_triangle(draw_t *d, const vtx_t tri[3]) {
    vtx_t a[8], b[8];
    int n = 3;
    for (int i = 0; i < 3; i++) {
        for (int k = 0; k < 4; k++) if (tri[i].pos[k] != tri[i].pos[k]) return;   /* NaN position: drop */
        a[i] = tri[i];
    }
    n = clip_poly(a, n, b, 0);
    if (n < 3) return;
    n = clip_poly(b, n, a, 1);
    if (n < 3) return;
    for (int i = 1; i + 1 < n; i++) {
        sv_t sv[3];
        screen_vertex(d, &a[0], &sv[0]);
        screen_vertex(d, &a[i], &sv[1]);
        screen_vertex(d, &a[i + 1], &sv[2]);
        raster_tri(d, sv);
    }
}

void nxg_exec_draw(nxg_state_t *s, const nxg_cmd_t *cmd, int indexed) {
    static draw_t d;   /* large; the backend is single threaded */
    const nxgpu_pipeline_desc_t *pd = &s->pipe->desc;
    uint32_t count = cmd->u.draw.count, instances = cmd->u.draw.instances;
    uint32_t nprims;

    memset(&d, 0, sizeof d);
    d.s = s; d.p = s->pipe;
    read_io(s->pipe->vs, d.vio, &d.n_vio);
    read_io(s->pipe->fs, d.fio, &d.n_fio);
    bind_stage(&d.vs, s->pipe->vs, s);
    bind_stage(&d.fs, s->pipe->fs, s);
    d.vp = s->viewport;
    d.sx0 = s->scissor.x < 0 ? 0 : s->scissor.x;
    d.sy0 = s->scissor.y < 0 ? 0 : s->scissor.y;
    d.sx1 = (int32_t)((int64_t)s->scissor.x + (int64_t)s->scissor.width > (int64_t)s->width ? s->width
                      : (uint32_t)((int64_t)s->scissor.x + (int64_t)s->scissor.width));
    d.sy1 = (int32_t)((int64_t)s->scissor.y + (int64_t)s->scissor.height > (int64_t)s->height ? s->height
                      : (uint32_t)((int64_t)s->scissor.y + (int64_t)s->scissor.height));

    if (count < 3u) return;
    nprims = pd->topology == NXGPU_TOPOLOGY_TRIANGLE_STRIP ? count - 2u : count / 3u;

    for (uint32_t inst = 0; inst < instances; inst++) {
        for (uint32_t pr = 0; pr < nprims; pr++) {
            uint32_t k[3];
            vtx_t tri[3];
            int ok = 1;
            if (pd->topology == NXGPU_TOPOLOGY_TRIANGLE_STRIP) {
                k[0] = pr & 1u ? pr + 1u : pr; k[1] = pr & 1u ? pr : pr + 1u; k[2] = pr + 2u;
            } else {
                k[0] = pr * 3u; k[1] = pr * 3u + 1u; k[2] = pr * 3u + 2u;
            }
            for (int i = 0; i < 3 && ok; i++) {
                int64_t vid = (int64_t)cmd->u.draw.first + (int64_t)k[i];
                if (indexed) {
                    uint32_t idx = 0;
                    uint64_t off = s->ib.offset + (uint64_t)vid * (s->ib.bits / 8u);
                    if (s->ib.bits == 16u) { uint16_t t; memcpy(&t, s->ib.buf->data + off, 2); idx = t; }
                    else memcpy(&idx, s->ib.buf->data + off, 4);
                    vid = (int64_t)idx + (int64_t)cmd->u.draw.base_vertex;
                }
                ok = run_vertex(&d, vid, (int64_t)cmd->u.draw.first_instance + (int64_t)inst, &tri[i]) == 0;
            }
            if (ok) draw_triangle(&d, tri);
        }
    }
}
