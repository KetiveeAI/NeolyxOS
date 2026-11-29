/*
 * NXGPU software backend - objects, command recording, submit, swapchains
 *
 * See nxgpu_soft.h for the layout and nxgpu.h for the API contract. This file
 * owns the lifetime rules:
 *   - Every handle is checked against a process-wide registry before it is
 *     touched, so a null, foreign, destroyed or garbage handle returns
 *     NXGPU_ERR_INVALID_ARG instead of crashing. (A destroyed object whose
 *     memory has been reused for a new object of the same type at the same
 *     address is indistinguishable from the new object; that is the usual
 *     limit of handle checking.)
 *   - Recording a command retains every object it names. Destroying an
 *     object while a command buffer still names it is safe.
 *   - A command buffer is validated in full at submit (process() with
 *     execute = 0) and only then run (execute = 1). A submit that fails
 *     validation runs nothing and does not consume the buffer.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxgpu_soft.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ====================================================================== */
/* Handle registry                                                         */
/* ====================================================================== */

#define TOMB ((const void *)1)

static const void **g_tab;
static size_t g_cap, g_used, g_live;

static size_t hash_ptr(const void *p) {
    uint64_t x = (uint64_t)(uintptr_t)p;
    x ^= x >> 17;
    x *= 0x9E3779B97F4A7C15ull;
    return (size_t)(x >> 20);
}

static int reg_rehash(size_t cap) {
    const void **n = (const void **)calloc(cap, sizeof *n);
    if (!n) return -1;
    for (size_t i = 0; i < g_cap; i++) {
        const void *p = g_tab[i];
        if (p && p != TOMB) {
            size_t h = hash_ptr(p) & (cap - 1u);
            while (n[h]) h = (h + 1u) & (cap - 1u);
            n[h] = p;
        }
    }
    free((void *)g_tab);
    g_tab = n; g_cap = cap; g_used = g_live;
    return 0;
}

static int reg_add(const void *p) {
    size_t h;
    if ((g_used + 1u) * 2u > g_cap && reg_rehash(g_cap ? (g_live * 4u > g_cap ? g_cap * 2u : g_cap) : 64u) != 0) return -1;
    h = hash_ptr(p) & (g_cap - 1u);
    while (g_tab[h] && g_tab[h] != TOMB) h = (h + 1u) & (g_cap - 1u);
    if (!g_tab[h]) g_used++;
    g_tab[h] = p;
    g_live++;
    return 0;
}

static void reg_remove(const void *p) {
    size_t h;
    if (!g_cap) return;
    h = hash_ptr(p) & (g_cap - 1u);
    while (g_tab[h]) {
        if (g_tab[h] == p) { g_tab[h] = TOMB; g_live--; return; }
        h = (h + 1u) & (g_cap - 1u);
    }
}

static int reg_has(const void *p) {
    size_t h;
    if (!g_cap || !p) return 0;
    h = hash_ptr(p) & (g_cap - 1u);
    while (g_tab[h]) {
        if (g_tab[h] == p) return 1;
        h = (h + 1u) & (g_cap - 1u);
    }
    return 0;
}

/* The object behind a user handle, or NULL: not registered, wrong type,
 * already destroyed, or (when dev is given) from another device. */
static void *get(const void *handle, uint32_t type, const struct nxgpu_device *dev) {
    const nxg_obj_t *o;
    if (!reg_has(handle)) return NULL;
    o = (const nxg_obj_t *)handle;
    if (o->type != type || !o->user_alive) return NULL;
    if (dev && o->dev != dev) return NULL;
    return (void *)handle;
}

/* ====================================================================== */
/* Object lifetime                                                         */
/* ====================================================================== */

void nxg_set_error(struct nxgpu_device *dev, const char *msg) {
    size_t n = strlen(msg);
    if (n >= sizeof dev->err) n = sizeof dev->err - 1u;
    memcpy(dev->err, msg, n);
    dev->err[n] = 0;
}

static void *obj_new(uint32_t type, size_t size, struct nxgpu_device *dev) {
    nxg_obj_t *o = (nxg_obj_t *)calloc(1, size);
    if (!o) return NULL;
    o->type = type; o->refs = 1; o->user_alive = 1; o->dev = dev;
    if (reg_add(o) != 0) { free(o); return NULL; }
    if (type != NXG_OBJ_DEVICE) dev->o.refs++;
    return o;
}

static void obj_release(nxg_obj_t *o);

static void obj_free(nxg_obj_t *o) {
    struct nxgpu_device *dev = o->dev;
    const uint32_t type = o->type;
    reg_remove(o);
    switch (o->type) {
    case NXG_OBJ_DEVICE: reg_remove(&((struct nxgpu_device *)o)->queue); break;
    case NXG_OBJ_BUFFER: free(((struct nxgpu_buffer *)o)->data); break;
    case NXG_OBJ_TEXTURE: {
        struct nxgpu_texture *t = (struct nxgpu_texture *)o;
        for (uint32_t i = 0; i < NXG_MAX_TEXTURE_MIPS; i++) free(t->mip[i]);
        break;
    }
    case NXG_OBJ_SHADER: {
        struct nxgpu_shader *s = (struct nxgpu_shader *)o;
        free(s->code); free(s->else_of); free(s->end_of);
        break;
    }
    case NXG_OBJ_PIPELINE: {
        struct nxgpu_pipeline *p = (struct nxgpu_pipeline *)o;
        if (p->vs) obj_release(&p->vs->o);
        if (p->fs) obj_release(&p->fs->o);
        break;
    }
    case NXG_OBJ_CMDBUF: {
        struct nxgpu_cmdbuf *cb = (struct nxgpu_cmdbuf *)o;
        for (uint32_t i = 0; i < cb->n_refs; i++) obj_release(cb->refs[i]);
        free(cb->refs); free(cb->cmds);
        break;
    }
    case NXG_OBJ_SWAPCHAIN: {
        struct nxgpu_swapchain *sc = (struct nxgpu_swapchain *)o;
        for (uint32_t i = 0; i < 4u; i++)
            if (sc->images[i]) { sc->images[i]->o.user_alive = 0; obj_release(&sc->images[i]->o); }
        break;
    }
    default: break;
    }
    free(o);
    if (type != NXG_OBJ_DEVICE) obj_release(&dev->o);   /* a child gives back its reference on the device */
}

static void obj_release(nxg_obj_t *o) {
    if (o && --o->refs == 0u) obj_free(o);
}

/* The owner gives up its handle. The object lives on while commands use it. */
static void obj_destroy(nxg_obj_t *o) {
    if (!o->user_alive) return;
    o->user_alive = 0;
    obj_release(o);
}

/* Copy a caller descriptor of unknown (older) size into a zeroed current one. */
static int take_desc(void *dst, size_t dst_size, const void *src) {
    uint32_t ss;
    if (!src) return -1;
    memcpy(&ss, src, 4);
    if (ss < 4u || ss > 65536u) return -1;
    memset(dst, 0, dst_size);
    memcpy(dst, src, ss < dst_size ? ss : dst_size);
    memcpy(dst, &(uint32_t){ (uint32_t)dst_size }, 4);
    return 0;
}

static void err_num(struct nxgpu_device *dev, const char *prefix, const char *msg, uint32_t n) {
    char buf[160], digits[12];
    size_t o = 0, l;
    int nd = 0;
    uint32_t v = n;
    do { digits[nd++] = (char)('0' + v % 10u); v /= 10u; } while (v && nd < 11);
    l = strlen(prefix); if (l > 40) l = 40; memcpy(buf, prefix, l); o += l;
    l = strlen(msg); if (o + l > 120) l = 120 - o; memcpy(buf + o, msg, l); o += l;
    memcpy(buf + o, " (item ", 7); o += 7;
    while (nd) buf[o++] = digits[--nd];
    buf[o++] = ')'; buf[o] = 0;
    nxg_set_error(dev, buf);
}

/* ====================================================================== */
/* Device                                                                  */
/* ====================================================================== */

