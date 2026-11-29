/*
 * NXGPU - the NeolyxOS native GPU and rendering API, version 1.0 (declarations)
 *
 * Spec: docs/desktop/proposals/nxgpu-api-and-nxir.md
 * Architecture: docs/desktop/proposals/nxgpu-architecture.md
 *
 * An explicit, low-level API in the style of Metal and Direct3D 12:
 * the app records work into command buffers, submits them to a queue, and
 * tracks completion with fences. This header only declares the interface.
 * Backends implement it: software (phase G1), virtio-gpu (G3, G4) and the
 * native drivers after that. Nothing here needs a kernel call by itself.
 *
 * Rules for every function:
 *   - Returns NXGPU_OK (0) or a negative nxgpu_status_t. It never aborts and
 *     never reads a pointer the caller did not pass.
 *   - Every descriptor starts with `struct_size`. The caller sets it to
 *     sizeof(the struct). A library that is newer than the caller treats
 *     missing trailing fields as zero. This is how API 1.x grows by addition.
 *   - Handles are opaque. Passing a handle from another device, or one
 *     already destroyed, returns NXGPU_ERR_INVALID_ARG.
 *   - Destroying an object that a submitted command buffer still uses is
 *     safe: the library keeps it alive until the work finishes.
 *   - One thread per command buffer. Different command buffers may be
 *     recorded from different threads. Queue and device calls are thread
 *     safe (once the OS has threads).
 *   - Every submitted command buffer is validated in full before the GPU
 *     sees it: handles, ranges, formats, state, shader/pipeline match.
 *     A bad submit returns an error and runs nothing.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_NXGPU_H
#define NEOLYX_NXGPU_H

#include <stddef.h>
#include <stdint.h>

#include "nxir.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NXGPU_API_MAJOR 1
#define NXGPU_API_MINOR 0

/* ---- Status ---- */
typedef enum {
    NXGPU_OK                 = 0,
    NXGPU_ERR_INVALID_ARG    = -1,   /* null, out of range, wrong handle, bad struct_size */
    NXGPU_ERR_NO_MEMORY      = -2,
    NXGPU_ERR_UNSUPPORTED    = -3,   /* valid request this device/backend cannot do */
    NXGPU_ERR_INVALID_SHADER = -4,   /* NXIR validation failed (see nxgpu_last_shader_error) */
    NXGPU_ERR_INVALID_STATE  = -5,   /* call not allowed now, e.g. draw outside a render pass */
    NXGPU_ERR_BUSY           = -6,   /* swapchain image or resource not available yet */
    NXGPU_ERR_DEVICE_LOST    = -7,   /* the GPU hung or was reset; recreate the device */
    NXGPU_ERR_TIMEOUT        = -8,
    NXGPU_ERR_OUT_OF_RANGE   = -9,   /* offset/size/extent outside the object */
    NXGPU_ERR_MISMATCH       = -10   /* pipeline stages or bindings do not match */
} nxgpu_status_t;

/* ---- Opaque handles ---- */
typedef struct nxgpu_device    nxgpu_device_t;
typedef struct nxgpu_queue     nxgpu_queue_t;
typedef struct nxgpu_cmdbuf    nxgpu_cmdbuf_t;
typedef struct nxgpu_buffer    nxgpu_buffer_t;
typedef struct nxgpu_texture   nxgpu_texture_t;
typedef struct nxgpu_sampler   nxgpu_sampler_t;
typedef struct nxgpu_shader    nxgpu_shader_t;
typedef struct nxgpu_pipeline  nxgpu_pipeline_t;
typedef struct nxgpu_fence     nxgpu_fence_t;
typedef struct nxgpu_swapchain nxgpu_swapchain_t;

/* ---- Limits every device guarantees at least; query for the real values ---- */
#define NXGPU_MAX_COLOR_ATTACHMENTS 4u
#define NXGPU_MAX_VERTEX_BUFFERS    8u
#define NXGPU_MAX_VERTEX_ATTRIBS    16u
#define NXGPU_MAX_BINDINGS          NXIR_MAX_BIND_NUMBER

