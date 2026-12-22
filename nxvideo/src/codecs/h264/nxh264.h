/*
 * NXH264 - NeolyxOS H.264 / AVC video decoder (ITU-T Rec. H.264)
 *
 * A self-contained software decoder written from the specification.
 * Portable C11, no threads, no global state, no stdio: any number of
 * decoders can exist side by side.
 *
 * Supported: Constrained Baseline, Main and High profile, progressive
 * frames, 4:2:0, 8 bits per sample (CAVLC and CABAC, I / P / B slices,
 * 8x8 transform, scaling lists, weighted prediction, in-loop deblocking).
 *
 * Not supported (NXH264_ERR_UNSUPPORTED, nxh264_unsupported_reason() says
 * which): interlaced coding (field pictures, MBAFF), slice groups (FMO),
 * data partitioning, SP / SI slices, bit depths above 8, 4:0:0, 4:2:2 and
 * 4:4:4. One combination inside High profile is refused as well: P / B
 * slices with cabac_init_idc 1 in a stream that enables the 8x8 transform
 * (see h264_decoder.c). NAL units of the scalable and multiview extensions
 * are skipped, so only the base layer / base view of such a stream is
 * decoded.
 *
 * Use:
 *   nxh264_create(&cfg, &dec);
 *   nxh264_set_avcc(dec, avcC, size);        (MP4; skip for Annex B streams)
 *   for each access unit in decode order:
 *       nxh264_decode(dec, data, size, pts);
 *       while (nxh264_get_frame(dec, &f) == NXH264_OK) use f;
 *   nxh264_flush(dec); then nxh264_get_frame() until NXH264_ERR_AGAIN.
 *   nxh264_destroy(dec);
 *
 * Frames come out in display order. The planes of a frame stay valid
 * until the next nxh264_decode / flush / reset / destroy call.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXH264_H
#define NXH264_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    NXH264_OK               = 0,
    NXH264_ERR_INVALID      = -1,   /* bad argument */
    NXH264_ERR_NOMEM        = -2,
    NXH264_ERR_DATA         = -3,   /* damaged bitstream; the picture was concealed or dropped */
    NXH264_ERR_UNSUPPORTED  = -4,   /* valid stream that uses a feature this decoder lacks */
    NXH264_ERR_LIMIT        = -5,   /* picture size or DPB memory over the configured limits */
    NXH264_ERR_AGAIN        = -6,   /* get_frame: nothing ready; decode: fetch frames first */
};

/* Limits for untrusted streams. A zero field means the built-in default. */
typedef struct {
    int32_t max_width;          /* default 8192 */
    int32_t max_height;         /* default 8192 */
    int64_t max_pixels;         /* coded width * height, default 4096 * 4096 */
    int64_t max_dpb_bytes;      /* all picture buffers together, default 512 MiB */
} nxh264_config_t;

typedef struct {
    const uint8_t *plane[3];    /* Y, Cb, Cr; 4:2:0, 8 bits; the visible area (cropping applied) */
    int32_t  stride[3];
    int32_t  width, height;     /* visible size */
    int64_t  pts;               /* the value passed to nxh264_decode for this picture */
    int32_t  poc;               /* picture order count (display order inside one sequence) */
    uint8_t  keyframe;          /* 1: IDR picture */
    uint8_t  corrupt;           /* 1: part of the picture was concealed */
    uint8_t  full_range;        /* VUI video_full_range_flag */
    uint8_t  matrix;            /* VUI matrix_coefficients (2 = unspecified, 1 = BT.709, 5/6 = BT.601) */
    uint8_t  slice_type;        /* 'I', 'P' or 'B' (type of the first slice) */
    uint32_t sar_num, sar_den;  /* sample aspect ratio, 0/0 when not signalled */
} nxh264_frame_t;

typedef struct nxh264 nxh264_t;

/* cfg may be NULL (all defaults). */
int  nxh264_create(const nxh264_config_t *cfg, nxh264_t **out);
void nxh264_destroy(nxh264_t *dec);

/* AVCDecoderConfigurationRecord from an MP4 'avcC' box: stores its
 * parameter sets and switches nxh264_decode to length-prefixed NAL units. */
int nxh264_set_avcc(nxh264_t *dec, const uint8_t *data, size_t size);

/* NAL unit framing for nxh264_decode: 0 = Annex B start codes (the
 * default), 1, 2 or 4 = bytes in the length prefix of each NAL unit. */
int nxh264_set_nal_length_size(nxh264_t *dec, int bytes);

/* NXH264_ERR_UNSUPPORTED when a stored sequence parameter set needs a
 * feature the decoder lacks (useful right after nxh264_set_avcc). */
int nxh264_check_support(nxh264_t *dec);

/* Decode one access unit (all NAL units of one picture, plus parameter
 * sets and SEI). A damaged picture is concealed and still output; the call
 * then returns NXH264_ERR_DATA. */
int nxh264_decode(nxh264_t *dec, const uint8_t *data, size_t size, int64_t pts);

/* The next picture in display order, or NXH264_ERR_AGAIN. */
int nxh264_get_frame(nxh264_t *dec, nxh264_frame_t *out);

/* How many pictures nxh264_get_frame can return right now. */
int nxh264_frames_ready(const nxh264_t *dec);

/* End of stream: every picture still held back becomes available. */
int nxh264_flush(nxh264_t *dec);

/* After a seek: forget all pictures (parameter sets are kept). Decoding
 * resumes at the next picture that contains only intra slices. */
void nxh264_reset(nxh264_t *dec);

const char *nxh264_strerror(int err);
/* Why the last call returned NXH264_ERR_UNSUPPORTED ("" when it did not). */
const char *nxh264_unsupported_reason(const nxh264_t *dec);

#ifdef __cplusplus
}
#endif

#endif /* NXH264_H */
