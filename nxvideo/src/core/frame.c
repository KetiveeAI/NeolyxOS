/*
 * NXVideo - counted frame buffers and frame pools
 *
 * Every decoded picture lives in a struct nxvideo_frame_buf: one block of
 * memory holding all planes, a reference count and (optionally) the pool
 * it came from. nxvideo_frame_info_t is only a view of that buffer plus
 * per-picture metadata; nxvideo_frame_ref() and nxvideo_frame_free() move
 * the count.
 *
 * Layout: the picture is padded up to the next multiple of 16 rows and
 * columns (so a decoder can write whole macroblocks / MCUs), every row
 * (linesize) is a multiple of 32 bytes and every plane starts on a 32-byte
 * boundary.
 *
 * Pools: a pool lets at most max_frames buffers be referenced at once and
 * keeps buffers that come back for the next request of a fitting size.
 * nxvideo_frame_pool_destroy() with frames still referenced only marks the
 * pool as dead; the last frame to go frees the pool itself.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "../nxv_internal.h"

#define NXV_FRAME_ALIGN     32u
#define NXV_POOL_MAX_FRAMES 64
/* Upper bound for one buffer: the largest legal picture (NXVIDEO_MAX_PIXELS)
 * as 4 bytes per pixel with padding stays far below this. */
#define NXV_FRAME_MAX_BYTES ((uint64_t)1 << 31)

struct nxvideo_frame_pool;

struct nxvideo_frame_buf {
    int32_t                     refcount;
    struct nxvideo_frame_pool  *pool;       /* NULL: plain allocation */
    uint8_t                    *mem;        /* what malloc returned */
    uint8_t                    *base;       /* mem rounded up to NXV_FRAME_ALIGN */
    size_t                      capacity;   /* usable bytes from base */
    struct nxvideo_frame_buf   *next;       /* pool free list */
};

struct nxvideo_frame_pool {
    int                         max_frames;
    int                         out;        /* buffers with refcount > 0 */
    int                         idle;       /* buffers on the free list */
    int                         dead;       /* destroy() was called */
    struct nxvideo_frame_buf   *free_list;
};

/* Plane geometry of one picture. */
typedef struct {
    int      planes;
    int32_t  linesize[4];
    uint64_t offset[4];
    uint64_t total;
} nxv_layout_t;

static uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

/* Compute plane sizes for format at width x height (already checked).
 * NXVIDEO_ERROR_UNSUPPORTED for formats no decoder writes. */
static nxvideo_error_t compute_layout(nxvideo_pixel_format_t format, int32_t width, int32_t height,
                                      nxv_layout_t *lay) {
    uint64_t pw = align_up((uint64_t)width, 16), ph = align_up((uint64_t)height, 16);
    uint64_t cw = pw, chh = ph, bpp = 1;
    int planes = 3;

    memset(lay, 0, sizeof *lay);
    switch (format) {
    case NXVIDEO_PIXEL_YUV420P: cw = pw / 2; chh = ph / 2; break;
    case NXVIDEO_PIXEL_YUV422P: cw = pw / 2; break;
    case NXVIDEO_PIXEL_YUV444P: break;
    case NXVIDEO_PIXEL_GRAY8:   planes = 1; break;
    case NXVIDEO_PIXEL_RGB24:
    case NXVIDEO_PIXEL_BGR24:   planes = 1; bpp = 3; break;
    case NXVIDEO_PIXEL_RGBA32:
    case NXVIDEO_PIXEL_BGRA32:  planes = 1; bpp = 4; break;
    case NXVIDEO_PIXEL_NV12:
    case NXVIDEO_PIXEL_P010:    return NXVIDEO_ERROR_UNSUPPORTED;
    default:                    return NXVIDEO_ERROR_INVALID;
    }

    lay->planes = planes;
    {
        uint64_t ls0 = align_up(pw * bpp, NXV_FRAME_ALIGN);
        uint64_t ls1 = align_up(cw, NXV_FRAME_ALIGN);
        uint64_t off = 0;
        if (ls0 > INT32_MAX) return NXVIDEO_ERROR_LIMIT;
        lay->linesize[0] = (int32_t)ls0;
        lay->offset[0] = 0;
        off = ls0 * ph;
        for (int i = 1; i < planes; i++) {
            lay->linesize[i] = (int32_t)ls1;
            lay->offset[i] = off;
            off += ls1 * chh;           /* multiples of 32: next plane stays aligned */
        }
        if (off > NXV_FRAME_MAX_BYTES) return NXVIDEO_ERROR_LIMIT;
        lay->total = off;
    }
    return NXVIDEO_SUCCESS;
}

static void buf_destroy(struct nxvideo_frame_buf *b) {
    if (!b) return;
    free(b->mem);
    free(b);
}

static nxvideo_error_t buf_new(size_t size, struct nxvideo_frame_buf **out) {
    struct nxvideo_frame_buf *b = (struct nxvideo_frame_buf *)calloc(1, sizeof *b);
    uintptr_t a;
    *out = NULL;
    if (!b) return NXVIDEO_ERROR_NO_MEMORY;
    if (size > SIZE_MAX - NXV_FRAME_ALIGN) { free(b); return NXVIDEO_ERROR_LIMIT; }
    b->mem = (uint8_t *)malloc(size + NXV_FRAME_ALIGN);
    if (!b->mem) { free(b); return NXVIDEO_ERROR_NO_MEMORY; }
    a = ((uintptr_t)b->mem + (NXV_FRAME_ALIGN - 1)) & ~(uintptr_t)(NXV_FRAME_ALIGN - 1);
    b->base = (uint8_t *)a;
    b->capacity = size;
    *out = b;
    return NXVIDEO_SUCCESS;
}