/* ====================================================================== */
/* Device                                                                  */
/* ====================================================================== */

typedef enum {
    NXGPU_BACKEND_AUTO     = 0,   /* best available; software when no GPU driver */
    NXGPU_BACKEND_SOFTWARE = 1,
    NXGPU_BACKEND_VIRTIO   = 2,
    NXGPU_BACKEND_INTEL    = 3,
    NXGPU_BACKEND_AMD      = 4,
    NXGPU_BACKEND_NVIDIA   = 5
} nxgpu_backend_t;

typedef struct {
    uint32_t struct_size;
    uint32_t backend;             /* nxgpu_backend_t; AUTO unless testing */
    uint32_t flags;               /* NXGPU_DEVICE_* */
    uint32_t reserved;
} nxgpu_device_desc_t;

#define NXGPU_DEVICE_VALIDATION 0x1u   /* extra checks and logging while developing */

typedef struct {
    uint32_t struct_size;
    uint32_t backend;
    char     name[64];            /* adapter name, UTF-8 */
    uint32_t max_texture_dim;     /* width and height of a 2D texture */
    uint32_t max_texture_mips;
    uint64_t max_buffer_size;     /* bytes */
    uint32_t max_color_attachments;
    uint32_t max_vertex_buffers;
    uint32_t max_vertex_attribs;
    uint32_t max_uniform_bytes;   /* one uniform block */
    uint32_t max_anisotropy;
    uint32_t supports_float_targets;  /* RGBA16F/RGBA32F as render targets */
    uint32_t supports_hdr_output;     /* a swapchain can use an HDR color space */
    uint32_t supports_compute;        /* reserved: always 0 in API 1.0 */
    uint64_t dedicated_memory;        /* bytes of GPU-only memory; 0 if shared */
    uint64_t shared_memory;           /* bytes of memory shared with the CPU */
} nxgpu_device_info_t;

nxgpu_status_t nxgpu_device_create(const nxgpu_device_desc_t *desc, nxgpu_device_t **out);
void           nxgpu_device_destroy(nxgpu_device_t *dev);
nxgpu_status_t nxgpu_device_get_info(const nxgpu_device_t *dev, nxgpu_device_info_t *out);

/* The reason the most recent NXGPU_ERR_INVALID_SHADER (or another error that
 * has more to say) happened on this device: a short static English text. */
const char    *nxgpu_last_error(const nxgpu_device_t *dev);

/* ====================================================================== */
/* Queues, command buffers and fences                                      */
/* ====================================================================== */

typedef enum {
    NXGPU_QUEUE_GRAPHICS = 0,     /* draw and copy */
    NXGPU_QUEUE_COMPUTE  = 1      /* reserved (phase G8): returns UNSUPPORTED */
} nxgpu_queue_type_t;

nxgpu_status_t nxgpu_device_get_queue(nxgpu_device_t *dev, uint32_t queue_type, nxgpu_queue_t **out);

/* A command buffer records commands and is then submitted once. A successful
 * submit consumes it: do not use the handle afterwards. A submit that fails
 * does not consume it (nothing ran); destroy it. Destroy a buffer that was
 * recorded but never submitted. */
nxgpu_status_t nxgpu_cmdbuf_create(nxgpu_queue_t *queue, nxgpu_cmdbuf_t **out);
void           nxgpu_cmdbuf_destroy(nxgpu_cmdbuf_t *cb);

/* Validates the whole buffer and queues it. fence may be NULL. When the fence
 * is given it is signalled after every command finished. */
nxgpu_status_t nxgpu_queue_submit(nxgpu_queue_t *queue, nxgpu_cmdbuf_t *cb, nxgpu_fence_t *fence);

nxgpu_status_t nxgpu_fence_create(nxgpu_device_t *dev, nxgpu_fence_t **out);
void           nxgpu_fence_destroy(nxgpu_fence_t *fence);
/* 1 when signalled, 0 when not yet, negative on error (DEVICE_LOST). */
int            nxgpu_fence_signaled(const nxgpu_fence_t *fence);
/* timeout_ns 0 polls; UINT64_MAX waits forever. TIMEOUT when it did not signal. */
nxgpu_status_t nxgpu_fence_wait(nxgpu_fence_t *fence, uint64_t timeout_ns);
/* Back to unsignalled so it can be submitted again. INVALID_STATE while pending. */
nxgpu_status_t nxgpu_fence_reset(nxgpu_fence_t *fence);