nxgpu_status_t nxgpu_device_create(const nxgpu_device_desc_t *desc, nxgpu_device_t **out) {
    nxgpu_device_desc_t d;
    struct nxgpu_device *dev;
    if (!out) return NXGPU_ERR_INVALID_ARG;
    *out = NULL;
    if (desc) { if (take_desc(&d, sizeof d, desc) != 0) return NXGPU_ERR_INVALID_ARG; }
    else { memset(&d, 0, sizeof d); }
    if (d.backend != NXGPU_BACKEND_AUTO && d.backend != NXGPU_BACKEND_SOFTWARE) return NXGPU_ERR_UNSUPPORTED;
    if (d.flags & ~NXGPU_DEVICE_VALIDATION) return NXGPU_ERR_INVALID_ARG;
    dev = (struct nxgpu_device *)calloc(1, sizeof *dev);
    if (!dev) return NXGPU_ERR_NO_MEMORY;
    dev->o.type = NXG_OBJ_DEVICE; dev->o.refs = 1; dev->o.user_alive = 1; dev->o.dev = dev;
    dev->backend = NXGPU_BACKEND_SOFTWARE; dev->flags = d.flags;
    dev->queue.o.type = NXG_OBJ_QUEUE; dev->queue.o.refs = 1; dev->queue.o.user_alive = 1; dev->queue.o.dev = dev;
    if (reg_add(dev) != 0 || reg_add(&dev->queue) != 0) {
        reg_remove(dev); reg_remove(&dev->queue); free(dev);
        return NXGPU_ERR_NO_MEMORY;
    }
    dev->info.struct_size = sizeof dev->info;
    dev->info.backend = NXGPU_BACKEND_SOFTWARE;
    memcpy(dev->info.name, "NeolyxOS Software Renderer", 27);
    dev->info.max_texture_dim = NXG_MAX_TEXTURE_DIM;
    dev->info.max_texture_mips = NXG_MAX_TEXTURE_MIPS;
    dev->info.max_buffer_size = NXG_MAX_ALLOC_BYTES;
    dev->info.max_color_attachments = NXGPU_MAX_COLOR_ATTACHMENTS;
    dev->info.max_vertex_buffers = NXGPU_MAX_VERTEX_BUFFERS;
    dev->info.max_vertex_attribs = NXGPU_MAX_VERTEX_ATTRIBS;
    dev->info.max_uniform_bytes = NXIR_MAX_UNIFORM;
    dev->info.max_anisotropy = 1;
    dev->info.supports_float_targets = 1;
    *out = dev;
    return NXGPU_OK;
}

void nxgpu_device_destroy(nxgpu_device_t *h) {
    struct nxgpu_device *dev = (struct nxgpu_device *)get(h, NXG_OBJ_DEVICE, NULL);
    if (!dev) return;
    dev->queue.o.user_alive = 0;
    obj_destroy(&dev->o);
}

nxgpu_status_t nxgpu_device_get_info(const nxgpu_device_t *h, nxgpu_device_info_t *out) {
    const struct nxgpu_device *dev = (const struct nxgpu_device *)get(h, NXG_OBJ_DEVICE, NULL);
    uint32_t ss;
    if (!dev || !out) return NXGPU_ERR_INVALID_ARG;
    ss = out->struct_size;
    if (ss < 4u || ss > sizeof *out) ss = (uint32_t)sizeof *out;
    memcpy(out, &dev->info, ss);
    out->struct_size = ss;
    return NXGPU_OK;
}

const char *nxgpu_last_error(const nxgpu_device_t *h) {
    const struct nxgpu_device *dev = (const struct nxgpu_device *)get(h, NXG_OBJ_DEVICE, NULL);
    return dev ? dev->err : "invalid device handle";
}

nxgpu_status_t nxgpu_device_get_queue(nxgpu_device_t *h, uint32_t type, nxgpu_queue_t **out) {
    struct nxgpu_device *dev = (struct nxgpu_device *)get(h, NXG_OBJ_DEVICE, NULL);
    if (!dev || !out) return NXGPU_ERR_INVALID_ARG;
    *out = NULL;
    if (type == NXGPU_QUEUE_COMPUTE) return NXGPU_ERR_UNSUPPORTED;
    if (type != NXGPU_QUEUE_GRAPHICS) return NXGPU_ERR_INVALID_ARG;
    *out = &dev->queue;
    return NXGPU_OK;
}

/* ====================================================================== */
/* Buffers, textures, samplers                                             */
/* ====================================================================== */

nxgpu_status_t nxgpu_buffer_create(nxgpu_device_t *h, const nxgpu_buffer_desc_t *desc, nxgpu_buffer_t **out) {
    struct nxgpu_device *dev = (struct nxgpu_device *)get(h, NXG_OBJ_DEVICE, NULL);
    nxgpu_buffer_desc_t d;
    struct nxgpu_buffer *b;
    if (!dev || !out) return NXGPU_ERR_INVALID_ARG;
    *out = NULL;
    if (take_desc(&d, sizeof d, desc) != 0) return NXGPU_ERR_INVALID_ARG;
    if (d.size == 0u || d.size > NXG_MAX_ALLOC_BYTES) { nxg_set_error(dev, "buffer size is 0 or too large"); return NXGPU_ERR_OUT_OF_RANGE; }
    if (d.usage == 0u || (d.usage & ~0x1Fu) || d.memory > NXGPU_MEM_READBACK) { nxg_set_error(dev, "bad buffer usage or memory type"); return NXGPU_ERR_INVALID_ARG; }
    b = (struct nxgpu_buffer *)obj_new(NXG_OBJ_BUFFER, sizeof *b, dev);
    if (!b) return NXGPU_ERR_NO_MEMORY;
    b->data = (uint8_t *)calloc(1, (size_t)d.size);
    if (!b->data) { b->o.user_alive = 0; obj_release(&b->o); return NXGPU_ERR_NO_MEMORY; }
    b->size = d.size; b->usage = d.usage; b->memory = d.memory;
    *out = b;
    return NXGPU_OK;
}

void nxgpu_buffer_destroy(nxgpu_buffer_t *h) {
    struct nxgpu_buffer *b = (struct nxgpu_buffer *)get(h, NXG_OBJ_BUFFER, NULL);
    if (b) obj_destroy(&b->o);
}

void *nxgpu_buffer_contents(nxgpu_buffer_t *h) {
    struct nxgpu_buffer *b = (struct nxgpu_buffer *)get(h, NXG_OBJ_BUFFER, NULL);
    return (b && b->memory != NXGPU_MEM_GPU_ONLY) ? b->data : NULL;
}

uint64_t nxgpu_buffer_size(const nxgpu_buffer_t *h) {
    const struct nxgpu_buffer *b = (const struct nxgpu_buffer *)get(h, NXG_OBJ_BUFFER, NULL);
    return b ? b->size : 0u;
}

static nxgpu_status_t texture_alloc(struct nxgpu_device *dev, const nxgpu_texture_desc_t *d, int owned,
                                    struct nxgpu_texture **out) {
    struct nxgpu_texture *t;
    uint64_t total = 0;
    uint32_t bpp = nxgpu_format_bytes(d->format), maxmips = 1;
    uint32_t m = d->width > d->height ? d->width : d->height;
    while (m > 1u) { m >>= 1; maxmips++; }
    if (bpp == 0u || d->format > NXGPU_FORMAT_D32_FLOAT) { nxg_set_error(dev, "unknown texture format"); return NXGPU_ERR_INVALID_ARG; }
    if (d->width == 0u || d->height == 0u || d->width > NXG_MAX_TEXTURE_DIM || d->height > NXG_MAX_TEXTURE_DIM) {
        nxg_set_error(dev, "texture size is 0 or above the device limit"); return NXGPU_ERR_OUT_OF_RANGE;
    }
    if (d->mip_levels > maxmips) { nxg_set_error(dev, "too many mip levels for the texture size"); return NXGPU_ERR_OUT_OF_RANGE; }
    if (d->usage == 0u || (d->usage & ~0xFu)) { nxg_set_error(dev, "bad texture usage"); return NXGPU_ERR_INVALID_ARG; }
    if (d->format == NXGPU_FORMAT_D32_FLOAT && (d->usage & NXGPU_TEXTURE_SAMPLED)) { nxg_set_error(dev, "depth textures cannot be sampled in API 1.0"); return NXGPU_ERR_UNSUPPORTED; }
    t = (struct nxgpu_texture *)obj_new(NXG_OBJ_TEXTURE, sizeof *t, dev);
    if (!t) return NXGPU_ERR_NO_MEMORY;
    t->desc = *d; t->bpp = bpp; t->owned_by_swapchain = owned;
    for (uint32_t i = 0; i < d->mip_levels; i++) {
        t->mip_w[i] = d->width >> i ? d->width >> i : 1u;
        t->mip_h[i] = d->height >> i ? d->height >> i : 1u;
        total += (uint64_t)t->mip_w[i] * t->mip_h[i] * bpp;
    }
    if (total > NXG_MAX_ALLOC_BYTES) { t->o.user_alive = 0; obj_release(&t->o); nxg_set_error(dev, "texture is too large"); return NXGPU_ERR_NO_MEMORY; }
    for (uint32_t i = 0; i < d->mip_levels; i++) {
        t->mip[i] = (uint8_t *)calloc(1, (size_t)t->mip_w[i] * t->mip_h[i] * bpp);
        if (!t->mip[i]) { t->o.user_alive = 0; obj_release(&t->o); return NXGPU_ERR_NO_MEMORY; }
    }
    *out = t;
    return NXGPU_OK;
}

nxgpu_status_t nxgpu_texture_create(nxgpu_device_t *h, const nxgpu_texture_desc_t *desc, nxgpu_texture_t **out) {
    struct nxgpu_device *dev = (struct nxgpu_device *)get(h, NXG_OBJ_DEVICE, NULL);
    nxgpu_texture_desc_t d;
    if (!dev || !out) return NXGPU_ERR_INVALID_ARG;
    *out = NULL;
    if (take_desc(&d, sizeof d, desc) != 0) return NXGPU_ERR_INVALID_ARG;
    if (d.mip_levels == 0u) d.mip_levels = 1u;
    return texture_alloc(dev, &d, 0, out);
}

