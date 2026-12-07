/*
 * NXVideo - basic types shared by every part of the engine
 *
 * Errors, codec and pixel format numbers, stream descriptions, packets
 * (compressed data from a container) and frames (decoded pictures).
 *
 * Time: every timestamp in the engine API is in microseconds (int64_t,
 * names ending in _us). The older double fields (seconds) are kept next to
 * them for code written against NXVideo 1.0.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXVIDEO_TYPES_H
#define NXVIDEO_TYPES_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============ Version ============ */
#define NXVIDEO_VERSION_MAJOR   2
#define NXVIDEO_VERSION_MINOR   0
#define NXVIDEO_VERSION_PATCH   0
#define NXVIDEO_VERSION_STRING  "2.0.0"

/* ============ Limits ============
 * Media files are untrusted input. Every size read from a file is checked
 * against these before anything is allocated. A file that needs more is
 * refused with NXVIDEO_ERROR_LIMIT, never truncated silently. */
#ifndef NXVIDEO_MAX_WIDTH
#define NXVIDEO_MAX_WIDTH           8192
#endif
#ifndef NXVIDEO_MAX_HEIGHT
#define NXVIDEO_MAX_HEIGHT          8192
#endif
#ifndef NXVIDEO_MAX_PIXELS
#define NXVIDEO_MAX_PIXELS          (4096 * 4096)       /* width * height of one frame */
#endif
#ifndef NXVIDEO_MAX_STREAMS
#define NXVIDEO_MAX_STREAMS         8                   /* tracks kept per file; further ones are ignored */
#endif
#ifndef NXVIDEO_MAX_INDEX_ENTRIES
#define NXVIDEO_MAX_INDEX_ENTRIES   (1u << 20)          /* samples indexed per track (32 bytes each) */
#endif
#ifndef NXVIDEO_MAX_PACKET_SIZE
#define NXVIDEO_MAX_PACKET_SIZE     (16u * 1024 * 1024) /* one compressed sample */
#endif
#ifndef NXVIDEO_MAX_HEADER_SIZE
#define NXVIDEO_MAX_HEADER_SIZE     (32u * 1024 * 1024) /* MP4 moov / moof, AVI hdrl / idx1 held in memory */
#endif
#ifndef NXVIDEO_MAX_EXTRADATA
#define NXVIDEO_MAX_EXTRADATA       (1u * 1024 * 1024)  /* codec setup data (avcC, ...) */
#endif
#define NXVIDEO_MAX_CHANNELS        8
#define NXVIDEO_MAX_SAMPLE_RATE     768000

/* ============ Error codes ============ */
typedef enum {
    NXVIDEO_SUCCESS             = 0,
    NXVIDEO_ERROR_INIT          = -1,
    NXVIDEO_ERROR_INVALID       = -2,   /* bad argument */
    NXVIDEO_ERROR_NO_MEMORY     = -3,
    NXVIDEO_ERROR_NO_DEVICE     = -4,
    NXVIDEO_ERROR_IO            = -5,   /* the reader failed or the file is cut short */
    NXVIDEO_ERROR_FORMAT        = -6,   /* not a known container, or its structure is damaged */
    NXVIDEO_ERROR_DECODE        = -7,   /* damaged compressed data */
    NXVIDEO_ERROR_EOF           = -8,   /* end of stream */
    NXVIDEO_ERROR_UNSUPPORTED   = -9,   /* valid, but no decoder or feature for it */
    NXVIDEO_ERROR_AGAIN         = -10,  /* nothing ready yet: send more input (or receive first) */
    NXVIDEO_ERROR_LIMIT         = -11,  /* the file needs more than an NXVIDEO_MAX_* limit */
    NXVIDEO_ERROR_STATE         = -12,  /* the call is not valid now (for example: nothing is open) */
} nxvideo_error_t;

/* ============ Codecs ============
 * A number here only names a codec. Whether the engine can decode it is
 * answered by nxvideo_codec_find(). */
typedef enum {
    NXVIDEO_CODEC_UNKNOWN       = 0,
    NXVIDEO_CODEC_H264          = 1,
    NXVIDEO_CODEC_H265          = 2,
    NXVIDEO_CODEC_VP8           = 3,
    NXVIDEO_CODEC_VP9           = 4,
    NXVIDEO_CODEC_AV1           = 5,
    NXVIDEO_CODEC_MPEG4         = 6,
    NXVIDEO_CODEC_MPEG2         = 7,
    NXVIDEO_CODEC_MJPEG         = 8,
    NXVIDEO_CODEC_RAWVIDEO      = 9,
    /* audio */
    NXVIDEO_CODEC_PCM           = 64,   /* the exact layout is nxvideo_stream_t.sample_format */
    NXVIDEO_CODEC_AAC           = 65,
    NXVIDEO_CODEC_MP3           = 66,
    NXVIDEO_CODEC_AC3           = 67,
    NXVIDEO_CODEC_OPUS          = 68,
    NXVIDEO_CODEC_VORBIS        = 69,
    NXVIDEO_CODEC_FLAC          = 70,
} nxvideo_codec_t;