/* Waits until every submitted command buffer finished. */
nxgpu_status_t nxgpu_queue_wait_idle(nxgpu_queue_t *queue, uint64_t timeout_ns);

/* ====================================================================== */
/* Buffers and textures                                                    */
/* ====================================================================== */

typedef enum {
    NXGPU_MEM_GPU_ONLY = 0,   /* fastest; the CPU cannot touch it */
    NXGPU_MEM_UPLOAD   = 1,   /* the CPU writes, the GPU reads */
    NXGPU_MEM_READBACK = 2    /* the GPU writes, the CPU reads */
} nxgpu_memory_t;

#define NXGPU_BUFFER_VERTEX   0x01u
#define NXGPU_BUFFER_INDEX    0x02u
#define NXGPU_BUFFER_UNIFORM  0x04u
#define NXGPU_BUFFER_COPY_SRC 0x08u
#define NXGPU_BUFFER_COPY_DST 0x10u

typedef struct {
    uint32_t struct_size;
    uint32_t usage;           /* NXGPU_BUFFER_* */
    uint32_t memory;          /* nxgpu_memory_t */
    uint32_t reserved;
    uint64_t size;            /* bytes, > 0 */
} nxgpu_buffer_desc_t;

nxgpu_status_t nxgpu_buffer_create(nxgpu_device_t *dev, const nxgpu_buffer_desc_t *desc,
                                   nxgpu_buffer_t **out);
void           nxgpu_buffer_destroy(nxgpu_buffer_t *buf);
/* Persistent CPU pointer for UPLOAD and READBACK buffers (valid until the
 * buffer is destroyed); NULL for GPU_ONLY. The caller must not write while a
 * submitted command buffer that reads the range has not finished. */
void          *nxgpu_buffer_contents(nxgpu_buffer_t *buf);
uint64_t       nxgpu_buffer_size(const nxgpu_buffer_t *buf);

typedef enum {
    NXGPU_FORMAT_UNDEFINED     = 0,
    NXGPU_FORMAT_R8_UNORM      = 1,
    NXGPU_FORMAT_RG8_UNORM     = 2,
    NXGPU_FORMAT_RGBA8_UNORM   = 3,
    NXGPU_FORMAT_RGBA8_SRGB    = 4,
    NXGPU_FORMAT_BGRA8_UNORM   = 5,
    NXGPU_FORMAT_BGRA8_SRGB    = 6,
    NXGPU_FORMAT_RGB10A2_UNORM = 7,
    NXGPU_FORMAT_RGBA16_FLOAT  = 8,
    NXGPU_FORMAT_RGBA32_FLOAT  = 9,
    NXGPU_FORMAT_D32_FLOAT     = 10
} nxgpu_format_t;

#define NXGPU_TEXTURE_SAMPLED       0x01u
#define NXGPU_TEXTURE_RENDER_TARGET 0x02u
#define NXGPU_TEXTURE_COPY_SRC      0x04u
#define NXGPU_TEXTURE_COPY_DST      0x08u

typedef struct {
    uint32_t struct_size;
    uint32_t format;          /* nxgpu_format_t */
    uint32_t width;           /* 1 .. max_texture_dim */
    uint32_t height;
    uint32_t mip_levels;      /* 1 .. max_texture_mips; 0 means 1 */
    uint32_t usage;           /* NXGPU_TEXTURE_* */
} nxgpu_texture_desc_t;

nxgpu_status_t nxgpu_texture_create(nxgpu_device_t *dev, const nxgpu_texture_desc_t *desc,
                                    nxgpu_texture_t **out);
void           nxgpu_texture_destroy(nxgpu_texture_t *tex);
nxgpu_status_t nxgpu_texture_get_desc(const nxgpu_texture_t *tex, nxgpu_texture_desc_t *out);
/* Bytes per pixel of a format, 0 for UNDEFINED. */
uint32_t       nxgpu_format_bytes(uint32_t format);

