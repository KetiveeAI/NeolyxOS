/*
 * NXGPU software backend - internal definitions (not a public header)
 *
 * The software backend implements nxgpu.h on the CPU. It is the reference
 * every hardware backend is tested against and the fallback when no GPU
 * driver is available (docs/desktop/proposals/nxgpu-architecture.md, G1).
 *
 * Files:
 *   nxgpu_soft.c   objects, handle checks, command recording, submit-time
 *                  validation, swapchains
 *   nxgpu_exec.c   texel formats, NXIR interpreter, rasterizer, blending
 *
 * Execution is synchronous: nxgpu_queue_submit validates the whole buffer,
 * runs it, then signals the fence before it returns.
 *
 * Threads: none yet (the kernel has no threads). The handle registry and all
 * objects are unlocked; add a lock here when threads land.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXGPU_SOFT_H
#define NXGPU_SOFT_H

#include <stddef.h>
#include <stdint.h>

#include "nxgpu.h"

/* ---- Objects ---- */

typedef enum {
    NXG_OBJ_DEVICE = 1, NXG_OBJ_QUEUE, NXG_OBJ_CMDBUF, NXG_OBJ_BUFFER, NXG_OBJ_TEXTURE,
    NXG_OBJ_SAMPLER, NXG_OBJ_SHADER, NXG_OBJ_PIPELINE, NXG_OBJ_FENCE, NXG_OBJ_SWAPCHAIN
} nxg_obj_type_t;

/* First member of every object. `refs` counts the owner (until destroyed)
 * plus every command buffer that recorded the object. The memory is freed at
 * zero. A destroyed object stays alive for the work that uses it, but is no
 * longer a valid handle (user_alive = 0). */
typedef struct {
    uint32_t type;
    uint32_t refs;
    uint32_t user_alive;
    struct nxgpu_device *dev;
} nxg_obj_t;

#define NXG_MAX_TEXTURE_DIM 8192u
#define NXG_MAX_TEXTURE_MIPS 14u
#define NXG_MAX_ALLOC_BYTES (1ull << 30)
#define NXG_MAX_COMMANDS 32768u
#define NXG_MAX_DRAW_ITEMS (1u << 24)      /* vertices x instances per draw */

struct nxgpu_queue { nxg_obj_t o; };

struct nxgpu_device {
    nxg_obj_t o;
    uint32_t backend, flags;
    char err[160];
    nxgpu_device_info_t info;
    struct nxgpu_queue queue;
};

struct nxgpu_buffer {
    nxg_obj_t o;
    uint64_t size;
    uint32_t usage, memory;
    uint8_t *data;
};

struct nxgpu_texture {
    nxg_obj_t o;
    nxgpu_texture_desc_t desc;           /* mip_levels already >= 1 */
    uint8_t *mip[NXG_MAX_TEXTURE_MIPS];
    uint32_t mip_w[NXG_MAX_TEXTURE_MIPS], mip_h[NXG_MAX_TEXTURE_MIPS];
    uint32_t bpp;
    int owned_by_swapchain;
};

struct nxgpu_sampler { nxg_obj_t o; nxgpu_sampler_desc_t desc; };

struct nxgpu_shader {
    nxg_obj_t o;
    uint8_t *code;
    size_t size;
    nxir_info_t info;
    int32_t *else_of;                    /* per instruction, -1 when none */
    int32_t *end_of;
};

typedef struct { uint32_t number, kind, size; } nxg_pipe_bind_t;

struct nxgpu_pipeline {
    nxg_obj_t o;
    nxgpu_pipeline_desc_t desc;
    struct nxgpu_shader *vs, *fs;
    nxg_pipe_bind_t binds[NXGPU_MAX_BINDINGS];
    uint32_t n_binds;
};

struct nxgpu_fence { nxg_obj_t o; int signaled; };

typedef enum {
    NXG_CMD_BEGIN_PASS = 1, NXG_CMD_END_PASS, NXG_CMD_SET_PIPELINE, NXG_CMD_SET_VIEWPORT,
    NXG_CMD_SET_SCISSOR, NXG_CMD_SET_VB, NXG_CMD_SET_IB, NXG_CMD_BIND_UNI, NXG_CMD_BIND_TEX,
    NXG_CMD_BIND_SAMP, NXG_CMD_DRAW, NXG_CMD_DRAW_INDEXED, NXG_CMD_COPY_BUF,
    NXG_CMD_COPY_B2T, NXG_CMD_COPY_T2B
} nxg_cmd_type_t;