void nxgpu_texture_destroy(nxgpu_texture_t *h) {
    struct nxgpu_texture *t = (struct nxgpu_texture *)get(h, NXG_OBJ_TEXTURE, NULL);
    if (t && !t->owned_by_swapchain) obj_destroy(&t->o);   /* swapchain images belong to the swapchain */
}

nxgpu_status_t nxgpu_texture_get_desc(const nxgpu_texture_t *h, nxgpu_texture_desc_t *out) {
    const struct nxgpu_texture *t = (const struct nxgpu_texture *)get(h, NXG_OBJ_TEXTURE, NULL);
    uint32_t ss;
    if (!t || !out) return NXGPU_ERR_INVALID_ARG;
    ss = out->struct_size;
    if (ss < 4u || ss > sizeof *out) ss = (uint32_t)sizeof *out;
    memcpy(out, &t->desc, ss);
    out->struct_size = ss;
    return NXGPU_OK;
}

nxgpu_status_t nxgpu_sampler_create(nxgpu_device_t *h, const nxgpu_sampler_desc_t *desc, nxgpu_sampler_t **out) {
    struct nxgpu_device *dev = (struct nxgpu_device *)get(h, NXG_OBJ_DEVICE, NULL);
    nxgpu_sampler_desc_t d;
    struct nxgpu_sampler *s;
    if (!dev || !out) return NXGPU_ERR_INVALID_ARG;
    *out = NULL;
    if (take_desc(&d, sizeof d, desc) != 0) return NXGPU_ERR_INVALID_ARG;
    if (d.min_filter > 1u || d.mag_filter > 1u || d.mip_filter > 1u || d.address_u > 2u || d.address_v > 2u) {
        nxg_set_error(dev, "sampler enum out of range"); return NXGPU_ERR_INVALID_ARG;
    }
    if (d.max_anisotropy > dev->info.max_anisotropy) { nxg_set_error(dev, "anisotropy above the device limit"); return NXGPU_ERR_OUT_OF_RANGE; }
    s = (struct nxgpu_sampler *)obj_new(NXG_OBJ_SAMPLER, sizeof *s, dev);
    if (!s) return NXGPU_ERR_NO_MEMORY;
    s->desc = d;
    *out = s;
    return NXGPU_OK;
}

void nxgpu_sampler_destroy(nxgpu_sampler_t *h) {
    struct nxgpu_sampler *s = (struct nxgpu_sampler *)get(h, NXG_OBJ_SAMPLER, NULL);
    if (s) obj_destroy(&s->o);
}

/* ====================================================================== */
/* Shaders and pipelines                                                   */
/* ====================================================================== */

nxgpu_status_t nxgpu_shader_create(nxgpu_device_t *h, const uint8_t *nxir, size_t size, nxgpu_shader_t **out) {
    struct nxgpu_device *dev = (struct nxgpu_device *)get(h, NXG_OBJ_DEVICE, NULL);
    nxir_info_t info;
    struct nxgpu_shader *s;
    int e;
    if (!dev || !out) return NXGPU_ERR_INVALID_ARG;
    *out = NULL;
    if (!nxir) return NXGPU_ERR_INVALID_ARG;
    e = nxir_validate(nxir, size, &info);
    if (e != NXIR_OK) {
        err_num(dev, "shader: ", nxir_strerror(e), info.inst == NXIR_NO_INST ? 0u : info.inst);
        return NXGPU_ERR_INVALID_SHADER;
    }
    s = (struct nxgpu_shader *)obj_new(NXG_OBJ_SHADER, sizeof *s, dev);
    if (!s) return NXGPU_ERR_NO_MEMORY;
    s->code = (uint8_t *)malloc(size);
    s->else_of = (int32_t *)malloc(sizeof(int32_t) * info.n_inst);
    s->end_of = (int32_t *)malloc(sizeof(int32_t) * info.n_inst);
    if (!s->code || !s->else_of || !s->end_of) { s->o.user_alive = 0; obj_release(&s->o); return NXGPU_ERR_NO_MEMORY; }
    memcpy(s->code, nxir, size);
    s->size = size; s->info = info;
    nxg_shader_link(s);
    *out = s;
    return NXGPU_OK;
}

void nxgpu_shader_destroy(nxgpu_shader_t *h) {
    struct nxgpu_shader *s = (struct nxgpu_shader *)get(h, NXG_OBJ_SHADER, NULL);
    if (s) obj_destroy(&s->o);
}

static int io_entry(const struct nxgpu_shader *s, uint32_t i, uint32_t *dir, uint32_t *sem, uint32_t *slot, uint32_t *type) {
    const uint8_t *e;
    if (i >= s->info.n_io) return 0;
    e = s->code + s->info.io_off + i * NXIR_IO_SIZE;
    *dir = e[0]; *sem = e[1]; *slot = e[2]; *type = e[3];
    return 1;
}

static int pipe_fail(struct nxgpu_device *dev, nxgpu_status_t st, const char *msg, nxgpu_status_t *out) {
    nxg_set_error(dev, msg);
    *out = st;
    return 1;
}

/* Links the two stages and the state. Returns 0 when fine. */
static int pipeline_check(struct nxgpu_device *dev, const nxgpu_pipeline_desc_t *d,
                          const struct nxgpu_shader *vs, const struct nxgpu_shader *fs, nxgpu_status_t *st) {
    uint32_t dir, sem, slot, type, d2, s2, sl2, t2;
    if (vs->info.stage != NXIR_STAGE_VERTEX) return pipe_fail(dev, NXGPU_ERR_MISMATCH, "pipeline: vertex shader is not a vertex stage", st);
    if (fs->info.stage != NXIR_STAGE_FRAGMENT) return pipe_fail(dev, NXGPU_ERR_MISMATCH, "pipeline: fragment shader is not a fragment stage", st);
    if (d->topology > NXGPU_TOPOLOGY_POINT_LIST || d->cull > NXGPU_CULL_BACK || d->front_face > NXGPU_FRONT_CW ||
        d->depth_compare > NXGPU_COMPARE_ALWAYS)
        return pipe_fail(dev, NXGPU_ERR_INVALID_ARG, "pipeline: enum out of range", st);
    if (d->topology != NXGPU_TOPOLOGY_TRIANGLE_LIST && d->topology != NXGPU_TOPOLOGY_TRIANGLE_STRIP)
        return pipe_fail(dev, NXGPU_ERR_UNSUPPORTED, "pipeline: the software backend draws triangle lists and strips only", st);
    if (d->attrib_count > NXGPU_MAX_VERTEX_ATTRIBS) return pipe_fail(dev, NXGPU_ERR_OUT_OF_RANGE, "pipeline: too many vertex attributes", st);

    for (uint32_t i = 0; i < NXGPU_MAX_VERTEX_BUFFERS; i++)
        if (d->vertex_buffers[i].step > NXGPU_STEP_INSTANCE) return pipe_fail(dev, NXGPU_ERR_INVALID_ARG, "pipeline: bad vertex step mode", st);
    for (uint32_t i = 0; i < d->attrib_count; i++) {
        const nxgpu_vertex_attrib_t *a = &d->attribs[i];
        uint32_t size = nxg_vertex_format_size(a->format);
        if (!size || a->buffer_slot >= NXGPU_MAX_VERTEX_BUFFERS) return pipe_fail(dev, NXGPU_ERR_INVALID_ARG, "pipeline: bad vertex attribute", st);
        if (d->vertex_buffers[a->buffer_slot].stride == 0u || (uint64_t)a->offset + size > d->vertex_buffers[a->buffer_slot].stride)
            return pipe_fail(dev, NXGPU_ERR_MISMATCH, "pipeline: vertex attribute does not fit its buffer stride", st);
        for (uint32_t j = 0; j < i; j++)
            if (d->attribs[j].location == a->location) return pipe_fail(dev, NXGPU_ERR_MISMATCH, "pipeline: two attributes use one location", st);
    }
    /* vertex inputs need a matching attribute */
    for (uint32_t i = 0; io_entry(vs, i, &dir, &sem, &slot, &type); i++) {
        int found = 0;
        if (dir != NXIR_IO_IN) continue;
        for (uint32_t j = 0; j < d->attrib_count; j++)
            if (d->attribs[j].location == slot) {
                if (nxg_vertex_format_type(d->attribs[j].format) != type)
                    return pipe_fail(dev, NXGPU_ERR_MISMATCH, "pipeline: attribute format does not fit the shader input type", st);
                found = 1;
            }
        if (!found) return pipe_fail(dev, NXGPU_ERR_MISMATCH, "pipeline: vertex shader input has no attribute", st);
    }
    /* fragment inputs need a matching vertex output */
    for (uint32_t i = 0; io_entry(fs, i, &dir, &sem, &slot, &type); i++) {
        int found = 0;
        if (dir == NXIR_IO_IN) {
            for (uint32_t j = 0; io_entry(vs, j, &d2, &s2, &sl2, &t2); j++)
                if (d2 == NXIR_IO_OUT && s2 == NXIR_SEM_USER && sl2 == slot) {
                    if (t2 != type) return pipe_fail(dev, NXGPU_ERR_MISMATCH, "pipeline: varying type differs between the stages", st);
                    found = 1;
                }
            if (!found) return pipe_fail(dev, NXGPU_ERR_MISMATCH, "pipeline: fragment input has no vertex output", st);
        } else if (sem == NXIR_SEM_COLOR) {
            if (slot >= NXGPU_MAX_COLOR_ATTACHMENTS || d->color[slot].format == NXGPU_FORMAT_UNDEFINED)
                return pipe_fail(dev, NXGPU_ERR_MISMATCH, "pipeline: fragment color output has no color target", st);
        }
    }
    for (uint32_t i = 0; i < NXGPU_MAX_COLOR_ATTACHMENTS; i++) {
        const nxgpu_color_target_t *c = &d->color[i];
        if (c->format == NXGPU_FORMAT_UNDEFINED) continue;
        if (!nxg_format_is_color(c->format) || c->src_color > NXGPU_BLEND_DST_COLOR || c->dst_color > NXGPU_BLEND_DST_COLOR ||
            c->src_alpha > NXGPU_BLEND_DST_COLOR || c->dst_alpha > NXGPU_BLEND_DST_COLOR ||
            c->color_op > NXGPU_BLEND_OP_MAX || c->alpha_op > NXGPU_BLEND_OP_MAX || (c->write_mask & ~0xFu))
            return pipe_fail(dev, NXGPU_ERR_INVALID_ARG, "pipeline: bad color target", st);
    }
    if (d->depth_format != NXGPU_FORMAT_UNDEFINED && d->depth_format != NXGPU_FORMAT_D32_FLOAT)
        return pipe_fail(dev, NXGPU_ERR_INVALID_ARG, "pipeline: depth format must be D32_FLOAT or undefined", st);
    if ((d->depth_test || d->depth_write) && d->depth_format == NXGPU_FORMAT_UNDEFINED)
        return pipe_fail(dev, NXGPU_ERR_INVALID_ARG, "pipeline: depth test or write needs a depth format", st);
    return 0;
}