typedef enum { NXGPU_FILTER_NEAREST = 0, NXGPU_FILTER_LINEAR = 1 } nxgpu_filter_t;
typedef enum { NXGPU_ADDRESS_CLAMP = 0, NXGPU_ADDRESS_REPEAT = 1, NXGPU_ADDRESS_MIRROR = 2 } nxgpu_address_t;

typedef struct {
    uint32_t struct_size;
    uint32_t min_filter;      /* nxgpu_filter_t */
    uint32_t mag_filter;
    uint32_t mip_filter;
    uint32_t address_u;       /* nxgpu_address_t */
    uint32_t address_v;
    uint32_t max_anisotropy;  /* 1 .. device max; 0 means 1 */
} nxgpu_sampler_desc_t;

nxgpu_status_t nxgpu_sampler_create(nxgpu_device_t *dev, const nxgpu_sampler_desc_t *desc,
                                    nxgpu_sampler_t **out);
void           nxgpu_sampler_destroy(nxgpu_sampler_t *s);

/* ====================================================================== */
/* Shaders and pipelines                                                   */
/* ====================================================================== */

/* Takes an NXIR module (nxir.h). The module is validated with nxir_validate
 * and copied; the caller may free `nxir` afterwards. INVALID_SHADER when
 * validation fails; nxgpu_last_error() then gives the reason. */
nxgpu_status_t nxgpu_shader_create(nxgpu_device_t *dev, const uint8_t *nxir, size_t size,
                                   nxgpu_shader_t **out);
void           nxgpu_shader_destroy(nxgpu_shader_t *sh);

typedef enum {
    NXGPU_VERTEX_F32x1 = 1, NXGPU_VERTEX_F32x2 = 2, NXGPU_VERTEX_F32x3 = 3, NXGPU_VERTEX_F32x4 = 4,
    NXGPU_VERTEX_U8x4_NORM = 5,
    NXGPU_VERTEX_I32x1 = 6, NXGPU_VERTEX_I32x2 = 7, NXGPU_VERTEX_I32x3 = 8, NXGPU_VERTEX_I32x4 = 9,
    NXGPU_VERTEX_U32x1 = 10, NXGPU_VERTEX_U32x2 = 11, NXGPU_VERTEX_U32x3 = 12, NXGPU_VERTEX_U32x4 = 13
} nxgpu_vertex_format_t;

typedef enum { NXGPU_STEP_VERTEX = 0, NXGPU_STEP_INSTANCE = 1 } nxgpu_step_t;

typedef struct {
    uint32_t stride;          /* bytes between elements; 0 = buffer slot unused */
    uint32_t step;            /* nxgpu_step_t */
} nxgpu_vertex_buffer_layout_t;

typedef struct {
    uint32_t location;        /* NXIR user input slot */
    uint32_t buffer_slot;     /* 0 .. NXGPU_MAX_VERTEX_BUFFERS - 1 */
    uint32_t format;          /* nxgpu_vertex_format_t */
    uint32_t offset;          /* bytes from the start of one element */
} nxgpu_vertex_attrib_t;

typedef enum {
    NXGPU_TOPOLOGY_TRIANGLE_LIST = 0, NXGPU_TOPOLOGY_TRIANGLE_STRIP = 1,
    NXGPU_TOPOLOGY_LINE_LIST = 2, NXGPU_TOPOLOGY_LINE_STRIP = 3, NXGPU_TOPOLOGY_POINT_LIST = 4
} nxgpu_topology_t;

typedef enum { NXGPU_CULL_NONE = 0, NXGPU_CULL_FRONT = 1, NXGPU_CULL_BACK = 2 } nxgpu_cull_t;
typedef enum { NXGPU_FRONT_CCW = 0, NXGPU_FRONT_CW = 1 } nxgpu_front_face_t;