typedef enum {
    NXVIDEO_MEDIA_UNKNOWN       = 0,
    NXVIDEO_MEDIA_VIDEO         = 1,
    NXVIDEO_MEDIA_AUDIO         = 2,
} nxvideo_media_type_t;

/* ============ Pixel formats ============
 * Packed formats are named in memory byte order: BGRA32 is the bytes
 * B, G, R, A, which is the XRGB8888 pixel of a NeolyxOS window buffer
 * (uint32_t 0xAARRGGBB on x86). */
typedef enum {
    NXVIDEO_PIXEL_RGB24         = 0,
    NXVIDEO_PIXEL_RGBA32        = 1,
    NXVIDEO_PIXEL_BGR24         = 2,
    NXVIDEO_PIXEL_BGRA32        = 3,
    NXVIDEO_PIXEL_YUV420P       = 4,    /* planar Y, U, V; chroma halved both ways */
    NXVIDEO_PIXEL_NV12          = 5,    /* named only: no decoder produces it */
    NXVIDEO_PIXEL_P010          = 6,    /* named only: no decoder produces it */
    NXVIDEO_PIXEL_YUV422P       = 7,    /* chroma halved horizontally */
    NXVIDEO_PIXEL_YUV444P       = 8,
    NXVIDEO_PIXEL_GRAY8         = 9,
} nxvideo_pixel_format_t;

/* How Y'CbCr turns into RGB */
typedef enum {
    NXVIDEO_MATRIX_UNSPECIFIED  = 0,    /* converters pick BT.709 for height >= 720, else BT.601 */
    NXVIDEO_MATRIX_BT601        = 1,
    NXVIDEO_MATRIX_BT709        = 2,
} nxvideo_matrix_t;

/* PCM sample layouts found in containers */
typedef enum {
    NXVIDEO_SAMPLE_NONE = 0,
    NXVIDEO_SAMPLE_U8, NXVIDEO_SAMPLE_S8,
    NXVIDEO_SAMPLE_S16LE, NXVIDEO_SAMPLE_S16BE,
    NXVIDEO_SAMPLE_S24LE, NXVIDEO_SAMPLE_S24BE,
    NXVIDEO_SAMPLE_S32LE, NXVIDEO_SAMPLE_S32BE,
    NXVIDEO_SAMPLE_F32LE, NXVIDEO_SAMPLE_F32BE,
    NXVIDEO_SAMPLE_F64LE, NXVIDEO_SAMPLE_F64BE,
    NXVIDEO_SAMPLE_ALAW, NXVIDEO_SAMPLE_MULAW,
} nxvideo_sample_format_t;

typedef struct { int32_t num, den; } nxvideo_rational_t;

/* ============ Stream (one track of a file) ============ */
typedef struct nxvideo_stream {
    int32_t                 index;
    nxvideo_media_type_t    type;
    nxvideo_codec_t         codec;
    uint32_t                fourcc;             /* the container's own tag, first character in the low byte */
    char                    codec_name[32];     /* readable name, or the tag itself when the codec is unknown */

    /* video */
    int32_t                 width, height;
    nxvideo_rational_t      frame_rate;         /* average; 0/1 when unknown */
    nxvideo_pixel_format_t  raw_format;         /* RAWVIDEO: what the decoder will output */
    uint32_t                raw_layout;         /* RAWVIDEO: private to the raw decoder */
    int32_t                 bits_per_pixel;

    /* audio */
    int32_t                 sample_rate, channels, bits_per_sample;
    int32_t                 block_align;        /* bytes per PCM frame (all channels) */
    nxvideo_sample_format_t sample_format;

    /* codec setup data from the container (avcC for H.264 in MP4). Owned by
     * whoever owns the stream: the demuxer, or the decoder's private copy. */
    const uint8_t          *extradata;
    size_t                  extradata_size;

    int64_t                 duration_us;
    int64_t                 start_us;           /* presentation time of the first frame */
    uint64_t                sample_count;       /* index entries (PCM: runs of frames) */
    int64_t                 bitrate;            /* bits per second, 0 when unknown */
} nxvideo_stream_t;