static int merge_binds(struct nxgpu_pipeline *p, const struct nxgpu_shader *s) {
    for (uint32_t i = 0; i < s->info.n_bind; i++) {
        const uint8_t *e = s->code + s->info.bind_off + i * NXIR_BIND_SIZE;
        uint32_t kind = e[0], num = nxir_rd16(e + 2), size = nxir_rd32(e + 4), j;
        for (j = 0; j < p->n_binds; j++)
            if (p->binds[j].number == num) {
                if (p->binds[j].kind != kind) return -1;
                if (size > p->binds[j].size) p->binds[j].size = size;
                break;
            }
        if (j == p->n_binds) {
            if (p->n_binds >= NXGPU_MAX_BINDINGS) return -1;
            p->binds[p->n_binds].number = num; p->binds[p->n_binds].kind = kind; p->binds[p->n_binds].size = size;
            p->n_binds++;
        }
    }
    return 0;
}

nxgpu_status_t nxgpu_pipeline_create(nxgpu_device_t *h, const nxgpu_pipeline_desc_t *desc, nxgpu_pipeline_t **out) {
    struct nxgpu_device *dev = (struct nxgpu_device *)get(h, NXG_OBJ_DEVICE, NULL);
    nxgpu_pipeline_desc_t d;
    struct nxgpu_shader *vs, *fs;
    struct nxgpu_pipeline *p;
    nxgpu_status_t st = NXGPU_OK;
    if (!dev || !out) return NXGPU_ERR_INVALID_ARG;
    *out = NULL;
    if (take_desc(&d, sizeof d, desc) != 0) return NXGPU_ERR_INVALID_ARG;
    vs = (struct nxgpu_shader *)get(d.vertex, NXG_OBJ_SHADER, dev);
    fs = (struct nxgpu_shader *)get(d.fragment, NXG_OBJ_SHADER, dev);
    if (!vs || !fs) { nxg_set_error(dev, "pipeline: missing or invalid shader"); return NXGPU_ERR_INVALID_ARG; }
    if (pipeline_check(dev, &d, vs, fs, &st)) return st;
    p = (struct nxgpu_pipeline *)obj_new(NXG_OBJ_PIPELINE, sizeof *p, dev);
    if (!p) return NXGPU_ERR_NO_MEMORY;
    p->desc = d; p->vs = vs; p->fs = fs;
    vs->o.refs++; fs->o.refs++;
    if (merge_binds(p, vs) != 0 || merge_binds(p, fs) != 0) {
        p->o.user_alive = 0; obj_release(&p->o);
        nxg_set_error(dev, "pipeline: a binding number has different kinds in the two stages");
        return NXGPU_ERR_MISMATCH;
    }
    *out = p;
    return NXGPU_OK;
}

void nxgpu_pipeline_destroy(nxgpu_pipeline_t *h) {
    struct nxgpu_pipeline *p = (struct nxgpu_pipeline *)get(h, NXG_OBJ_PIPELINE, NULL);
    if (p) obj_destroy(&p->o);
}

/* ====================================================================== */
/* Fences                                                                  */
/* ====================================================================== */

nxgpu_status_t nxgpu_fence_create(nxgpu_device_t *h, nxgpu_fence_t **out) {
    struct nxgpu_device *dev = (struct nxgpu_device *)get(h, NXG_OBJ_DEVICE, NULL);
    struct nxgpu_fence *f;
    if (!dev || !out) return NXGPU_ERR_INVALID_ARG;
    *out = NULL;
    f = (struct nxgpu_fence *)obj_new(NXG_OBJ_FENCE, sizeof *f, dev);
    if (!f) return NXGPU_ERR_NO_MEMORY;
    *out = f;
    return NXGPU_OK;
}

void nxgpu_fence_destroy(nxgpu_fence_t *h) {
    struct nxgpu_fence *f = (struct nxgpu_fence *)get(h, NXG_OBJ_FENCE, NULL);
    if (f) obj_destroy(&f->o);
}

int nxgpu_fence_signaled(const nxgpu_fence_t *h) {
    const struct nxgpu_fence *f = (const struct nxgpu_fence *)get(h, NXG_OBJ_FENCE, NULL);
    return f ? f->signaled : NXGPU_ERR_INVALID_ARG;
}

/* The software backend runs submits to completion before they return, so a
 * fence is either already signalled or will never be: wait never blocks. */
nxgpu_status_t nxgpu_fence_wait(nxgpu_fence_t *h, uint64_t timeout_ns) {
    struct nxgpu_fence *f = (struct nxgpu_fence *)get(h, NXG_OBJ_FENCE, NULL);
    (void)timeout_ns;
    if (!f) return NXGPU_ERR_INVALID_ARG;
    return f->signaled ? NXGPU_OK : NXGPU_ERR_TIMEOUT;
}

nxgpu_status_t nxgpu_fence_reset(nxgpu_fence_t *h) {
    struct nxgpu_fence *f = (struct nxgpu_fence *)get(h, NXG_OBJ_FENCE, NULL);
    if (!f) return NXGPU_ERR_INVALID_ARG;
    f->signaled = 0;
    return NXGPU_OK;
}

nxgpu_status_t nxgpu_queue_wait_idle(nxgpu_queue_t *h, uint64_t timeout_ns) {
    (void)timeout_ns;
    return get(h, NXG_OBJ_QUEUE, NULL) ? NXGPU_OK : NXGPU_ERR_INVALID_ARG;
}

/* ====================================================================== */
/* Recording                                                               */
/* ====================================================================== */

nxgpu_status_t nxgpu_cmdbuf_create(nxgpu_queue_t *h, nxgpu_cmdbuf_t **out) {
    struct nxgpu_queue *q = (struct nxgpu_queue *)get(h, NXG_OBJ_QUEUE, NULL);
    struct nxgpu_cmdbuf *cb;
    if (!q || !out) return NXGPU_ERR_INVALID_ARG;
    *out = NULL;
    cb = (struct nxgpu_cmdbuf *)obj_new(NXG_OBJ_CMDBUF, sizeof *cb, q->o.dev);
    if (!cb) return NXGPU_ERR_NO_MEMORY;
    *out = cb;
    return NXGPU_OK;
}

void nxgpu_cmdbuf_destroy(nxgpu_cmdbuf_t *h) {
    struct nxgpu_cmdbuf *cb = (struct nxgpu_cmdbuf *)get(h, NXG_OBJ_CMDBUF, NULL);
    if (cb) obj_destroy(&cb->o);
}

/* Any error after the handle check poisons the buffer, so a command that was
 * not recorded can never silently change what a later submit does. */
static nxgpu_status_t rec_fail(struct nxgpu_cmdbuf *cb, nxgpu_status_t st, const char *msg) {
    cb->failed = 1;
    nxg_set_error(cb->o.dev, msg);
    return st;
}

static int cb_ref(struct nxgpu_cmdbuf *cb, nxg_obj_t *o) {
    if (cb->n_refs == cb->cap_refs) {
        uint32_t cap = cb->cap_refs ? cb->cap_refs * 2u : 32u;
        nxg_obj_t **n = (nxg_obj_t **)realloc(cb->refs, cap * sizeof *n);
        if (!n) return -1;
        cb->refs = n; cb->cap_refs = cap;
    }
    o->refs++;
    cb->refs[cb->n_refs++] = o;
    return 0;
}