typedef enum {
    NXGPU_BLEND_ZERO = 0, NXGPU_BLEND_ONE = 1,
    NXGPU_BLEND_SRC_ALPHA = 2, NXGPU_BLEND_ONE_MINUS_SRC_ALPHA = 3,
    NXGPU_BLEND_DST_ALPHA = 4, NXGPU_BLEND_ONE_MINUS_DST_ALPHA = 5,
    NXGPU_BLEND_SRC_COLOR = 6, NXGPU_BLEND_DST_COLOR = 7
} nxgpu_blend_factor_t;

typedef enum {
    NXGPU_BLEND_OP_ADD = 0, NXGPU_BLEND_OP_SUBTRACT = 1, NXGPU_BLEND_OP_REV_SUBTRACT = 2,
    NXGPU_BLEND_OP_MIN = 3, NXGPU_BLEND_OP_MAX = 4
} nxgpu_blend_op_t;

#define NXGPU_WRITE_R 0x1u
#define NXGPU_WRITE_G 0x2u
#define NXGPU_WRITE_B 0x4u
#define NXGPU_WRITE_A 0x8u
#define NXGPU_WRITE_ALL 0xFu

typedef struct {
    uint32_t format;          /* color attachment format; UNDEFINED = slot unused */
    uint32_t blend_enable;
    uint32_t src_color, dst_color, color_op;
    uint32_t src_alpha, dst_alpha, alpha_op;
    uint32_t write_mask;      /* NXGPU_WRITE_*; 0 means ALL */
} nxgpu_color_target_t;

typedef enum {
    NXGPU_COMPARE_NEVER = 0, NXGPU_COMPARE_LESS = 1, NXGPU_COMPARE_EQUAL = 2,
    NXGPU_COMPARE_LESS_EQUAL = 3, NXGPU_COMPARE_GREATER = 4, NXGPU_COMPARE_NOT_EQUAL = 5,
    NXGPU_COMPARE_GREATER_EQUAL = 6, NXGPU_COMPARE_ALWAYS = 7
} nxgpu_compare_t;

typedef struct {
    uint32_t struct_size;
    const nxgpu_shader_t *vertex;       /* required, NXIR vertex stage */
    const nxgpu_shader_t *fragment;     /* required, NXIR fragment stage */
    nxgpu_vertex_buffer_layout_t vertex_buffers[NXGPU_MAX_VERTEX_BUFFERS];
    nxgpu_vertex_attrib_t        attribs[NXGPU_MAX_VERTEX_ATTRIBS];
    uint32_t attrib_count;
    uint32_t topology;                  /* nxgpu_topology_t */
    uint32_t cull;                      /* nxgpu_cull_t */
    uint32_t front_face;                /* nxgpu_front_face_t */
    nxgpu_color_target_t color[NXGPU_MAX_COLOR_ATTACHMENTS];
    uint32_t depth_format;              /* UNDEFINED or D32_FLOAT */
    uint32_t depth_test;                /* 0/1 */
    uint32_t depth_write;               /* 0/1 */
    uint32_t depth_compare;             /* nxgpu_compare_t */
} nxgpu_pipeline_desc_t;

/* Pipeline creation links the stages and fails with MISMATCH when:
 *   - a vertex output the fragment shader reads does not exist or differs in type;
 *   - a vertex shader input has no attribute, or an attribute's format does
 *     not fit the shader's input type;
 *   - the fragment shader writes a color slot with no color target;
 *   - a binding number is used with two different kinds across the stages. */
nxgpu_status_t nxgpu_pipeline_create(nxgpu_device_t *dev, const nxgpu_pipeline_desc_t *desc,
                                     nxgpu_pipeline_t **out);
void           nxgpu_pipeline_destroy(nxgpu_pipeline_t *p);

/* ====================================================================== */
/* Recording commands                                                      */
/* ====================================================================== */

typedef enum { NXGPU_LOAD_LOAD = 0, NXGPU_LOAD_CLEAR = 1, NXGPU_LOAD_DONT_CARE = 2 } nxgpu_load_op_t;
typedef enum { NXGPU_STORE_STORE = 0, NXGPU_STORE_DONT_CARE = 1 } nxgpu_store_op_t;