/* ============ Packet (one compressed sample) ============
 * The data buffer belongs to the packet and is reused by the next read
 * into the same packet. Sixteen zero bytes follow data[size - 1]. */
typedef struct nxvideo_packet {
    uint8_t    *data;
    size_t      size;
    size_t      capacity;
    int32_t     stream_index;
    int32_t     keyframe;
    int64_t     pts_us;         /* presentation time */
    int64_t     dts_us;         /* decode time */
    int64_t     duration_us;
    int64_t     pos;            /* byte offset in the file */
} nxvideo_packet_t;

void nxvideo_packet_init(nxvideo_packet_t *pkt);
void nxvideo_packet_free(nxvideo_packet_t *pkt);

/* ============ Frame (one decoded picture) ============
 * A frame returned by the engine holds one reference to a counted buffer
 * (buf). Give it back with nxvideo_frame_free(); keep another reference with
 * nxvideo_frame_ref(). The planes are read-only for everyone but the
 * decoder that filled them. A frame with buf == NULL borrows its planes
 * from the caller and is never freed by the engine.
 *
 * width and height are the visible size. Each plane is allocated up to the
 * next multiple of 16 rows and columns, so linesize may be larger than the
 * plane's visible width. */
struct nxvideo_frame_buf;
typedef struct nxvideo_frame_info {
    uint8_t        *data[4];        /* plane pointers (Y, U, V), or one packed plane */
    int32_t         linesize[4];    /* bytes per row per plane */
    int32_t         width;
    int32_t         height;
    nxvideo_pixel_format_t format;
    double          pts;            /* presentation time (seconds) */
    double          duration;       /* seconds */
    uint8_t         keyframe;
    uint8_t         full_range;     /* 1: luma 0..255 (JPEG); 0: 16..235 */
    uint8_t         matrix;         /* nxvideo_matrix_t */
    uint8_t         reserved;
    int64_t         pts_us;
    int64_t         duration_us;
    struct nxvideo_frame_buf *buf;  /* the counted buffer, NULL when borrowed */
} nxvideo_frame_info_t;

/* Decoded audio: interleaved 32-bit float, nominal range -1..1. The
 * samples belong to the decoder and stay valid until the next call on it. */
typedef struct nxvideo_audio_frame {
    const float    *samples;
    int32_t         frames;         /* samples per channel */
    int32_t         channels;
    int32_t         sample_rate;
    int64_t         pts_us;
} nxvideo_audio_frame_t;

/* ============ Frame buffers ============ */

/* A pool hands out counted frame buffers and takes them back when the last
 * reference goes, so a decoder does not allocate for every picture. */
typedef struct nxvideo_frame_pool *nxvideo_frame_pool_t;

/* max_frames: how many buffers may be out at once (1..64). NULL on a bad
 * argument or when out of memory. */
nxvideo_frame_pool_t nxvideo_frame_pool_create(int max_frames);

/* Frames still referenced stay valid; the pool's memory goes when the last
 * of them is freed. */
void nxvideo_frame_pool_destroy(nxvideo_frame_pool_t pool);

/* A buffer for a width x height picture (reference count 1). Its contents
 * are whatever the previous user left. NXVIDEO_ERROR_LIMIT when the size
 * is over the limits or max_frames buffers are out, NXVIDEO_ERROR_NO_MEMORY,
 * NXVIDEO_ERROR_UNSUPPORTED for NV12 / P010. */
nxvideo_error_t nxvideo_frame_pool_get(nxvideo_frame_pool_t pool, nxvideo_pixel_format_t format,
                                       int32_t width, int32_t height, nxvideo_frame_info_t *out);

/* The same without a pool. */
nxvideo_error_t nxvideo_frame_alloc(nxvideo_frame_info_t *out, nxvideo_pixel_format_t format,
                                    int32_t width, int32_t height);

/* dst becomes a second reference to src's buffer. A borrowed frame (buf
 * NULL) cannot be referenced: NXVIDEO_ERROR_INVALID. */
nxvideo_error_t nxvideo_frame_ref(nxvideo_frame_info_t *dst, const nxvideo_frame_info_t *src);

/* Drop this reference and clear *frame. Safe on a cleared or borrowed frame. */
void nxvideo_frame_free(nxvideo_frame_info_t *frame);

#ifdef __cplusplus
}
#endif

#endif /* NXVIDEO_TYPES_H */