static nxg_cmd_t *cb_cmd(struct nxgpu_cmdbuf *cb, uint32_t type, nxgpu_status_t *st) {
    nxg_cmd_t *c;
    if (cb->n_cmds >= NXG_MAX_COMMANDS) { *st = rec_fail(cb, NXGPU_ERR_OUT_OF_RANGE, "too many commands in one command buffer"); return NULL; }
    if (cb->n_cmds == cb->cap_cmds) {
        uint32_t cap = cb->cap_cmds ? cb->cap_cmds * 2u : 64u;
        nxg_cmd_t *n = (nxg_cmd_t *)realloc(cb->cmds, cap * sizeof *n);
        if (!n) { *st = rec_fail(cb, NXGPU_ERR_NO_MEMORY, "out of memory recording a command"); return NULL; }
        cb->cmds = n; cb->cap_cmds = cap;
    }
    c = &cb->cmds[cb->n_cmds++];
    memset(c, 0, sizeof *c);
    c->type = type;
    return c;
}

/* Common entry for a recording call: the buffer, its failed flag and its pass state. */
static struct nxgpu_cmdbuf *rec_begin(nxgpu_cmdbuf_t *h, int need_pass, nxgpu_status_t *st) {
    struct nxgpu_cmdbuf *cb = (struct nxgpu_cmdbuf *)get(h, NXG_OBJ_CMDBUF, NULL);
    if (!cb) { *st = NXGPU_ERR_INVALID_ARG; return NULL; }
    if (cb->failed) { *st = NXGPU_ERR_INVALID_STATE; nxg_set_error(cb->o.dev, "command buffer had a recording error"); return NULL; }
    if (need_pass == 1 && !cb->in_pass) { *st = rec_fail(cb, NXGPU_ERR_INVALID_STATE, "command is only valid inside a render pass"); return NULL; }
    if (need_pass == 0 && cb->in_pass) { *st = rec_fail(cb, NXGPU_ERR_INVALID_STATE, "command is not valid inside a render pass"); return NULL; }
    return cb;
}

#define REC(cb, h, need_pass, type, cmdvar) \
    nxgpu_status_t rst = NXGPU_OK; \
    struct nxgpu_cmdbuf *cb = rec_begin((h), (need_pass), &rst); \
    nxg_cmd_t *cmdvar; \
    if (!cb) return rst; \
    cmdvar = cb_cmd(cb, (type), &rst); \
    if (!cmdvar) return rst

#define REF(cb, obj) do { if (cb_ref((cb), &(obj)->o) != 0) return rec_fail((cb), NXGPU_ERR_NO_MEMORY, "out of memory recording a command"); } while (0)

nxgpu_status_t nxgpu_cmd_begin_render_pass(nxgpu_cmdbuf_t *h, const nxgpu_render_pass_desc_t *desc) {
    REC(cb, h, 0, NXG_CMD_BEGIN_PASS, c);
    if (!desc || desc->struct_size < 4u) return rec_fail(cb, NXGPU_ERR_INVALID_ARG, "render pass: null or bad descriptor");
    if (take_desc(&c->u.pass, sizeof c->u.pass, desc) != 0) return rec_fail(cb, NXGPU_ERR_INVALID_ARG, "render pass: bad descriptor");
    if (c->u.pass.color_count == 0u || c->u.pass.color_count > NXGPU_MAX_COLOR_ATTACHMENTS)
        return rec_fail(cb, NXGPU_ERR_INVALID_ARG, "render pass: color attachment count is 0 or too large");
    for (uint32_t i = 0; i < c->u.pass.color_count; i++) {
        struct nxgpu_texture *t = (struct nxgpu_texture *)get(c->u.pass.color[i].texture, NXG_OBJ_TEXTURE, cb->o.dev);
        if (!t) return rec_fail(cb, NXGPU_ERR_INVALID_ARG, "render pass: invalid color attachment texture");
        c->u.pass.color[i].texture = t;
        REF(cb, t);
    }
    if (c->u.pass.depth.texture) {
        struct nxgpu_texture *t = (struct nxgpu_texture *)get(c->u.pass.depth.texture, NXG_OBJ_TEXTURE, cb->o.dev);
        if (!t) return rec_fail(cb, NXGPU_ERR_INVALID_ARG, "render pass: invalid depth attachment texture");
        c->u.pass.depth.texture = t;
        REF(cb, t);
    }
    cb->in_pass = 1;
    return NXGPU_OK;
}

nxgpu_status_t nxgpu_cmd_end_render_pass(nxgpu_cmdbuf_t *h) {
    REC(cb, h, 1, NXG_CMD_END_PASS, c);
    (void)c;
    cb->in_pass = 0;
    return NXGPU_OK;
}

nxgpu_status_t nxgpu_cmd_set_pipeline(nxgpu_cmdbuf_t *h, const nxgpu_pipeline_t *pipeline) {
    REC(cb, h, 1, NXG_CMD_SET_PIPELINE, c);
    c->u.pipeline = (struct nxgpu_pipeline *)get(pipeline, NXG_OBJ_PIPELINE, cb->o.dev);
    if (!c->u.pipeline) return rec_fail(cb, NXGPU_ERR_INVALID_ARG, "set_pipeline: invalid pipeline");
    REF(cb, c->u.pipeline);
    return NXGPU_OK;
}

nxgpu_status_t nxgpu_cmd_set_viewport(nxgpu_cmdbuf_t *h, const nxgpu_viewport_t *vp) {
    REC(cb, h, 1, NXG_CMD_SET_VIEWPORT, c);
    if (!vp) return rec_fail(cb, NXGPU_ERR_INVALID_ARG, "set_viewport: null");
    c->u.vp = *vp;
    return NXGPU_OK;
}

nxgpu_status_t nxgpu_cmd_set_scissor(nxgpu_cmdbuf_t *h, const nxgpu_rect_t *rect) {
    REC(cb, h, 1, NXG_CMD_SET_SCISSOR, c);
    if (!rect) return rec_fail(cb, NXGPU_ERR_INVALID_ARG, "set_scissor: null");
    c->u.rect = *rect;
    return NXGPU_OK;
}

nxgpu_status_t nxgpu_cmd_set_vertex_buffer(nxgpu_cmdbuf_t *h, uint32_t slot, const nxgpu_buffer_t *buf, uint64_t offset) {
    REC(cb, h, 1, NXG_CMD_SET_VB, c);
    c->u.vb.buf = (struct nxgpu_buffer *)get(buf, NXG_OBJ_BUFFER, cb->o.dev);
    if (!c->u.vb.buf || slot >= NXGPU_MAX_VERTEX_BUFFERS) return rec_fail(cb, NXGPU_ERR_INVALID_ARG, "set_vertex_buffer: invalid buffer or slot");
    c->u.vb.slot = slot; c->u.vb.offset = offset;
    REF(cb, c->u.vb.buf);
    return NXGPU_OK;
}

nxgpu_status_t nxgpu_cmd_set_index_buffer(nxgpu_cmdbuf_t *h, const nxgpu_buffer_t *buf, uint64_t offset, uint32_t bits) {
    REC(cb, h, 1, NXG_CMD_SET_IB, c);
    c->u.ib.buf = (struct nxgpu_buffer *)get(buf, NXG_OBJ_BUFFER, cb->o.dev);
    if (!c->u.ib.buf || (bits != 16u && bits != 32u)) return rec_fail(cb, NXGPU_ERR_INVALID_ARG, "set_index_buffer: invalid buffer or index size");
    c->u.ib.offset = offset; c->u.ib.bits = bits;
    REF(cb, c->u.ib.buf);
    return NXGPU_OK;
}

nxgpu_status_t nxgpu_cmd_bind_uniform(nxgpu_cmdbuf_t *h, uint32_t binding, const nxgpu_buffer_t *buf, uint64_t offset, uint64_t size) {
    REC(cb, h, 1, NXG_CMD_BIND_UNI, c);
    c->u.uni.buf = (struct nxgpu_buffer *)get(buf, NXG_OBJ_BUFFER, cb->o.dev);
    if (!c->u.uni.buf || binding >= NXGPU_MAX_BINDINGS) return rec_fail(cb, NXGPU_ERR_INVALID_ARG, "bind_uniform: invalid buffer or binding");
    c->u.uni.binding = binding; c->u.uni.offset = offset; c->u.uni.size = size;
    REF(cb, c->u.uni.buf);
    return NXGPU_OK;
}

nxgpu_status_t nxgpu_cmd_bind_texture(nxgpu_cmdbuf_t *h, uint32_t binding, const nxgpu_texture_t *tex) {
    REC(cb, h, 1, NXG_CMD_BIND_TEX, c);
    c->u.tex.tex = (struct nxgpu_texture *)get(tex, NXG_OBJ_TEXTURE, cb->o.dev);
    if (!c->u.tex.tex || binding >= NXGPU_MAX_BINDINGS) return rec_fail(cb, NXGPU_ERR_INVALID_ARG, "bind_texture: invalid texture or binding");
    c->u.tex.binding = binding;
    REF(cb, c->u.tex.tex);
    return NXGPU_OK;
}