typedef struct {
    nxgpu_texture_t *texture;
    uint32_t mip_level;
    uint32_t load_op;           /* nxgpu_load_op_t */
    uint32_t store_op;          /* nxgpu_store_op_t */
    float    clear_color[4];
} nxgpu_color_attachment_t;

typedef struct {
    nxgpu_texture_t *texture;
    uint32_t load_op;
    uint32_t store_op;
    float    clear_depth;       /* 0..1 */
} nxgpu_depth_attachment_t;

typedef struct {
    uint32_t struct_size;
    uint32_t color_count;       /* 1 .. NXGPU_MAX_COLOR_ATTACHMENTS */
    nxgpu_color_attachment_t color[NXGPU_MAX_COLOR_ATTACHMENTS];
    nxgpu_depth_attachment_t depth;   /* texture NULL = no depth */
} nxgpu_render_pass_desc_t;

typedef struct { float x, y, width, height, min_depth, max_depth; } nxgpu_viewport_t;
typedef struct { int32_t x, y; uint32_t width, height; } nxgpu_rect_t;

/* Commands return a status for what can be checked when recording (null or
 * wrong handles, an unknown enum, a call outside its scope). Everything else
 * is checked in full at nxgpu_queue_submit. */
nxgpu_status_t nxgpu_cmd_begin_render_pass(nxgpu_cmdbuf_t *cb, const nxgpu_render_pass_desc_t *desc);
nxgpu_status_t nxgpu_cmd_end_render_pass(nxgpu_cmdbuf_t *cb);

/* Valid inside a render pass: */
nxgpu_status_t nxgpu_cmd_set_pipeline(nxgpu_cmdbuf_t *cb, const nxgpu_pipeline_t *pipeline);
nxgpu_status_t nxgpu_cmd_set_viewport(nxgpu_cmdbuf_t *cb, const nxgpu_viewport_t *vp);
nxgpu_status_t nxgpu_cmd_set_scissor(nxgpu_cmdbuf_t *cb, const nxgpu_rect_t *rect);
nxgpu_status_t nxgpu_cmd_set_vertex_buffer(nxgpu_cmdbuf_t *cb, uint32_t slot,
                                           const nxgpu_buffer_t *buf, uint64_t offset);
nxgpu_status_t nxgpu_cmd_set_index_buffer(nxgpu_cmdbuf_t *cb, const nxgpu_buffer_t *buf,
                                          uint64_t offset, uint32_t index_bits /* 16 or 32 */);
nxgpu_status_t nxgpu_cmd_bind_uniform(nxgpu_cmdbuf_t *cb, uint32_t binding,
                                      const nxgpu_buffer_t *buf, uint64_t offset, uint64_t size);
nxgpu_status_t nxgpu_cmd_bind_texture(nxgpu_cmdbuf_t *cb, uint32_t binding, const nxgpu_texture_t *tex);
nxgpu_status_t nxgpu_cmd_bind_sampler(nxgpu_cmdbuf_t *cb, uint32_t binding, const nxgpu_sampler_t *s);
nxgpu_status_t nxgpu_cmd_draw(nxgpu_cmdbuf_t *cb, uint32_t vertex_count, uint32_t instance_count,
                              uint32_t first_vertex, uint32_t first_instance);
nxgpu_status_t nxgpu_cmd_draw_indexed(nxgpu_cmdbuf_t *cb, uint32_t index_count, uint32_t instance_count,
                                      uint32_t first_index, int32_t base_vertex, uint32_t first_instance);

/* Valid outside a render pass: */
nxgpu_status_t nxgpu_cmd_copy_buffer(nxgpu_cmdbuf_t *cb, const nxgpu_buffer_t *src, uint64_t src_offset,
                                     const nxgpu_buffer_t *dst, uint64_t dst_offset, uint64_t size);
nxgpu_status_t nxgpu_cmd_copy_buffer_to_texture(nxgpu_cmdbuf_t *cb, const nxgpu_buffer_t *src,
                                                uint64_t src_offset, uint32_t bytes_per_row,
                                                const nxgpu_texture_t *dst, uint32_t mip_level,
                                                const nxgpu_rect_t *region);