/* Point out's planes into b according to lay and reset its metadata. */
static void fill_frame(nxvideo_frame_info_t *out, struct nxvideo_frame_buf *b, const nxv_layout_t *lay,
                       nxvideo_pixel_format_t format, int32_t width, int32_t height) {
    memset(out, 0, sizeof *out);
    for (int i = 0; i < lay->planes; i++) {
        out->data[i] = b->base + lay->offset[i];
        out->linesize[i] = lay->linesize[i];
    }
    out->width = width;
    out->height = height;
    out->format = format;
    out->buf = b;
}

static nxvideo_error_t check_request(nxvideo_pixel_format_t format, int32_t width, int32_t height,
                                     nxv_layout_t *lay) {
    nxvideo_error_t rc = nxv_check_dimensions(width, height);
    if (rc != NXVIDEO_SUCCESS) return rc;
    return compute_layout(format, width, height, lay);
}

nxvideo_error_t nxvideo_frame_alloc(nxvideo_frame_info_t *out, nxvideo_pixel_format_t format,
                                    int32_t width, int32_t height) {
    nxv_layout_t lay;
    struct nxvideo_frame_buf *b;
    nxvideo_error_t rc;
    if (!out) return NXVIDEO_ERROR_INVALID;
    memset(out, 0, sizeof *out);
    rc = check_request(format, width, height, &lay);
    if (rc != NXVIDEO_SUCCESS) return rc;
    rc = buf_new((size_t)lay.total, &b);
    if (rc != NXVIDEO_SUCCESS) return rc;
    b->refcount = 1;
    fill_frame(out, b, &lay, format, width, height);
    return NXVIDEO_SUCCESS;
}

nxvideo_frame_pool_t nxvideo_frame_pool_create(int max_frames) {
    struct nxvideo_frame_pool *p;
    if (max_frames < 1 || max_frames > NXV_POOL_MAX_FRAMES) return NULL;
    p = (struct nxvideo_frame_pool *)calloc(1, sizeof *p);
    if (!p) return NULL;
    p->max_frames = max_frames;
    return p;
}

static void pool_free_idle(struct nxvideo_frame_pool *p) {
    while (p->free_list) {
        struct nxvideo_frame_buf *b = p->free_list;
        p->free_list = b->next;
        buf_destroy(b);
    }
    p->idle = 0;
}

void nxvideo_frame_pool_destroy(nxvideo_frame_pool_t pool) {
    if (!pool || pool->dead) return;
    pool_free_idle(pool);
    if (pool->out == 0) { free(pool); return; }
    pool->dead = 1;     /* the last nxvideo_frame_free() finishes the job */
}

nxvideo_error_t nxvideo_frame_pool_get(nxvideo_frame_pool_t pool, nxvideo_pixel_format_t format,
                                       int32_t width, int32_t height, nxvideo_frame_info_t *out) {
    nxv_layout_t lay;
    struct nxvideo_frame_buf *b = NULL, **link;
    nxvideo_error_t rc;
    if (!out) return NXVIDEO_ERROR_INVALID;
    memset(out, 0, sizeof *out);
    if (!pool || pool->dead) return NXVIDEO_ERROR_INVALID;
    rc = check_request(format, width, height, &lay);
    if (rc != NXVIDEO_SUCCESS) return rc;
    if (pool->out >= pool->max_frames) return NXVIDEO_ERROR_LIMIT;

    /* A returned buffer that is big enough, but not wastefully big (more
     * than twice the need), is reused as it is. */
    for (link = &pool->free_list; *link; link = &(*link)->next) {
        uint64_t cap = (*link)->capacity;
        if (cap >= lay.total && cap / 2 <= lay.total) {
            b = *link;
            *link = b->next;
            b->next = NULL;
            pool->idle--;
            break;
        }
    }
    if (!b) {
        /* Keep out + idle <= max_frames: drop the oldest idle buffer (the
         * size changed, or the stream switched format). */
        if (pool->out + pool->idle >= pool->max_frames && pool->free_list) {
            struct nxvideo_frame_buf *old = pool->free_list;
            pool->free_list = old->next;
            pool->idle--;
            buf_destroy(old);
        }
        rc = buf_new((size_t)lay.total, &b);
        if (rc != NXVIDEO_SUCCESS) return rc;
    }
    b->pool = pool;
    b->refcount = 1;
    pool->out++;
    fill_frame(out, b, &lay, format, width, height);
    return NXVIDEO_SUCCESS;
}

nxvideo_error_t nxvideo_frame_ref(nxvideo_frame_info_t *dst, const nxvideo_frame_info_t *src) {
    if (!dst || !src || !src->buf) return NXVIDEO_ERROR_INVALID;
    if (src->buf->refcount <= 0 || src->buf->refcount == INT32_MAX) return NXVIDEO_ERROR_STATE;
    src->buf->refcount++;
    if (dst != src) memcpy(dst, src, sizeof *dst);
    return NXVIDEO_SUCCESS;
}

/* Last reference gone: back to the pool, or freed (with the pool itself
 * when it was destroyed and this was its last buffer out). */
static void buf_release(struct nxvideo_frame_buf *b) {
    struct nxvideo_frame_pool *p;
    if (b->refcount <= 0) return;           /* double free: ignore rather than corrupt */
    if (--b->refcount > 0) return;
    p = b->pool;
    if (!p) { buf_destroy(b); return; }
    p->out--;
    if (p->dead) {
        buf_destroy(b);
        if (p->out == 0) free(p);
        return;
    }
    b->next = p->free_list;
    p->free_list = b;
    p->idle++;
}

void nxvideo_frame_free(nxvideo_frame_info_t *frame) {
    if (!frame) return;
    if (frame->buf) buf_release(frame->buf);
    memset(frame, 0, sizeof *frame);
}