nxgpu_status_t nxgpu_cmd_bind_sampler(nxgpu_cmdbuf_t *h, uint32_t binding, const nxgpu_sampler_t *s) {
    REC(cb, h, 1, NXG_CMD_BIND_SAMP, c);
    c->u.samp.samp = (struct nxgpu_sampler *)get(s, NXG_OBJ_SAMPLER, cb->o.dev);
    if (!c->u.samp.samp || binding >= NXGPU_MAX_BINDINGS) return rec_fail(cb, NXGPU_ERR_INVALID_ARG, "bind_sampler: invalid sampler or binding");
    c->u.samp.binding = binding;
    REF(cb, c->u.samp.samp);
    return NXGPU_OK;
}

nxgpu_status_t nxgpu_cmd_draw(nxgpu_cmdbuf_t *h, uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex, uint32_t first_instance) {
    REC(cb, h, 1, NXG_CMD_DRAW, c);
    c->u.draw.count = vertex_count; c->u.draw.instances = instance_count;
    c->u.draw.first = first_vertex; c->u.draw.first_instance = first_instance;
    return NXGPU_OK;
}

nxgpu_status_t nxgpu_cmd_draw_indexed(nxgpu_cmdbuf_t *h, uint32_t index_count, uint32_t instance_count, uint32_t first_index, int32_t base_vertex, uint32_t first_instance) {
    REC(cb, h, 1, NXG_CMD_DRAW_INDEXED, c);
    c->u.draw.count = index_count; c->u.draw.instances = instance_count;
    c->u.draw.first = first_index; c->u.draw.base_vertex = base_vertex; c->u.draw.first_instance = first_instance;
    return NXGPU_OK;
}

nxgpu_status_t nxgpu_cmd_copy_buffer(nxgpu_cmdbuf_t *h, const nxgpu_buffer_t *src, uint64_t so, const nxgpu_buffer_t *dst, uint64_t dof, uint64_t size) {
    REC(cb, h, 0, NXG_CMD_COPY_BUF, c);
    c->u.cbuf.src = (struct nxgpu_buffer *)get(src, NXG_OBJ_BUFFER, cb->o.dev);
    c->u.cbuf.dst = (struct nxgpu_buffer *)get(dst, NXG_OBJ_BUFFER, cb->o.dev);
    if (!c->u.cbuf.src || !c->u.cbuf.dst) return rec_fail(cb, NXGPU_ERR_INVALID_ARG, "copy_buffer: invalid buffer");
    c->u.cbuf.src_off = so; c->u.cbuf.dst_off = dof; c->u.cbuf.size = size;
    REF(cb, c->u.cbuf.src); REF(cb, c->u.cbuf.dst);
    return NXGPU_OK;
}

nxgpu_status_t nxgpu_cmd_copy_buffer_to_texture(nxgpu_cmdbuf_t *h, const nxgpu_buffer_t *src, uint64_t offset, uint32_t bpr,
                                                const nxgpu_texture_t *dst, uint32_t mip, const nxgpu_rect_t *region) {
    REC(cb, h, 0, NXG_CMD_COPY_B2T, c);
    c->u.ctex.buf = (struct nxgpu_buffer *)get(src, NXG_OBJ_BUFFER, cb->o.dev);
    c->u.ctex.tex = (struct nxgpu_texture *)get(dst, NXG_OBJ_TEXTURE, cb->o.dev);
    if (!c->u.ctex.buf || !c->u.ctex.tex || !region) return rec_fail(cb, NXGPU_ERR_INVALID_ARG, "copy_buffer_to_texture: invalid argument");
    c->u.ctex.offset = offset; c->u.ctex.bytes_per_row = bpr; c->u.ctex.mip = mip; c->u.ctex.region = *region;
    REF(cb, c->u.ctex.buf); REF(cb, c->u.ctex.tex);
    return NXGPU_OK;
}

nxgpu_status_t nxgpu_cmd_copy_texture_to_buffer(nxgpu_cmdbuf_t *h, const nxgpu_texture_t *src, uint32_t mip, const nxgpu_rect_t *region,
                                                const nxgpu_buffer_t *dst, uint64_t offset, uint32_t bpr) {
    REC(cb, h, 0, NXG_CMD_COPY_T2B, c);
    c->u.ctex.tex = (struct nxgpu_texture *)get(src, NXG_OBJ_TEXTURE, cb->o.dev);
    c->u.ctex.buf = (struct nxgpu_buffer *)get(dst, NXG_OBJ_BUFFER, cb->o.dev);
    if (!c->u.ctex.buf || !c->u.ctex.tex || !region) return rec_fail(cb, NXGPU_ERR_INVALID_ARG, "copy_texture_to_buffer: invalid argument");
    c->u.ctex.offset = offset; c->u.ctex.bytes_per_row = bpr; c->u.ctex.mip = mip; c->u.ctex.region = *region;
    REF(cb, c->u.ctex.buf); REF(cb, c->u.ctex.tex);
    return NXGPU_OK;
}

/* ====================================================================== */
/* Submit: validate everything, then run                                   */
/* ====================================================================== */

#define BAD(msg) do { nxg_set_error(dev, (msg)); return NXGPU_ERR_INVALID_ARG; } while (0)
#define BAD_STATE(msg) do { nxg_set_error(dev, (msg)); return NXGPU_ERR_INVALID_STATE; } while (0)
#define BAD_RANGE(msg) do { nxg_set_error(dev, (msg)); return NXGPU_ERR_OUT_OF_RANGE; } while (0)

static int is_finite_f(float f) { return f == f && f - f == 0.0f; }

static nxgpu_status_t begin_pass(struct nxgpu_device *dev, nxg_state_t *s, const nxgpu_render_pass_desc_t *p, int execute) {
    uint32_t w = 0, h = 0;
    memset(s, 0, sizeof *s);
    for (uint32_t i = 0; i < p->color_count; i++) {
        const nxgpu_color_attachment_t *a = &p->color[i];
        struct nxgpu_texture *t = (struct nxgpu_texture *)a->texture;
        if (!(t->desc.usage & NXGPU_TEXTURE_RENDER_TARGET) || !nxg_format_is_color(t->desc.format)) BAD("render pass: attachment is not a color render target");
        if (a->mip_level >= t->desc.mip_levels) BAD_RANGE("render pass: attachment mip level out of range");
        if (a->load_op > NXGPU_LOAD_DONT_CARE || a->store_op > NXGPU_STORE_DONT_CARE) BAD("render pass: bad load or store op");
        if (i == 0u) { w = t->mip_w[a->mip_level]; h = t->mip_h[a->mip_level]; }
        else if (t->mip_w[a->mip_level] != w || t->mip_h[a->mip_level] != h) BAD("render pass: attachments differ in size");
        s->color[i] = t; s->color_mip[i] = a->mip_level;
    }
    s->color_count = p->color_count;
    if (p->depth.texture) {
        struct nxgpu_texture *t = (struct nxgpu_texture *)p->depth.texture;
        if (t->desc.format != NXGPU_FORMAT_D32_FLOAT || !(t->desc.usage & NXGPU_TEXTURE_RENDER_TARGET)) BAD("render pass: depth attachment is not a D32_FLOAT render target");
        if (t->mip_w[0] != w || t->mip_h[0] != h) BAD("render pass: depth attachment differs in size");
        if (p->depth.load_op > NXGPU_LOAD_DONT_CARE || p->depth.store_op > NXGPU_STORE_DONT_CARE) BAD("render pass: bad depth load or store op");
        if (!(p->depth.clear_depth >= 0.0f && p->depth.clear_depth <= 1.0f) && p->depth.load_op == NXGPU_LOAD_CLEAR) BAD("render pass: clear depth outside 0..1");
        s->depth = t;
    }
    s->in_pass = 1; s->width = w; s->height = h;
    s->viewport.width = (float)w; s->viewport.height = (float)h; s->viewport.max_depth = 1.0f;
    s->scissor.width = w; s->scissor.height = h;
    if (execute) {
        for (uint32_t i = 0; i < p->color_count; i++)
            if (p->color[i].load_op == NXGPU_LOAD_CLEAR) nxg_texture_fill(s->color[i], s->color_mip[i], p->color[i].clear_color);
        if (s->depth && p->depth.load_op == NXGPU_LOAD_CLEAR) nxg_texture_fill_depth(s->depth, 0, p->depth.clear_depth);
    }
    return NXGPU_OK;
}