nxgpu_status_t nxgpu_cmd_copy_texture_to_buffer(nxgpu_cmdbuf_t *cb, const nxgpu_texture_t *src,
                                                uint32_t mip_level, const nxgpu_rect_t *region,
                                                const nxgpu_buffer_t *dst, uint64_t dst_offset,
                                                uint32_t bytes_per_row);

/* ====================================================================== */
/* Presenting: swapchains, frame pacing, colour                            */
/* ====================================================================== */

typedef enum {
    NXGPU_SURFACE_OFFSCREEN = 0,   /* no screen; the software backend and tests */
    NXGPU_SURFACE_WINDOW    = 1,   /* a window of the window server (nxwindow) */
    NXGPU_SURFACE_DISPLAY   = 2    /* a whole output: direct scanout (G5) */
} nxgpu_surface_kind_t;

typedef enum {
    NXGPU_PRESENT_FIFO      = 0,   /* wait for vblank; never tears; the default */
    NXGPU_PRESENT_MAILBOX   = 1,   /* newest frame wins at vblank */
    NXGPU_PRESENT_IMMEDIATE = 2    /* may tear; lowest latency */
} nxgpu_present_mode_t;

typedef enum {
    NXGPU_COLORSPACE_SRGB            = 0,
    NXGPU_COLORSPACE_DISPLAY_P3      = 1,
    NXGPU_COLORSPACE_LINEAR_EXTENDED = 2,   /* float, scRGB-style, for HDR */
    NXGPU_COLORSPACE_BT2020_PQ       = 3    /* HDR10 */
} nxgpu_colorspace_t;

typedef struct {
    uint32_t struct_size;
    uint32_t surface_kind;      /* nxgpu_surface_kind_t */
    uint64_t surface_id;        /* window id (WINDOW) or output id (DISPLAY); 0 for OFFSCREEN */
    uint32_t width, height;     /* 0 = the surface's size */
    uint32_t format;            /* nxgpu_format_t, a color format */
    uint32_t image_count;       /* 2 .. 4 */
    uint32_t present_mode;      /* nxgpu_present_mode_t */
    uint32_t color_space;       /* nxgpu_colorspace_t */
} nxgpu_swapchain_desc_t;

typedef struct {
    uint32_t struct_size;
    uint64_t present_at_ns;     /* show no earlier than this monotonic time; 0 = next vblank */
    const nxgpu_rect_t *damage; /* optional changed rectangles; NULL = the whole image */
    uint32_t damage_count;
} nxgpu_present_info_t;

typedef struct {
    uint32_t struct_size;
    uint64_t last_present_ns;   /* when the latest presented frame became visible */
    uint64_t last_vblank_ns;
    uint64_t refresh_period_ns; /* 0 when unknown */
    uint64_t frames_presented;
    uint64_t frames_dropped;    /* replaced before they were shown (MAILBOX) or late */
} nxgpu_present_timing_t;

nxgpu_status_t nxgpu_swapchain_create(nxgpu_device_t *dev, const nxgpu_swapchain_desc_t *desc,
                                      nxgpu_swapchain_t **out);
void           nxgpu_swapchain_destroy(nxgpu_swapchain_t *sc);
/* Gives the next image to draw into. BUSY when none is free and timeout_ns is 0;
 * TIMEOUT after waiting. The texture belongs to the swapchain: do not destroy it. */
nxgpu_status_t nxgpu_swapchain_acquire(nxgpu_swapchain_t *sc, uint64_t timeout_ns,
                                       nxgpu_texture_t **out_image, uint32_t *out_index);
nxgpu_status_t nxgpu_swapchain_present(nxgpu_queue_t *queue, nxgpu_swapchain_t *sc,
                                       uint32_t image_index, const nxgpu_present_info_t *info);
nxgpu_status_t nxgpu_swapchain_resize(nxgpu_swapchain_t *sc, uint32_t width, uint32_t height);
nxgpu_status_t nxgpu_swapchain_get_timing(const nxgpu_swapchain_t *sc, nxgpu_present_timing_t *out);

#ifdef __cplusplus
}
#endif

#endif /* NEOLYX_NXGPU_H */