typedef struct {
    uint32_t type;
    union {
        nxgpu_render_pass_desc_t pass;
        struct nxgpu_pipeline *pipeline;
        nxgpu_viewport_t vp;
        nxgpu_rect_t rect;
        struct { uint32_t slot; struct nxgpu_buffer *buf; uint64_t offset; } vb;
        struct { struct nxgpu_buffer *buf; uint64_t offset; uint32_t bits; } ib;
        struct { uint32_t binding; struct nxgpu_buffer *buf; uint64_t offset, size; } uni;
        struct { uint32_t binding; struct nxgpu_texture *tex; } tex;
        struct { uint32_t binding; struct nxgpu_sampler *samp; } samp;
        struct { uint32_t count, instances, first, first_instance; int32_t base_vertex; } draw;
        struct { struct nxgpu_buffer *src, *dst; uint64_t src_off, dst_off, size; } cbuf;
        struct { struct nxgpu_buffer *buf; struct nxgpu_texture *tex; uint64_t offset;
                 uint32_t bytes_per_row, mip; nxgpu_rect_t region; } ctex;
    } u;
} nxg_cmd_t;

struct nxgpu_cmdbuf {
    nxg_obj_t o;
    nxg_cmd_t *cmds;
    uint32_t n_cmds, cap_cmds;
    nxg_obj_t **refs;                    /* objects retained by recorded commands */
    uint32_t n_refs, cap_refs;
    int in_pass, failed;
};

struct nxgpu_swapchain {
    nxg_obj_t o;
    nxgpu_swapchain_desc_t desc;
    struct nxgpu_texture *images[4];
    int acquired[4];
    uint32_t next;
    nxgpu_present_timing_t timing;
};

/* ---- Core services used by the executor ---- */

void nxg_set_error(struct nxgpu_device *dev, const char *msg);

/* ---- Executor interface (nxgpu_exec.c) ---- */

typedef struct { uint32_t v[4]; } nxg_val;

/* Per-draw shader inputs: bindings are indexed by the shader's own binding
 * table index (0..15). */
typedef struct {
    const struct nxgpu_shader *sh;
    const nxg_val *in;                   /* one per io entry (inputs used) */
    nxg_val *out;                        /* one per io entry (outputs filled) */
    const uint8_t *uni[NXIR_MAX_BINDINGS];
    const struct nxgpu_texture *tex[NXIR_MAX_BINDINGS];
    const struct nxgpu_sampler *samp[NXIR_MAX_BINDINGS];
} nxg_shader_ctx_t;

/* Runs one invocation. Returns 0, or -1 if the module stopped at its cost
 * bound (cannot happen for a validated module; checked anyway). */
int nxg_run_shader(nxg_shader_ctx_t *ctx);

/* Match IF/ELSE/ENDIF and LOOP/ENDLOOP of a validated module. */
void nxg_shader_link(struct nxgpu_shader *sh);

/* Vertex formats (nxgpu_vertex_format_t): byte size and the NXIR type they feed, 0 if unknown */
uint32_t nxg_vertex_format_size(uint32_t format);
uint8_t nxg_vertex_format_type(uint32_t format);

/* Pixel formats */
uint32_t nxg_format_is_color(uint32_t format);
void nxg_pixel_pack(uint32_t format, const float rgba[4], uint8_t *out);
void nxg_pixel_unpack(uint32_t format, const uint8_t *in, float rgba[4]);
void nxg_texture_fill(struct nxgpu_texture *t, uint32_t mip, const float rgba[4]);
void nxg_texture_fill_depth(struct nxgpu_texture *t, uint32_t mip, float depth);

/* Resolved state of a render pass while it is recorded or executed. */
typedef struct {
    int in_pass;
    uint32_t color_count;
    struct nxgpu_texture *color[NXGPU_MAX_COLOR_ATTACHMENTS];
    uint32_t color_mip[NXGPU_MAX_COLOR_ATTACHMENTS];
    struct nxgpu_texture *depth;
    uint32_t width, height;              /* size of the attachments */
    struct nxgpu_pipeline *pipe;
    struct { struct nxgpu_buffer *buf; uint64_t offset; } vb[NXGPU_MAX_VERTEX_BUFFERS];
    struct { struct nxgpu_buffer *buf; uint64_t offset; uint32_t bits; } ib;
    struct {
        uint32_t kind;                   /* 0 = unset, else NXIR_BIND_* */
        struct nxgpu_buffer *buf; uint64_t offset, size;
        struct nxgpu_texture *tex; struct nxgpu_sampler *samp;
    } bind[NXGPU_MAX_BINDINGS];
    nxgpu_viewport_t viewport;
    nxgpu_rect_t scissor;
} nxg_state_t;

void nxg_exec_draw(nxg_state_t *s, const nxg_cmd_t *cmd, int indexed);

/* Copies (bounds already validated). */
void nxg_exec_copy_b2t(const nxg_cmd_t *cmd);
void nxg_exec_copy_t2b(const nxg_cmd_t *cmd);

#endif /* NXGPU_SOFT_H */