static nxgpu_status_t check_draw(struct nxgpu_device *dev, const nxg_state_t *s, const nxg_cmd_t *c, int indexed) {
    const struct nxgpu_pipeline *p = s->pipe;
    if (!p) BAD_STATE("draw: no pipeline set");
    for (uint32_t i = 0; i < NXGPU_MAX_COLOR_ATTACHMENTS; i++) {
        uint32_t f = p->desc.color[i].format;
        if (f == NXGPU_FORMAT_UNDEFINED) continue;
        if (i >= s->color_count || s->color[i]->desc.format != f) BAD_STATE("draw: pipeline color format does not match the render pass");
    }
    if (p->desc.depth_format != (s->depth ? NXGPU_FORMAT_D32_FLOAT : NXGPU_FORMAT_UNDEFINED)) BAD_STATE("draw: pipeline depth format does not match the render pass");
    for (uint32_t i = 0; i < NXGPU_MAX_VERTEX_BUFFERS; i++)
        if (p->desc.vertex_buffers[i].stride && !s->vb[i].buf) BAD_STATE("draw: a vertex buffer slot of the pipeline is not set");
    for (uint32_t i = 0; i < p->n_binds; i++) {
        const nxg_pipe_bind_t *b = &p->binds[i];
        if (s->bind[b->number].kind != b->kind) BAD_STATE("draw: a binding the shaders use is not set, or has the wrong kind");
        if (b->kind == NXIR_BIND_UNIFORM && s->bind[b->number].size < b->size) BAD_STATE("draw: bound uniform range is smaller than the shader's block");
    }
    if (c->u.draw.instances && c->u.draw.count && (uint64_t)c->u.draw.count * c->u.draw.instances > NXG_MAX_DRAW_ITEMS) BAD_RANGE("draw: too many vertices x instances");
    if (indexed) {
        uint64_t end;
        if (!s->ib.buf) BAD_STATE("draw_indexed: no index buffer set");
        end = s->ib.offset + ((uint64_t)c->u.draw.first + c->u.draw.count) * (s->ib.bits / 8u);
        if (end > s->ib.buf->size) BAD_RANGE("draw_indexed: index range is outside the index buffer");
    }
    return NXGPU_OK;
}

static nxgpu_status_t check_copy_tex(struct nxgpu_device *dev, const nxg_cmd_t *c, uint32_t buf_usage_need, uint32_t tex_usage_need) {
    const struct nxgpu_texture *t = c->u.ctex.tex;
    const nxgpu_rect_t *r = &c->u.ctex.region;
    uint64_t need;
    if (!(c->u.ctex.buf->usage & buf_usage_need) || !(t->desc.usage & tex_usage_need)) BAD("copy: buffer or texture usage does not allow it");
    if (c->u.ctex.mip >= t->desc.mip_levels) BAD_RANGE("copy: mip level out of range");
    if (r->width == 0u || r->height == 0u || r->x < 0 || r->y < 0 ||
        (uint64_t)r->x + r->width > t->mip_w[c->u.ctex.mip] || (uint64_t)r->y + r->height > t->mip_h[c->u.ctex.mip])
        BAD_RANGE("copy: region is empty or outside the texture");
    if (c->u.ctex.bytes_per_row < (uint64_t)r->width * t->bpp) BAD("copy: bytes_per_row is smaller than one row");
    need = c->u.ctex.offset + (uint64_t)(r->height - 1u) * c->u.ctex.bytes_per_row + (uint64_t)r->width * t->bpp;
    if (c->u.ctex.offset > c->u.ctex.buf->size || need > c->u.ctex.buf->size) BAD_RANGE("copy: range is outside the buffer");
    return NXGPU_OK;
}

/* execute = 0 only checks; execute = 1 also runs (after a successful check). */
static nxgpu_status_t process(struct nxgpu_cmdbuf *cb, int execute) {
    struct nxgpu_device *dev = cb->o.dev;
    nxg_state_t *s = (nxg_state_t *)calloc(1, sizeof *s);
    nxgpu_status_t st = NXGPU_OK;
    if (!s) return NXGPU_ERR_NO_MEMORY;

    for (uint32_t i = 0; i < cb->n_cmds && st == NXGPU_OK; i++) {
        const nxg_cmd_t *c = &cb->cmds[i];
        switch (c->type) {
        case NXG_CMD_BEGIN_PASS:
            if (s->in_pass) { nxg_set_error(dev, "render pass already begun"); st = NXGPU_ERR_INVALID_STATE; break; }
            st = begin_pass(dev, s, &c->u.pass, execute);
            break;
        case NXG_CMD_END_PASS:
            memset(s, 0, sizeof *s);
            break;
        case NXG_CMD_SET_PIPELINE: s->pipe = c->u.pipeline; break;
        case NXG_CMD_SET_VIEWPORT: {
            const nxgpu_viewport_t *v = &c->u.vp;
            if (!is_finite_f(v->x) || !is_finite_f(v->y) || !is_finite_f(v->width) || !is_finite_f(v->height) || !(v->width > 0.0f) || !(v->height > 0.0f) ||
                !(v->min_depth >= 0.0f && v->min_depth <= v->max_depth && v->max_depth <= 1.0f)) {
                nxg_set_error(dev, "viewport: size must be positive and finite, depth range inside 0..1"); st = NXGPU_ERR_OUT_OF_RANGE; break;
            }
            s->viewport = *v;
            break;
        }
        case NXG_CMD_SET_SCISSOR: s->scissor = c->u.rect; break;
        case NXG_CMD_SET_VB:
            if (!(c->u.vb.buf->usage & NXGPU_BUFFER_VERTEX)) { nxg_set_error(dev, "vertex buffer lacks the VERTEX usage"); st = NXGPU_ERR_INVALID_ARG; break; }
            s->vb[c->u.vb.slot].buf = c->u.vb.buf; s->vb[c->u.vb.slot].offset = c->u.vb.offset;
            break;
        case NXG_CMD_SET_IB:
            if (!(c->u.ib.buf->usage & NXGPU_BUFFER_INDEX) || c->u.ib.offset > c->u.ib.buf->size || c->u.ib.offset % (c->u.ib.bits / 8u)) {
                nxg_set_error(dev, "index buffer: missing INDEX usage, offset past the end, or misaligned"); st = NXGPU_ERR_INVALID_ARG; break;
            }
            s->ib.buf = c->u.ib.buf; s->ib.offset = c->u.ib.offset; s->ib.bits = c->u.ib.bits;
            break;
        case NXG_CMD_BIND_UNI:
            if (!(c->u.uni.buf->usage & NXGPU_BUFFER_UNIFORM) || c->u.uni.size == 0u || (c->u.uni.offset & 3u) || (c->u.uni.size & 3u) ||
                c->u.uni.offset > c->u.uni.buf->size || c->u.uni.size > c->u.uni.buf->size - c->u.uni.offset) {
                nxg_set_error(dev, "uniform binding: missing UNIFORM usage, empty, unaligned or outside the buffer"); st = NXGPU_ERR_INVALID_ARG; break;
            }
            s->bind[c->u.uni.binding].kind = NXIR_BIND_UNIFORM;
            s->bind[c->u.uni.binding].buf = c->u.uni.buf;
            s->bind[c->u.uni.binding].offset = c->u.uni.offset; s->bind[c->u.uni.binding].size = c->u.uni.size;
            break;
        case NXG_CMD_BIND_TEX:
            if (!(c->u.tex.tex->desc.usage & NXGPU_TEXTURE_SAMPLED)) { nxg_set_error(dev, "texture binding: texture lacks the SAMPLED usage"); st = NXGPU_ERR_INVALID_ARG; break; }
            s->bind[c->u.tex.binding].kind = NXIR_BIND_TEXTURE2D; s->bind[c->u.tex.binding].tex = c->u.tex.tex;
            break;
        case NXG_CMD_BIND_SAMP:
            s->bind[c->u.samp.binding].kind = NXIR_BIND_SAMPLER; s->bind[c->u.samp.binding].samp = c->u.samp.samp;
            break;
        case NXG_CMD_DRAW: case NXG_CMD_DRAW_INDEXED:
            st = check_draw(dev, s, c, c->type == NXG_CMD_DRAW_INDEXED);
            if (st == NXGPU_OK && execute && c->u.draw.count && c->u.draw.instances) nxg_exec_draw(s, c, c->type == NXG_CMD_DRAW_INDEXED);
            break;
        case NXG_CMD_COPY_BUF: {
            const struct nxgpu_buffer *a = c->u.cbuf.src, *b = c->u.cbuf.dst;
            if (!(a->usage & NXGPU_BUFFER_COPY_SRC) || !(b->usage & NXGPU_BUFFER_COPY_DST)) { nxg_set_error(dev, "copy_buffer: usage does not allow it"); st = NXGPU_ERR_INVALID_ARG; break; }
            if (c->u.cbuf.src_off > a->size || c->u.cbuf.size > a->size - c->u.cbuf.src_off ||
                c->u.cbuf.dst_off > b->size || c->u.cbuf.size > b->size - c->u.cbuf.dst_off) { nxg_set_error(dev, "copy_buffer: range outside a buffer"); st = NXGPU_ERR_OUT_OF_RANGE; break; }
            if (execute) memmove(b->data + c->u.cbuf.dst_off, a->data + c->u.cbuf.src_off, (size_t)c->u.cbuf.size);
            break;
        }
        case NXG_CMD_COPY_B2T:
            st = check_copy_tex(dev, c, NXGPU_BUFFER_COPY_SRC, NXGPU_TEXTURE_COPY_DST);
            if (st == NXGPU_OK && execute) nxg_exec_copy_b2t(c);
            break;
        case NXG_CMD_COPY_T2B:
            st = check_copy_tex(dev, c, NXGPU_BUFFER_COPY_DST, NXGPU_TEXTURE_COPY_SRC);
            if (st == NXGPU_OK && execute) nxg_exec_copy_t2b(c);
            break;
        default: nxg_set_error(dev, "unknown command"); st = NXGPU_ERR_INVALID_STATE; break;
        }
    }
    if (st == NXGPU_OK && s->in_pass) { nxg_set_error(dev, "command buffer ends inside a render pass"); st = NXGPU_ERR_INVALID_STATE; }
    free(s);
    return st;
}

