/*
 * NXVideo - colour conversion and scaling
 *
 * Decoders output planar Y'CbCr. A window buffer wants BGRA (XRGB8888).
 * These calls do that step in software with integer arithmetic.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXVIDEO_CONVERT_H
#define NXVIDEO_CONVERT_H

#include "nxvideo_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NXVIDEO_SCALE_NEAREST   = 0,
    NXVIDEO_SCALE_BILINEAR  = 1,
} nxvideo_scale_filter_t;

/* Convert a frame to BGRA at its own size. dst holds frame->height rows of
 * dst_stride bytes; dst_stride >= frame->width * 4. Alpha is written as 255.
 * The frame's matrix and full_range choose the arithmetic (see
 * nxvideo_matrix_t for the unspecified case). Chroma is repeated, not
 * interpolated. Accepts YUV420P, YUV422P, YUV444P, GRAY8, RGB24, BGR24,
 * RGBA32 and BGRA32. */
nxvideo_error_t nxvideo_convert_to_bgra(const nxvideo_frame_info_t *frame, uint8_t *dst, int32_t dst_stride);

/* Resize a BGRA picture. Bilinear takes the four nearest source pixels,
 * which is right for enlarging and for shrinking down to half size; below
 * that it skips source pixels. src and dst must not overlap. */
nxvideo_error_t nxvideo_scale_bgra(const uint8_t *src, int32_t src_w, int32_t src_h, int32_t src_stride,
                                   uint8_t *dst, int32_t dst_w, int32_t dst_h, int32_t dst_stride,
                                   nxvideo_scale_filter_t filter);

/* Convert and resize in one call: the whole frame is drawn into the
 * dst_w x dst_h rectangle at dst. This is the call that replaces the 1.0
 * nxvideo_frame_to_texture(). Uses a temporary buffer of the frame's size
 * when the sizes differ (NXVIDEO_ERROR_NO_MEMORY). */
nxvideo_error_t nxvideo_frame_to_bgra(const nxvideo_frame_info_t *frame, uint8_t *dst, int32_t dst_w, int32_t dst_h,
                                      int32_t dst_stride, nxvideo_scale_filter_t filter);

/* The largest rectangle with the picture's shape that fits in a
 * box_w x box_h area, centred (for letterboxing). Outputs may be NULL. */
void nxvideo_fit_rect(int32_t src_w, int32_t src_h, int32_t box_w, int32_t box_h,
                      int32_t *x, int32_t *y, int32_t *w, int32_t *h);

#ifdef __cplusplus
}
#endif

#endif /* NXVIDEO_CONVERT_H */