nxgpu_status_t nxgpu_queue_submit(nxgpu_queue_t *qh, nxgpu_cmdbuf_t *ch, nxgpu_fence_t *fh) {
    struct nxgpu_queue *q = (struct nxgpu_queue *)get(qh, NXG_OBJ_QUEUE, NULL);
    struct nxgpu_cmdbuf *cb;
    struct nxgpu_fence *f = NULL;
    nxgpu_status_t st;
    if (!q) return NXGPU_ERR_INVALID_ARG;
    cb = (struct nxgpu_cmdbuf *)get(ch, NXG_OBJ_CMDBUF, q->o.dev);
    if (!cb) return NXGPU_ERR_INVALID_ARG;
    if (fh) {
        f = (struct nxgpu_fence *)get(fh, NXG_OBJ_FENCE, q->o.dev);
        if (!f) return NXGPU_ERR_INVALID_ARG;
        if (f->signaled) { nxg_set_error(q->o.dev, "submit: fence is already signalled; reset it first"); return NXGPU_ERR_INVALID_STATE; }
    }
    if (cb->failed) { nxg_set_error(q->o.dev, "submit: command buffer had a recording error"); return NXGPU_ERR_INVALID_STATE; }
    if (cb->in_pass) { nxg_set_error(q->o.dev, "submit: render pass was not ended"); return NXGPU_ERR_INVALID_STATE; }
    st = process(cb, 0);
    if (st != NXGPU_OK) return st;              /* nothing ran; the buffer is not consumed */
    st = process(cb, 1);
    if (st != NXGPU_OK) return st;
    if (f) f->signaled = 1;
    obj_destroy(&cb->o);                          /* consumed */
    return NXGPU_OK;
}

/* ====================================================================== */
/* Swapchain (offscreen only in the software backend)                      */
/* ====================================================================== */

static nxgpu_status_t sc_make_images(struct nxgpu_device *dev, struct nxgpu_swapchain *sc, uint32_t w, uint32_t h) {
    struct nxgpu_texture *imgs[4] = { NULL, NULL, NULL, NULL };
    nxgpu_texture_desc_t td;
    memset(&td, 0, sizeof td);
    td.struct_size = sizeof td; td.format = sc->desc.format; td.width = w; td.height = h; td.mip_levels = 1;
    td.usage = NXGPU_TEXTURE_RENDER_TARGET | NXGPU_TEXTURE_SAMPLED | NXGPU_TEXTURE_COPY_SRC | NXGPU_TEXTURE_COPY_DST;
    for (uint32_t i = 0; i < sc->desc.image_count; i++) {
        nxgpu_status_t st = texture_alloc(dev, &td, 1, &imgs[i]);
        if (st != NXGPU_OK) {
            for (uint32_t j = 0; j < i; j++) { imgs[j]->o.user_alive = 0; obj_release(&imgs[j]->o); }
            return st;
        }
    }
    for (uint32_t i = 0; i < 4u; i++) {
        if (sc->images[i]) { sc->images[i]->o.user_alive = 0; obj_release(&sc->images[i]->o); }
        sc->images[i] = imgs[i];
        sc->acquired[i] = 0;
    }
    sc->desc.width = w; sc->desc.height = h; sc->next = 0;
    return NXGPU_OK;
}

nxgpu_status_t nxgpu_swapchain_create(nxgpu_device_t *h, const nxgpu_swapchain_desc_t *desc, nxgpu_swapchain_t **out) {
    struct nxgpu_device *dev = (struct nxgpu_device *)get(h, NXG_OBJ_DEVICE, NULL);
    nxgpu_swapchain_desc_t d;
    struct nxgpu_swapchain *sc;
    nxgpu_status_t st;
    if (!dev || !out) return NXGPU_ERR_INVALID_ARG;
    *out = NULL;
    if (take_desc(&d, sizeof d, desc) != 0) return NXGPU_ERR_INVALID_ARG;
    if (d.surface_kind != NXGPU_SURFACE_OFFSCREEN) { nxg_set_error(dev, "swapchain: the software backend supports offscreen surfaces only (window surfaces arrive in phase G2)"); return NXGPU_ERR_UNSUPPORTED; }
    if (!nxg_format_is_color(d.format) || d.image_count < 2u || d.image_count > 4u || d.present_mode > NXGPU_PRESENT_IMMEDIATE || d.color_space > NXGPU_COLORSPACE_BT2020_PQ) {
        nxg_set_error(dev, "swapchain: bad format, image count, present mode or color space"); return NXGPU_ERR_INVALID_ARG;
    }
    if (d.width == 0u || d.height == 0u) { nxg_set_error(dev, "swapchain: an offscreen swapchain needs an explicit size"); return NXGPU_ERR_INVALID_ARG; }
    sc = (struct nxgpu_swapchain *)obj_new(NXG_OBJ_SWAPCHAIN, sizeof *sc, dev);
    if (!sc) return NXGPU_ERR_NO_MEMORY;
    sc->desc = d;
    sc->timing.struct_size = sizeof sc->timing;
    st = sc_make_images(dev, sc, d.width, d.height);
    if (st != NXGPU_OK) { sc->o.user_alive = 0; obj_release(&sc->o); return st; }
    *out = sc;
    return NXGPU_OK;
}

void nxgpu_swapchain_destroy(nxgpu_swapchain_t *h) {
    struct nxgpu_swapchain *sc = (struct nxgpu_swapchain *)get(h, NXG_OBJ_SWAPCHAIN, NULL);
    if (sc) obj_destroy(&sc->o);
}

nxgpu_status_t nxgpu_swapchain_acquire(nxgpu_swapchain_t *h, uint64_t timeout_ns, nxgpu_texture_t **out_image, uint32_t *out_index) {
    struct nxgpu_swapchain *sc = (struct nxgpu_swapchain *)get(h, NXG_OBJ_SWAPCHAIN, NULL);
    if (!sc || !out_image || !out_index) return NXGPU_ERR_INVALID_ARG;
    *out_image = NULL;
    for (uint32_t k = 0; k < sc->desc.image_count; k++) {
        uint32_t i = (sc->next + k) % sc->desc.image_count;
        if (!sc->acquired[i]) {
            sc->acquired[i] = 1;
            sc->next = (i + 1u) % sc->desc.image_count;
            *out_image = sc->images[i]; *out_index = i;
            return NXGPU_OK;
        }
    }
    return timeout_ns == 0u ? NXGPU_ERR_BUSY : NXGPU_ERR_TIMEOUT;   /* nothing can free an image while we wait */
}

nxgpu_status_t nxgpu_swapchain_present(nxgpu_queue_t *qh, nxgpu_swapchain_t *h, uint32_t index, const nxgpu_present_info_t *info) {
    struct nxgpu_queue *q = (struct nxgpu_queue *)get(qh, NXG_OBJ_QUEUE, NULL);
    struct nxgpu_swapchain *sc = (struct nxgpu_swapchain *)get(h, NXG_OBJ_SWAPCHAIN, q ? q->o.dev : NULL);
    if (!q || !sc) return NXGPU_ERR_INVALID_ARG;
    if (index >= sc->desc.image_count || !sc->acquired[index]) { nxg_set_error(sc->o.dev, "present: image was not acquired"); return NXGPU_ERR_INVALID_STATE; }
    if (info && info->damage_count) {
        if (!info->damage || info->damage_count > 1024u) return NXGPU_ERR_INVALID_ARG;
        for (uint32_t i = 0; i < info->damage_count; i++) {
            const nxgpu_rect_t *r = &info->damage[i];
            if (r->x < 0 || r->y < 0 || (uint64_t)r->x + r->width > sc->desc.width || (uint64_t)r->y + r->height > sc->desc.height) {
                nxg_set_error(sc->o.dev, "present: damage rectangle outside the image"); return NXGPU_ERR_OUT_OF_RANGE;
            }
        }
    }
    sc->acquired[index] = 0;
    sc->timing.frames_presented++;               /* no clock or display yet: times stay 0 */
    return NXGPU_OK;
}

nxgpu_status_t nxgpu_swapchain_resize(nxgpu_swapchain_t *h, uint32_t width, uint32_t height) {
    struct nxgpu_swapchain *sc = (struct nxgpu_swapchain *)get(h, NXG_OBJ_SWAPCHAIN, NULL);
    if (!sc || width == 0u || height == 0u) return NXGPU_ERR_INVALID_ARG;
    for (uint32_t i = 0; i < sc->desc.image_count; i++) if (sc->acquired[i]) return NXGPU_ERR_BUSY;
    return sc_make_images(sc->o.dev, sc, width, height);
}

nxgpu_status_t nxgpu_swapchain_get_timing(const nxgpu_swapchain_t *h, nxgpu_present_timing_t *out) {
    const struct nxgpu_swapchain *sc = (const struct nxgpu_swapchain *)get(h, NXG_OBJ_SWAPCHAIN, NULL);
    if (!sc || !out) return NXGPU_ERR_INVALID_ARG;
    *out = sc->timing;
    out->struct_size = sizeof *out;
    return NXGPU_OK;
}
