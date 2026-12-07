/*
 * NXVideo - MP4 / QuickTime (ISO base media file) container
 *
 * Reads the box tree of an .mp4 / .mov / .m4a file and turns it into the
 * engine's per-track sample index (nxv_track_t). Nothing is decoded here.
 *
 * What is read:
 *   moov  mvhd, trak (tkhd, edts/elst, mdia: mdhd, hdlr, minf/stbl:
 *         stsd, stts, ctts, stsc, stsz/stz2, stco/co64, stss), mvex/trex
 *   moof  traf (tfhd, tfdt, trun): fragmented files, appended to the index
 *
 * PCM tracks that store one frame per sample (QuickTime sowt/twos/in24/...,
 * ISO ipcm/fpcm) are indexed as runs of up to 64 KiB of whole frames, one
 * entry per run (duration = frames), so the index stays small.
 *
 * The file is hostile input. Every box is bounded by its parent, moov and
 * moof bodies are held in memory only up to NXVIDEO_MAX_HEADER_SIZE, every
 * table count is checked against the bytes of its box before it is used,
 * and every sample offset + size is checked for overflow. The box tree is
 * walked by fixed code (moov > trak > mdia > minf > stbl > stsd > entry >
 * wave), so nesting depth is bounded by construction; nothing recurses on
 * file data.
 *
 * Policy for cut-short files: when the total size is known, the index of a
 * track ends at the first sample that does not lie entirely inside the
 * file. Sample tables that contradict each other are an error.
 *
 * Not supported: compressed movie headers (cmov), sample-description
 * changes within a track (only the first stsd entry is used), edit lists
 * beyond one leading empty edit and the first non-empty edit, encrypted
 * sample entries (encv/enca are kept as unknown codecs).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "../nxv_internal.h"

/* Box types as read big-endian from the file */
#define BOX(a, b, c, d) (((uint32_t)(uint8_t)(a) << 24) | ((uint32_t)(uint8_t)(b) << 16) | \
                         ((uint32_t)(uint8_t)(c) << 8) | (uint32_t)(uint8_t)(d))

#define MP4_MAX_TOP_BOXES   (1u << 24)          /* top-level boxes walked per pass */
#define MP4_PCM_RUN_BYTES   65536u              /* bytes per coalesced PCM index entry */
#define MP4_MAX_TIME        (INT64_MAX / 4)     /* largest tick count or time kept */
#define MP4_MAX_OFFSET_US   10000000000000LL    /* 115 days: largest leading empty edit */

/* tfhd flags */
#define TFHD_BASE_DATA_OFFSET   0x000001u
#define TFHD_STSD_INDEX         0x000002u
#define TFHD_DEFAULT_DURATION   0x000008u
#define TFHD_DEFAULT_SIZE       0x000010u
#define TFHD_DEFAULT_FLAGS      0x000020u
#define TFHD_BASE_IS_MOOF       0x020000u
/* trun flags */
#define TRUN_DATA_OFFSET        0x000001u
#define TRUN_FIRST_FLAGS        0x000004u
#define TRUN_DURATION           0x000100u
#define TRUN_SIZE               0x000200u
#define TRUN_FLAGS              0x000400u
#define TRUN_CTS                0x000800u
/* sample flags */
#define SAMPLE_IS_NON_SYNC      0x00010000u
#define SAMPLE_DEPENDS_YES      0x01000000u

/* ---- in-memory box walking ---- */

typedef struct {
    const uint8_t *p;
    size_t n;
} span_t;

typedef struct {
    uint32_t type;
    span_t body;
} box_t;

/* Next child box of buf[0..len) at *pos. Returns 1 with *b filled, 0 when
 * there is no further box (fewer than 8 bytes left: QuickTime ends some
 * lists with a 4-byte zero), or a negative error when a box header is
 * damaged or claims more than its parent holds. */
static int next_box(const uint8_t *buf, size_t len, size_t *pos, box_t *b) {
    size_t left, hdr = 8;
    uint64_t size;
    if (*pos > len) return NXVIDEO_ERROR_FORMAT;
    left = len - *pos;
    if (left < 8) return 0;
    size = nxv_rb32(buf + *pos);
    b->type = nxv_rb32(buf + *pos + 4);
    if (size == 1) {
        if (left < 16) return NXVIDEO_ERROR_FORMAT;
        size = nxv_rb64(buf + *pos + 8);
        hdr = 16;
    } else if (size == 0) {
        size = left;                    /* to the end of the parent */
    }
    if (size < hdr || size > left) return NXVIDEO_ERROR_FORMAT;
    b->body.p = buf + *pos + hdr;
    b->body.n = (size_t)size - hdr;
    *pos += (size_t)size;
    return 1;
}

/* First direct child of the given type. 1 found, 0 absent, < 0 damaged. */
static int find_child(span_t parent, uint32_t type, span_t *out) {
    size_t pos = 0;
    box_t b;
    int rc;
    while ((rc = next_box(parent.p, parent.n, &pos, &b)) > 0) {
        if (b.type == type) { *out = b.body; return 1; }
    }
    return rc;
}

/* Box type (big-endian) to the stream's fourcc (first character low). */
static uint32_t box_to_fourcc(uint32_t t) {
    return NXV_TAG(t >> 24, t >> 16, t >> 8, t);
}

/* ---- per-track parse state ---- */

typedef struct {
    span_t   s;
    int      present;
} table_t;

typedef struct {
    uint32_t id;
    int64_t  tkhd_w, tkhd_h;
    uint32_t handler;
    uint32_t timescale;
    uint64_t media_duration;
    int      have_edit;          /* a non-empty edit was found */
    int64_t  media_time;         /* its media time (track ticks) */
    uint64_t edit_duration;      /* its duration (movie ticks) */
    uint64_t empty_duration;     /* leading empty edits (movie ticks) */
    table_t  stsd, stts, ctts, stsc, stsz, stz2, stco, co64, stss;
} mp4_trak_t;

/* What the fragment pass needs to know about each kept track */
typedef struct {
    uint32_t id;
    int      audio;
    uint32_t trex_duration, trex_size, trex_flags;
    int64_t  next_dts;           /* decode time after the last indexed sample */
    int      ended;              /* a sample past the end of the file was met */
} mp4_tinfo_t;

typedef struct {
    struct nxvideo_demuxer *d;
    uint64_t    file_size;
    int         size_known;
    uint32_t    movie_ts;
    uint64_t    movie_duration;
    int         have_mvex;
    int         traks_seen;
    mp4_tinfo_t ti[NXVIDEO_MAX_STREAMS];
} mp4_ctx_t;

/* ---- movie and track headers ---- */

static nxvideo_error_t parse_mvhd(mp4_ctx_t *c, span_t b) {
    if (b.n < 4) return NXVIDEO_ERROR_FORMAT;
    if (b.p[0] == 1) {
        if (b.n < 32) return NXVIDEO_ERROR_FORMAT;
        c->movie_ts = nxv_rb32(b.p + 20);
        c->movie_duration = nxv_rb64(b.p + 24);
    } else {
        if (b.n < 20) return NXVIDEO_ERROR_FORMAT;
        c->movie_ts = nxv_rb32(b.p + 12);
        c->movie_duration = nxv_rb32(b.p + 16);
    }
    if (c->movie_ts == 0) return NXVIDEO_ERROR_FORMAT;
    return NXVIDEO_SUCCESS;
}

static nxvideo_error_t parse_tkhd(mp4_trak_t *tr, span_t b) {
    size_t id_off, wh_off;
    if (b.n < 4) return NXVIDEO_ERROR_FORMAT;
    if (b.p[0] == 1) { id_off = 20; wh_off = 88; } else { id_off = 12; wh_off = 76; }
    if (b.n < wh_off + 8) return NXVIDEO_ERROR_FORMAT;
    tr->id = nxv_rb32(b.p + id_off);
    tr->tkhd_w = (int64_t)(nxv_rb32(b.p + wh_off) >> 16);
    tr->tkhd_h = (int64_t)(nxv_rb32(b.p + wh_off + 4) >> 16);
    return NXVIDEO_SUCCESS;
}

/* Edit list: leading empty edits become a start offset, the first
 * non-empty edit's media time becomes the tick shift. Later edits are not
 * followed (see the file header). */
static nxvideo_error_t parse_elst(mp4_trak_t *tr, span_t b) {
    uint32_t count, esz;
    if (b.n < 8) return NXVIDEO_ERROR_FORMAT;
    esz = b.p[0] == 1 ? 20u : 12u;
    count = nxv_rb32(b.p + 4);
    if ((uint64_t)count * esz > b.n - 8) return NXVIDEO_ERROR_FORMAT;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = b.p + 8 + (size_t)i * esz;
        uint64_t dur;
        int64_t mt;
        if (esz == 20) { dur = nxv_rb64(e); mt = (int64_t)nxv_rb64(e + 8); }
        else { dur = nxv_rb32(e); mt = (int32_t)nxv_rb32(e + 4); }
        if (mt == -1) {
            if (dur > (uint64_t)MP4_MAX_TIME - tr->empty_duration) return NXVIDEO_ERROR_FORMAT;
            tr->empty_duration += dur;
            continue;
        }
        if (mt < 0 || mt > MP4_MAX_TIME) return NXVIDEO_ERROR_FORMAT;
        tr->have_edit = 1;
        tr->media_time = mt;
        tr->edit_duration = dur;
        break;
    }
    return NXVIDEO_SUCCESS;
}

static nxvideo_error_t parse_mdhd(mp4_trak_t *tr, span_t b) {
    if (b.n < 4) return NXVIDEO_ERROR_FORMAT;
    if (b.p[0] == 1) {
        if (b.n < 32) return NXVIDEO_ERROR_FORMAT;
        tr->timescale = nxv_rb32(b.p + 20);
        tr->media_duration = nxv_rb64(b.p + 24);
    } else {
        if (b.n < 20) return NXVIDEO_ERROR_FORMAT;
        tr->timescale = nxv_rb32(b.p + 12);
        tr->media_duration = nxv_rb32(b.p + 16);
    }
    if (tr->timescale == 0) return NXVIDEO_ERROR_FORMAT;
    return NXVIDEO_SUCCESS;
}

static nxvideo_error_t parse_stbl(mp4_trak_t *tr, span_t stbl) {
    size_t pos = 0;
    box_t b;
    int rc;
    while ((rc = next_box(stbl.p, stbl.n, &pos, &b)) > 0) {
        table_t *t = NULL;
        switch (b.type) {
        case BOX('s','t','s','d'): t = &tr->stsd; break;
        case BOX('s','t','t','s'): t = &tr->stts; break;
        case BOX('c','t','t','s'): t = &tr->ctts; break;
        case BOX('s','t','s','c'): t = &tr->stsc; break;
        case BOX('s','t','s','z'): t = &tr->stsz; break;
        case BOX('s','t','z','2'): t = &tr->stz2; break;
        case BOX('s','t','c','o'): t = &tr->stco; break;
        case BOX('c','o','6','4'): t = &tr->co64; break;
        case BOX('s','t','s','s'): t = &tr->stss; break;
        default: break;
        }
        if (t && !t->present) { t->s = b.body; t->present = 1; }
    }
    return rc < 0 ? (nxvideo_error_t)rc : NXVIDEO_SUCCESS;
}

static nxvideo_error_t parse_mdia(mp4_trak_t *tr, span_t mdia) {
    size_t pos = 0;
    box_t b;
    int rc, have_mdhd = 0;
    nxvideo_error_t err;
    while ((rc = next_box(mdia.p, mdia.n, &pos, &b)) > 0) {
        if (b.type == BOX('m','d','h','d')) {
            if ((err = parse_mdhd(tr, b.body)) != NXVIDEO_SUCCESS) return err;
            have_mdhd = 1;
        } else if (b.type == BOX('h','d','l','r')) {
            if (b.body.n < 12) return NXVIDEO_ERROR_FORMAT;
            tr->handler = nxv_rb32(b.body.p + 8);
        } else if (b.type == BOX('m','i','n','f')) {
            span_t stbl;
            int f = find_child(b.body, BOX('s','t','b','l'), &stbl);
            if (f < 0) return (nxvideo_error_t)f;
            if (f && (err = parse_stbl(tr, stbl)) != NXVIDEO_SUCCESS) return err;
        }
    }
    if (rc < 0) return (nxvideo_error_t)rc;
    if (!have_mdhd) tr->handler = 0;     /* no time base: the track cannot be used */
    return NXVIDEO_SUCCESS;
}

static nxvideo_error_t parse_trak_boxes(mp4_trak_t *tr, span_t trak) {
    size_t pos = 0;
    box_t b;
    int rc;
    nxvideo_error_t err;
    while ((rc = next_box(trak.p, trak.n, &pos, &b)) > 0) {
        err = NXVIDEO_SUCCESS;
        if (b.type == BOX('t','k','h','d')) {
            err = parse_tkhd(tr, b.body);
        } else if (b.type == BOX('e','d','t','s')) {
            span_t elst;
            int f = find_child(b.body, BOX('e','l','s','t'), &elst);
            if (f < 0) return (nxvideo_error_t)f;
            if (f) err = parse_elst(tr, elst);
        } else if (b.type == BOX('m','d','i','a')) {
            err = parse_mdia(tr, b.body);
        }
        if (err != NXVIDEO_SUCCESS) return err;
    }
    return rc < 0 ? (nxvideo_error_t)rc : NXVIDEO_SUCCESS;
}

/* ---- sample descriptions ---- */

static void set_codec(nxvideo_stream_t *st, nxvideo_codec_t codec, uint32_t tag) {
    st->codec = codec;
    if (codec != NXVIDEO_CODEC_UNKNOWN) nxv_copy_name(st->codec_name, sizeof st->codec_name, nxvideo_codec_name(codec));
    else nxv_tag_name(box_to_fourcc(tag), st->codec_name, sizeof st->codec_name);
}

/* Length field of an MPEG-4 descriptor (1 to 4 bytes of 7 bits). */
static int desc_len(const uint8_t *p, size_t n, size_t *pos, uint32_t *len) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        uint8_t c;
        if (*pos >= n) return -1;
        c = p[(*pos)++];
        v = (v << 7) | (c & 0x7F);
        if (!(c & 0x80)) { *len = v; return 0; }
    }
    return -1;
}

/* esds: object type and DecoderSpecificInfo. *oti is 0 when absent.
 * dsi->n is 0 when there is no DecoderSpecificInfo. */
static nxvideo_error_t parse_esds(span_t b, uint8_t *oti, span_t *dsi) {
    const uint8_t *p = b.p;
    size_t n = b.n, pos = 4;
    uint32_t len;
    uint8_t flags;
    *oti = 0;
    dsi->p = NULL;
    dsi->n = 0;
    if (n < 4) return NXVIDEO_ERROR_FORMAT;
    /* ES_Descriptor */
    if (pos >= n || p[pos++] != 0x03) return NXVIDEO_ERROR_FORMAT;
    if (desc_len(p, n, &pos, &len) < 0 || len > n - pos) return NXVIDEO_ERROR_FORMAT;
    n = pos + len;                      /* everything below lies inside it */
    if (n - pos < 3) return NXVIDEO_ERROR_FORMAT;
    pos += 2;                           /* ES_ID */
    flags = p[pos++];
    if (flags & 0x80) pos += 2;         /* dependsOn_ES_ID */
    if (flags & 0x40) {                 /* URL */
        if (pos >= n) return NXVIDEO_ERROR_FORMAT;
        pos += 1u + p[pos];
    }
    if (flags & 0x20) pos += 2;         /* OCR_ES_ID */
    if (pos > n) return NXVIDEO_ERROR_FORMAT;
    /* sub-descriptors: find DecoderConfigDescriptor */
    while (pos < n) {
        uint8_t tag = p[pos++];
        size_t end;
        if (desc_len(p, n, &pos, &len) < 0 || len > n - pos) return NXVIDEO_ERROR_FORMAT;
        end = pos + len;
        if (tag == 0x04) {
            if (len < 13) return NXVIDEO_ERROR_FORMAT;
            *oti = p[pos];
            pos += 13;
            while (pos < end) {
                uint8_t t2 = p[pos++];
                uint32_t l2;
                if (desc_len(p, end, &pos, &l2) < 0 || l2 > end - pos) return NXVIDEO_ERROR_FORMAT;
                if (t2 == 0x05) { dsi->p = p + pos; dsi->n = l2; break; }
                pos += l2;
            }
            return NXVIDEO_SUCCESS;
        }
        pos = end;
    }
    return NXVIDEO_SUCCESS;
}

/* Look for a child box among an entry's children and, for QuickTime
 * audio, inside its 'wave' child. 1 found, 0 absent, < 0 damaged. */
static int find_entry_child(span_t kids, uint32_t type, int look_in_wave, span_t *out) {
    int f = find_child(kids, type, out);
    if (f != 0 || !look_in_wave) return f;
    span_t wave;
    f = find_child(kids, BOX('w','a','v','e'), &wave);
    if (f <= 0) return f;
    return find_child(wave, type, out);
}

static nxvideo_error_t parse_visual_entry(nxv_track_t *t, const mp4_trak_t *tr, uint32_t fmt, span_t e) {
    nxvideo_stream_t *st = &t->st;
    span_t kids, cfg;
    int64_t w, h;
    uint32_t depth;
    int f;
    nxvideo_error_t err;
    if (e.n < 78) return NXVIDEO_ERROR_FORMAT;
    w = nxv_rb16(e.p + 24);
    h = nxv_rb16(e.p + 26);
    depth = nxv_rb16(e.p + 74);
    if (w == 0 || h == 0) { w = tr->tkhd_w; h = tr->tkhd_h; }
    err = nxv_check_dimensions(w, h);
    if (err == NXVIDEO_ERROR_INVALID) return NXVIDEO_ERROR_FORMAT;
    if (err != NXVIDEO_SUCCESS) return err;
    st->width = (int32_t)w;
    st->height = (int32_t)h;
    st->bits_per_pixel = (int32_t)depth;
    kids.p = e.p + 78;
    kids.n = e.n - 78;

    switch (fmt) {
    case BOX('a','v','c','1'): case BOX('a','v','c','3'):
        set_codec(st, NXVIDEO_CODEC_H264, fmt);
        f = find_child(kids, BOX('a','v','c','C'), &cfg);
        if (f < 0) return (nxvideo_error_t)f;
        if (f) {
            if (cfg.n < 7 || cfg.p[0] != 1) return NXVIDEO_ERROR_FORMAT;
            return nxv_track_set_extradata(t, cfg.p, cfg.n);
        }
        if (fmt == BOX('a','v','c','1')) return NXVIDEO_ERROR_FORMAT;  /* avc1 requires avcC */
        return NXVIDEO_SUCCESS;
    case BOX('h','v','c','1'): case BOX('h','e','v','1'):
        set_codec(st, NXVIDEO_CODEC_H265, fmt);
        f = find_child(kids, BOX('h','v','c','C'), &cfg);
        if (f < 0) return (nxvideo_error_t)f;
        return f ? nxv_track_set_extradata(t, cfg.p, cfg.n) : NXVIDEO_SUCCESS;
    case BOX('m','p','4','v'): {
        uint8_t oti;
        span_t dsi;
        f = find_child(kids, BOX('e','s','d','s'), &cfg);
        if (f < 0) return (nxvideo_error_t)f;
        if (!f) { set_codec(st, NXVIDEO_CODEC_MPEG4, fmt); return NXVIDEO_SUCCESS; }
        if ((err = parse_esds(cfg, &oti, &dsi)) != NXVIDEO_SUCCESS) return err;
        if (oti == 0x20) set_codec(st, NXVIDEO_CODEC_MPEG4, fmt);
        else if ((oti >= 0x60 && oti <= 0x65) || oti == 0x6A) set_codec(st, NXVIDEO_CODEC_MPEG2, fmt);
        else if (oti == 0x6C) set_codec(st, NXVIDEO_CODEC_MJPEG, fmt);
        else set_codec(st, NXVIDEO_CODEC_UNKNOWN, fmt);
        return nxv_track_set_extradata(t, dsi.p, dsi.n);
    }
    case BOX('j','p','e','g'): case BOX('m','j','p','a'): case BOX('m','j','p','b'):
        set_codec(st, NXVIDEO_CODEC_MJPEG, fmt);
        return NXVIDEO_SUCCESS;
    case BOX('r','a','w',' '):
        if (depth == 24) {
            set_codec(st, NXVIDEO_CODEC_RAWVIDEO, fmt);
            st->raw_layout = NXV_RAW_RGB24;
            st->raw_format = NXVIDEO_PIXEL_RGB24;
        } else if (depth == 32) {
            set_codec(st, NXVIDEO_CODEC_RAWVIDEO, fmt);
            st->raw_layout = NXV_RAW_ARGB;
            st->raw_format = NXVIDEO_PIXEL_BGRA32;
        } else {
            set_codec(st, NXVIDEO_CODEC_UNKNOWN, fmt);  /* palette / 16-bit: no decoder */
        }
        return NXVIDEO_SUCCESS;
    case BOX('2','v','u','y'):
        set_codec(st, NXVIDEO_CODEC_RAWVIDEO, fmt);
        st->raw_layout = NXV_RAW_UYVY;
        st->raw_format = NXVIDEO_PIXEL_YUV422P;
        st->bits_per_pixel = 16;
        return NXVIDEO_SUCCESS;
    case BOX('y','u','v','2'): case BOX('y','u','v','s'):
        set_codec(st, NXVIDEO_CODEC_RAWVIDEO, fmt);
        st->raw_layout = NXV_RAW_YUY2;
        st->raw_format = NXVIDEO_PIXEL_YUV422P;
        st->bits_per_pixel = 16;
        return NXVIDEO_SUCCESS;
    case BOX('v','p','0','8'): set_codec(st, NXVIDEO_CODEC_VP8, fmt); return NXVIDEO_SUCCESS;
    case BOX('v','p','0','9'): set_codec(st, NXVIDEO_CODEC_VP9, fmt); return NXVIDEO_SUCCESS;
    case BOX('a','v','0','1'): set_codec(st, NXVIDEO_CODEC_AV1, fmt); return NXVIDEO_SUCCESS;
    default:
        set_codec(st, NXVIDEO_CODEC_UNKNOWN, fmt);
        return NXVIDEO_SUCCESS;
    }
}

/* An IEEE-754 double from its big-endian bytes, as a whole number of
 * hertz in 1..NXVIDEO_MAX_SAMPLE_RATE, or 0 when it is not one. Decoded by
 * hand so no floating point is involved. */
static int32_t rate_from_f64(const uint8_t *p) {
    uint64_t bits = nxv_rb64(p), mant;
    int exp = (int)((bits >> 52) & 0x7FF) - 1023;
    if (bits >> 63) return 0;
    if (exp < 0 || exp > 20) return 0;          /* < 1 Hz, > 2 MHz, NaN, inf */
    mant = (bits & ((1ull << 52) - 1)) | (1ull << 52);
    mant >>= (52 - exp);
    if (mant > NXVIDEO_MAX_SAMPLE_RATE) return 0;
    return (int32_t)mant;
}

static nxvideo_error_t set_pcm(nxvideo_stream_t *st, uint32_t fmt, nxvideo_sample_format_t sf, int bits) {
    set_codec(st, NXVIDEO_CODEC_PCM, fmt);
    st->sample_format = sf;
    st->bits_per_sample = bits;
    st->block_align = st->channels * (bits / 8);
    return NXVIDEO_SUCCESS;
}

static nxvideo_error_t parse_audio_entry(nxv_track_t *t, const mp4_trak_t *tr, uint32_t fmt, span_t e) {
    nxvideo_stream_t *st = &t->st;
    uint32_t version, bits, channels, rate, child_off;
    uint32_t v1_bytes_per_sample = 0, lpcm_flags = 0;
    span_t kids, cfg;
    int f, little = -1;     /* -1: the format's own byte order */
    nxvideo_error_t err;

    if (e.n < 28) return NXVIDEO_ERROR_FORMAT;
    version = nxv_rb16(e.p + 8);
    channels = nxv_rb16(e.p + 16);
    bits = nxv_rb16(e.p + 18);
    rate = nxv_rb32(e.p + 24) >> 16;
    if (version == 1) {
        if (e.n < 44) return NXVIDEO_ERROR_FORMAT;
        v1_bytes_per_sample = nxv_rb32(e.p + 40);
        child_off = 44;
    } else if (version == 2) {
        if (e.n < 64) return NXVIDEO_ERROR_FORMAT;
        rate = (uint32_t)rate_from_f64(e.p + 32);
        if (rate == 0) return NXVIDEO_ERROR_FORMAT;
        channels = nxv_rb32(e.p + 40);
        bits = nxv_rb32(e.p + 48);
        lpcm_flags = nxv_rb32(e.p + 52);
        child_off = 64;
    } else if (version == 0) {
        child_off = 28;
    } else {
        return NXVIDEO_ERROR_UNSUPPORTED;
    }
    /* A 16.16 rate cannot hold 65536 Hz or more; such files put the rate
     * in the media time scale. */
    if (rate == 0 && tr->timescale <= NXVIDEO_MAX_SAMPLE_RATE) rate = tr->timescale;
    if (rate > NXVIDEO_MAX_SAMPLE_RATE) return NXVIDEO_ERROR_LIMIT;
    if (channels > NXVIDEO_MAX_CHANNELS) return NXVIDEO_ERROR_LIMIT;
    if (bits > 64) return NXVIDEO_ERROR_FORMAT;
    st->sample_rate = (int32_t)rate;
    st->channels = (int32_t)channels;
    kids.p = e.p + child_off;
    kids.n = e.n - child_off;

    /* QuickTime byte order override */
    f = find_entry_child(kids, BOX('e','n','d','a'), 1, &cfg);
    if (f < 0) return (nxvideo_error_t)f;
    if (f && cfg.n >= 2) little = nxv_rb16(cfg.p) ? 1 : 0;

    switch (fmt) {
    case BOX('l','p','c','m'):
    case BOX('s','o','w','t'): case BOX('t','w','o','s'): case BOX('r','a','w',' '):
    case BOX('i','n','2','4'): case BOX('i','n','3','2'):
    case BOX('f','l','3','2'): case BOX('f','l','6','4'):
    case BOX('a','l','a','w'): case BOX('u','l','a','w'):
    case BOX('i','p','c','m'): case BOX('f','p','c','m'): {
        nxvideo_sample_format_t sf = NXVIDEO_SAMPLE_NONE;
        if (channels == 0 || rate == 0) return NXVIDEO_ERROR_FORMAT;
        if (fmt == BOX('i','p','c','m') || fmt == BOX('f','p','c','m')) {
            /* ISO/IEC 23003-5: pcmC gives the byte order and sample size */
            f = find_child(kids, BOX('p','c','m','C'), &cfg);
            if (f < 0) return (nxvideo_error_t)f;
            if (!f || cfg.n < 6) return NXVIDEO_ERROR_FORMAT;
            little = (cfg.p[4] & 1u) ? 1 : 0;
            bits = cfg.p[5];
        }
        if (version == 1 && v1_bytes_per_sample >= 1 && v1_bytes_per_sample <= 8 &&
            (fmt == BOX('t','w','o','s') || fmt == BOX('s','o','w','t')))
            bits = v1_bytes_per_sample * 8;
        switch (fmt) {
        case BOX('l','p','c','m'):
            if (version != 2) return NXVIDEO_ERROR_UNSUPPORTED;
            little = (lpcm_flags & 2u) ? 0 : 1;
            if (lpcm_flags & 1u) {
                if (bits == 32) sf = little ? NXVIDEO_SAMPLE_F32LE : NXVIDEO_SAMPLE_F32BE;
                else if (bits == 64) sf = little ? NXVIDEO_SAMPLE_F64LE : NXVIDEO_SAMPLE_F64BE;
            } else if (bits == 8) {
                sf = (lpcm_flags & 4u) ? NXVIDEO_SAMPLE_S8 : NXVIDEO_SAMPLE_U8;
            } else if (bits == 16) sf = little ? NXVIDEO_SAMPLE_S16LE : NXVIDEO_SAMPLE_S16BE;
            else if (bits == 24) sf = little ? NXVIDEO_SAMPLE_S24LE : NXVIDEO_SAMPLE_S24BE;
            else if (bits == 32) sf = little ? NXVIDEO_SAMPLE_S32LE : NXVIDEO_SAMPLE_S32BE;
            break;
        case BOX('s','o','w','t'): case BOX('t','w','o','s'): {
            int le = fmt == BOX('s','o','w','t');
            if (bits == 8) sf = NXVIDEO_SAMPLE_S8;
            else if (bits == 16) sf = le ? NXVIDEO_SAMPLE_S16LE : NXVIDEO_SAMPLE_S16BE;
            else if (bits == 24) sf = le ? NXVIDEO_SAMPLE_S24LE : NXVIDEO_SAMPLE_S24BE;
            else if (bits == 32) sf = le ? NXVIDEO_SAMPLE_S32LE : NXVIDEO_SAMPLE_S32BE;
            break;
        }
        case BOX('r','a','w',' '):
            bits = 8;
            sf = NXVIDEO_SAMPLE_U8;
            break;
        case BOX('i','n','2','4'):
            bits = 24;
            sf = little == 1 ? NXVIDEO_SAMPLE_S24LE : NXVIDEO_SAMPLE_S24BE;
            break;
        case BOX('i','n','3','2'):
            bits = 32;
            sf = little == 1 ? NXVIDEO_SAMPLE_S32LE : NXVIDEO_SAMPLE_S32BE;
            break;
        case BOX('f','l','3','2'):
            bits = 32;
            sf = little == 1 ? NXVIDEO_SAMPLE_F32LE : NXVIDEO_SAMPLE_F32BE;
            break;
        case BOX('f','l','6','4'):
            bits = 64;
            sf = little == 1 ? NXVIDEO_SAMPLE_F64LE : NXVIDEO_SAMPLE_F64BE;
            break;
        case BOX('i','p','c','m'):
            if (bits == 16) sf = little ? NXVIDEO_SAMPLE_S16LE : NXVIDEO_SAMPLE_S16BE;
            else if (bits == 24) sf = little ? NXVIDEO_SAMPLE_S24LE : NXVIDEO_SAMPLE_S24BE;
            else if (bits == 32) sf = little ? NXVIDEO_SAMPLE_S32LE : NXVIDEO_SAMPLE_S32BE;
            break;
        case BOX('f','p','c','m'):
            if (bits == 32) sf = little ? NXVIDEO_SAMPLE_F32LE : NXVIDEO_SAMPLE_F32BE;
            else if (bits == 64) sf = little ? NXVIDEO_SAMPLE_F64LE : NXVIDEO_SAMPLE_F64BE;
            break;
        case BOX('a','l','a','w'): bits = 8; sf = NXVIDEO_SAMPLE_ALAW; break;
        case BOX('u','l','a','w'): bits = 8; sf = NXVIDEO_SAMPLE_MULAW; break;
        default: break;
        }
        if (sf == NXVIDEO_SAMPLE_NONE) {
            set_codec(st, NXVIDEO_CODEC_UNKNOWN, fmt);
            st->bits_per_sample = (int32_t)bits;
            return NXVIDEO_SUCCESS;
        }
        return set_pcm(st, fmt, sf, (int)bits);
    }
    case BOX('m','p','4','a'): {
        uint8_t oti;
        span_t dsi;
        f = find_entry_child(kids, BOX('e','s','d','s'), 1, &cfg);
        if (f < 0) return (nxvideo_error_t)f;
        if (!f) { set_codec(st, NXVIDEO_CODEC_UNKNOWN, fmt); return NXVIDEO_SUCCESS; }
        if ((err = parse_esds(cfg, &oti, &dsi)) != NXVIDEO_SUCCESS) return err;
        if (oti == 0x40 || (oti >= 0x66 && oti <= 0x68)) set_codec(st, NXVIDEO_CODEC_AAC, fmt);
        else if (oti == 0x69 || oti == 0x6B) set_codec(st, NXVIDEO_CODEC_MP3, fmt);
        else if (oti == 0xA5) set_codec(st, NXVIDEO_CODEC_AC3, fmt);
        else if (oti == 0xDD) set_codec(st, NXVIDEO_CODEC_VORBIS, fmt);
        else set_codec(st, NXVIDEO_CODEC_UNKNOWN, fmt);
        return nxv_track_set_extradata(t, dsi.p, dsi.n);
    }
    case BOX('.','m','p','3'):
        set_codec(st, NXVIDEO_CODEC_MP3, fmt);
        return NXVIDEO_SUCCESS;
    case BOX('O','p','u','s'):
        /* extradata: the dOps body as stored (big-endian, not OpusHead) */
        set_codec(st, NXVIDEO_CODEC_OPUS, fmt);
        f = find_child(kids, BOX('d','O','p','s'), &cfg);
        if (f < 0) return (nxvideo_error_t)f;
        return f ? nxv_track_set_extradata(t, cfg.p, cfg.n) : NXVIDEO_SUCCESS;
    case BOX('f','L','a','C'):
        /* extradata: the FLAC metadata blocks that follow dfLa's version */
        set_codec(st, NXVIDEO_CODEC_FLAC, fmt);
        f = find_child(kids, BOX('d','f','L','a'), &cfg);
        if (f < 0) return (nxvideo_error_t)f;
        if (!f) return NXVIDEO_SUCCESS;
        if (cfg.n < 4) return NXVIDEO_ERROR_FORMAT;
        return nxv_track_set_extradata(t, cfg.p + 4, cfg.n - 4);
    case BOX('a','c','-','3'):
        set_codec(st, NXVIDEO_CODEC_AC3, fmt);
        f = find_child(kids, BOX('d','a','c','3'), &cfg);
        if (f < 0) return (nxvideo_error_t)f;
        return f ? nxv_track_set_extradata(t, cfg.p, cfg.n) : NXVIDEO_SUCCESS;
    default:
        set_codec(st, NXVIDEO_CODEC_UNKNOWN, fmt);
        st->bits_per_sample = (int32_t)bits;
        return NXVIDEO_SUCCESS;
    }
}

/* stsd: the first sample entry describes the track. */
static nxvideo_error_t parse_stsd(nxv_track_t *t, const mp4_trak_t *tr, int audio) {
    span_t s = tr->stsd.s, list;
    size_t pos = 0;
    box_t entry;
    int rc;
    if (!tr->stsd.present || s.n < 8) return NXVIDEO_ERROR_FORMAT;
    if (nxv_rb32(s.p + 4) == 0) return NXVIDEO_ERROR_FORMAT;
    list.p = s.p + 8;
    list.n = s.n - 8;
    rc = next_box(list.p, list.n, &pos, &entry);
    if (rc < 0) return (nxvideo_error_t)rc;
    if (rc == 0) return NXVIDEO_ERROR_FORMAT;
    t->st.fourcc = box_to_fourcc(entry.type);
    if (audio) return parse_audio_entry(t, tr, entry.type, entry.body);
    return parse_visual_entry(t, tr, entry.type, entry.body);
}

/* ---- sample tables ---- */

/* A table of fixed-size entries after the 8 bytes version/flags + count.
 * The count must fit in the box. */
static nxvideo_error_t table_entries(const table_t *t, size_t esz, uint32_t *count, const uint8_t **ent) {
    *count = 0;
    *ent = NULL;
    if (!t->present) return NXVIDEO_SUCCESS;
    if (t->s.n < 8) return NXVIDEO_ERROR_FORMAT;
    *count = nxv_rb32(t->s.p + 4);
    if ((uint64_t)*count * esz > t->s.n - 8) return NXVIDEO_ERROR_FORMAT;
    *ent = t->s.p + 8;
    return NXVIDEO_SUCCESS;
}

/* Walks a (count, value) run table one sample at a time. When the table
 * runs out the last value repeats (stts) or the default is used (ctts). */
typedef struct {
    const uint8_t *ent;
    uint32_t n, i;
    uint32_t left;
    uint32_t value;
} run_t;

static void run_init(run_t *r, const uint8_t *ent, uint32_t n, uint32_t dflt) {
    r->ent = ent;
    r->n = n;
    r->i = 0;
    r->left = 0;
    r->value = dflt;
}

/* Load the next run with a non-zero count. 0 when the table is used up. */
static int run_refill(run_t *r) {
    while (r->left == 0) {
        if (r->i >= r->n) return 0;
        r->left = nxv_rb32(r->ent + (size_t)r->i * 8);
        r->value = nxv_rb32(r->ent + (size_t)r->i * 8 + 4);
        r->i++;
    }
    return 1;
}

static uint32_t run_next(run_t *r) {
    if (r->left == 0 && !run_refill(r)) return r->value;
    r->left--;
    return r->value;
}

/* Sum of the next k values, without walking them one by one. */
static uint64_t run_take(run_t *r, uint64_t k) {
    uint64_t sum = 0;
    while (k) {
        uint64_t take, add;
        if (r->left == 0 && !run_refill(r)) {
            add = k * r->value;     /* k < 2^32 here, value < 2^32 */
            return sum + add < sum ? UINT64_MAX : sum + add;
        }
        take = k < r->left ? k : r->left;
        add = take * r->value;
        if (sum + add < sum) return UINT64_MAX;
        sum += add;
        r->left -= (uint32_t)take;
        k -= take;
    }
    return sum;
}

/* Everything build_index needs about the size table */
typedef struct {
    uint32_t constant;      /* stsz sample_size, 0: per-sample table */
    uint32_t count;
    const uint8_t *ent;
    uint32_t field_bits;    /* 32 for stsz, 4/8/16 for stz2 */
} sizes_t;

static nxvideo_error_t sizes_init(const mp4_trak_t *tr, sizes_t *z) {
    memset(z, 0, sizeof *z);
    if (tr->stsz.present) {
        span_t s = tr->stsz.s;
        if (s.n < 12) return NXVIDEO_ERROR_FORMAT;
        z->constant = nxv_rb32(s.p + 4);
        z->count = nxv_rb32(s.p + 8);
        z->field_bits = 32;
        if (z->constant == 0 && (uint64_t)z->count * 4 > s.n - 12) return NXVIDEO_ERROR_FORMAT;
        z->ent = s.p + 12;
    } else if (tr->stz2.present) {
        span_t s = tr->stz2.s;
        if (s.n < 12) return NXVIDEO_ERROR_FORMAT;
        z->field_bits = s.p[7];
        z->count = nxv_rb32(s.p + 8);
        if (z->field_bits != 4 && z->field_bits != 8 && z->field_bits != 16) return NXVIDEO_ERROR_FORMAT;
        if (((uint64_t)z->count * z->field_bits + 7) / 8 > s.n - 12) return NXVIDEO_ERROR_FORMAT;
        z->ent = s.p + 12;
    }
    return NXVIDEO_SUCCESS;
}

static uint32_t size_at(const sizes_t *z, uint32_t i) {
    if (z->constant) return z->constant;
    switch (z->field_bits) {
    case 4:  return (i & 1) ? (z->ent[i / 2] & 0x0F) : (z->ent[i / 2] >> 4);
    case 8:  return z->ent[i];
    case 16: return nxv_rb16(z->ent + (size_t)i * 2);
    default: return nxv_rb32(z->ent + (size_t)i * 4);
    }
}

/* Adds one sample unless it ends past the end of the file. *ended is set
 * (and nothing added) in that case. */
static nxvideo_error_t add_sample(const mp4_ctx_t *c, nxv_track_t *t, const nxv_sample_t *s, int *ended) {
    if (s->size > NXVIDEO_MAX_PACKET_SIZE) return NXVIDEO_ERROR_LIMIT;
    if (s->offset > UINT64_MAX - s->size) return NXVIDEO_ERROR_FORMAT;
    if (c->size_known && s->offset + s->size > c->file_size) { *ended = 1; return NXVIDEO_SUCCESS; }
    return nxv_track_add(t, s);
}

/* Builds the index from the moov sample tables (non-fragmented part). */
static nxvideo_error_t build_index(mp4_ctx_t *c, nxv_track_t *t, mp4_tinfo_t *ti, const mp4_trak_t *tr) {
    sizes_t z;
    uint32_t n_stts, n_ctts, n_stsc, n_chunks, n_stss, si = 0, e = 0, sync_i = 0;
    const uint8_t *stts, *ctts, *stsc, *chunks, *stss;
    int co64 = tr->co64.present && !tr->stco.present;
    int all_key, coalesce = 0, ended = 0;
    run_t dur, off;
    int64_t dts = 0;
    nxvideo_error_t err;
    uint32_t unit = 0;

    if ((err = sizes_init(tr, &z)) != NXVIDEO_SUCCESS) return err;
    if ((err = table_entries(&tr->stts, 8, &n_stts, &stts)) != NXVIDEO_SUCCESS) return err;
    if ((err = table_entries(&tr->ctts, 8, &n_ctts, &ctts)) != NXVIDEO_SUCCESS) return err;
    if ((err = table_entries(&tr->stsc, 12, &n_stsc, &stsc)) != NXVIDEO_SUCCESS) return err;
    if ((err = table_entries(&tr->stss, 4, &n_stss, &stss)) != NXVIDEO_SUCCESS) return err;
    if (co64) err = table_entries(&tr->co64, 8, &n_chunks, &chunks);
    else err = table_entries(&tr->stco, 4, &n_chunks, &chunks);
    if (err != NXVIDEO_SUCCESS) return err;

    if (z.count == 0) return NXVIDEO_SUCCESS;       /* fragmented, or an empty track */
    if (n_chunks == 0 || n_stsc == 0) return NXVIDEO_ERROR_FORMAT;

    /* PCM with one frame per sample: index runs of frames instead. The
     * old QuickTime form says sample size 1 and means one frame. */
    if (t->st.codec == NXVIDEO_CODEC_PCM && z.constant && t->st.block_align > 0 && n_ctts == 0 &&
        (z.constant == (uint32_t)t->st.block_align || z.constant == 1)) {
        coalesce = 1;
        unit = (uint32_t)t->st.block_align;
    } else if (z.count > NXVIDEO_MAX_INDEX_ENTRIES) {
        return NXVIDEO_ERROR_LIMIT;
    } else if (!z.constant) {
        /* The size table proves the file holds this many entries. */
        t->samples = (nxv_sample_t *)malloc((size_t)z.count * sizeof *t->samples);
        if (!t->samples) return NXVIDEO_ERROR_NO_MEMORY;
        t->cap = z.count;
    }

    all_key = !tr->stss.present || n_stss == 0;
    run_init(&dur, stts, n_stts, 0);
    run_init(&off, ctts, n_ctts, 0);

    for (uint32_t ch = 0; ch < n_chunks && si < z.count && !ended; ch++) {
        uint64_t pos = co64 ? nxv_rb64(chunks + (size_t)ch * 8) : nxv_rb32(chunks + (size_t)ch * 4);
        uint32_t spc, left;
        /* stsc first_chunk numbers are 1-based and must increase */
        while (e + 1 < n_stsc && nxv_rb32(stsc + (size_t)(e + 1) * 12) <= ch + 1) {
            if (nxv_rb32(stsc + (size_t)(e + 1) * 12) <= nxv_rb32(stsc + (size_t)e * 12))
                return NXVIDEO_ERROR_FORMAT;
            e++;
        }
        spc = nxv_rb32(stsc + (size_t)e * 12 + 4);
        left = z.count - si;
        if (spc > left) spc = left;

        if (coalesce) {
            uint32_t per = MP4_PCM_RUN_BYTES / unit;
            if (per == 0) per = 1;
            while (spc && !ended) {
                uint32_t f = spc < per ? spc : per;
                uint64_t d = run_take(&dur, f);
                nxv_sample_t s;
                if (d > UINT32_MAX || dts > MP4_MAX_TIME) return NXVIDEO_ERROR_FORMAT;
                s.offset = pos;
                s.size = f * unit;              /* f * unit <= max(64 KiB, unit) */
                s.dts = dts;
                s.cts = 0;
                s.duration = (uint32_t)d;
                s.flags = NXV_SAMPLE_KEY;
                if ((err = add_sample(c, t, &s, &ended)) != NXVIDEO_SUCCESS) return err;
                pos += s.size;
                dts += (int64_t)d;
                si += f;
                spc -= f;
            }
            continue;
        }

        for (; spc && !ended; spc--, si++) {
            nxv_sample_t s;
            uint32_t no = si + 1;   /* stss numbers are 1-based */
            s.offset = pos;
            s.size = size_at(&z, si);
            s.dts = dts;
            s.cts = (int32_t)run_next(&off);
            s.duration = run_next(&dur);
            s.flags = 0;
            if (all_key) s.flags = NXV_SAMPLE_KEY;
            else {
                while (sync_i < n_stss && nxv_rb32(stss + (size_t)sync_i * 4) < no) sync_i++;
                if (sync_i < n_stss && nxv_rb32(stss + (size_t)sync_i * 4) == no) s.flags = NXV_SAMPLE_KEY;
            }
            if (dts > MP4_MAX_TIME) return NXVIDEO_ERROR_FORMAT;
            if ((err = add_sample(c, t, &s, &ended)) != NXVIDEO_SUCCESS) return err;
            pos += s.size;              /* add_sample checked the overflow */
            dts += s.duration;
        }
    }
    /* Every sample of stsz must have a place in a chunk. */
    if (!ended && si < z.count) return NXVIDEO_ERROR_FORMAT;
    ti->next_dts = dts;
    ti->ended = ended;
    return NXVIDEO_SUCCESS;
}

/* ---- tracks ---- */

static nxvideo_error_t add_track(mp4_ctx_t *c, span_t trak) {
    struct nxvideo_demuxer *d = c->d;
    mp4_trak_t tr;
    nxv_track_t *t;
    mp4_tinfo_t *ti;
    int audio;
    nxvideo_error_t err;

    memset(&tr, 0, sizeof tr);
    c->traks_seen++;
    if ((err = parse_trak_boxes(&tr, trak)) != NXVIDEO_SUCCESS) return err;
    if (tr.handler == BOX('v','i','d','e')) audio = 0;
    else if (tr.handler == BOX('s','o','u','n')) audio = 1;
    else return NXVIDEO_SUCCESS;                /* text, hints, metadata: not played */
    if (d->ntracks >= NXVIDEO_MAX_STREAMS) return NXVIDEO_SUCCESS;     /* further tracks ignored */

    /* Claim the slot first so the caller frees whatever this adds. */
    t = &d->tracks[d->ntracks];
    ti = &c->ti[d->ntracks];
    memset(t, 0, sizeof *t);
    memset(ti, 0, sizeof *ti);
    t->st.index = d->ntracks;
    d->ntracks++;

    t->st.type = audio ? NXVIDEO_MEDIA_AUDIO : NXVIDEO_MEDIA_VIDEO;
    t->ts_num = 1;
    t->ts_den = tr.timescale;
    ti->id = tr.id;
    ti->audio = audio;

    if (tr.have_edit) t->tick_shift = tr.media_time;
    if (tr.empty_duration) {
        uint64_t us = nxv_muldiv(tr.empty_duration, 1000000u, c->movie_ts ? c->movie_ts : 1u);
        if (!c->movie_ts || us > (uint64_t)MP4_MAX_OFFSET_US) return NXVIDEO_ERROR_FORMAT;
        t->offset_us = (int64_t)us;
    }

    if ((err = parse_stsd(t, &tr, audio)) != NXVIDEO_SUCCESS) return err;
    if ((err = build_index(c, t, ti, &tr)) != NXVIDEO_SUCCESS) return err;

    /* Duration: the first edit when it gives one, else the media header,
     * else (fragmented files) the samples; finished in finish_tracks. */
    if (tr.have_edit && tr.edit_duration && c->movie_ts)
        t->st.duration_us = (int64_t)nxv_muldiv(tr.edit_duration, 1000000u, c->movie_ts);
    else if (tr.media_duration) {
        uint64_t ticks = tr.media_duration;
        uint64_t shift = (uint64_t)t->tick_shift;
        ticks = ticks > shift ? ticks - shift : 0;
        t->st.duration_us = (int64_t)nxv_muldiv(ticks, 1000000u, tr.timescale);
    }
    if (t->st.duration_us > MP4_MAX_TIME) t->st.duration_us = MP4_MAX_TIME;
    return NXVIDEO_SUCCESS;
}

static nxvideo_error_t parse_mvex(mp4_ctx_t *c, span_t mvex) {
    size_t pos = 0;
    box_t b;
    int rc;
    c->have_mvex = 1;
    while ((rc = next_box(mvex.p, mvex.n, &pos, &b)) > 0) {
        uint32_t id;
        if (b.type != BOX('t','r','e','x')) continue;
        if (b.body.n < 24) return NXVIDEO_ERROR_FORMAT;
        id = nxv_rb32(b.body.p + 4);
        for (int i = 0; i < c->d->ntracks; i++) {
            if (c->ti[i].id != id) continue;
            c->ti[i].trex_duration = nxv_rb32(b.body.p + 12);
            c->ti[i].trex_size = nxv_rb32(b.body.p + 16);
            c->ti[i].trex_flags = nxv_rb32(b.body.p + 20);
        }
    }
    return rc < 0 ? (nxvideo_error_t)rc : NXVIDEO_SUCCESS;
}

static nxvideo_error_t parse_moov(mp4_ctx_t *c, span_t moov) {
    size_t pos = 0;
    box_t b;
    int rc;
    span_t mvex = { NULL, 0 };
    int have_mvex = 0;
    nxvideo_error_t err;
    /* mvhd first: edit lists need the movie time scale. */
    rc = find_child(moov, BOX('m','v','h','d'), &b.body);
    if (rc < 0) return (nxvideo_error_t)rc;
    if (rc && (err = parse_mvhd(c, b.body)) != NXVIDEO_SUCCESS) return err;
    while ((rc = next_box(moov.p, moov.n, &pos, &b)) > 0) {
        if (b.type == BOX('t','r','a','k')) {
            if ((err = add_track(c, b.body)) != NXVIDEO_SUCCESS) return err;
        } else if (b.type == BOX('m','v','e','x') && !have_mvex) {
            mvex = b.body;
            have_mvex = 1;
        } else if (b.type == BOX('c','m','o','v')) {
            return NXVIDEO_ERROR_UNSUPPORTED;
        }
    }
    if (rc < 0) return (nxvideo_error_t)rc;
    /* trex refers to tracks by ID, so it is read after every trak. */
    if (have_mvex) return parse_mvex(c, mvex);
    return NXVIDEO_SUCCESS;
}

/* ---- fragments ---- */

static mp4_tinfo_t *find_tinfo(mp4_ctx_t *c, uint32_t id, int *slot) {
    for (int i = 0; i < c->d->ntracks; i++)
        if (c->ti[i].id == id) { *slot = i; return &c->ti[i]; }
    return NULL;
}

static nxvideo_error_t parse_trun(mp4_ctx_t *c, nxv_track_t *t, mp4_tinfo_t *ti, span_t b,
                                  uint64_t base, uint64_t *data_pos,
                                  uint32_t ddur, uint32_t dsize, uint32_t dflags, int64_t *dts) {
    uint32_t flags, count, fsz = 0, first_flags = 0;
    size_t p = 8;
    uint64_t pos = *data_pos;
    if (b.n < 8) return NXVIDEO_ERROR_FORMAT;
    flags = nxv_rb24(b.p + 1);
    count = nxv_rb32(b.p + 4);
    if (flags & TRUN_DATA_OFFSET) {
        int64_t rel;
        if (b.n < p + 4) return NXVIDEO_ERROR_FORMAT;
        rel = (int32_t)nxv_rb32(b.p + p);
        p += 4;
        if (rel < 0 && (uint64_t)(-rel) > base) return NXVIDEO_ERROR_FORMAT;
        if (rel > 0 && base > UINT64_MAX - (uint64_t)rel) return NXVIDEO_ERROR_FORMAT;
        pos = rel < 0 ? base - (uint64_t)(-rel) : base + (uint64_t)rel;
    }
    if (flags & TRUN_FIRST_FLAGS) {
        if (b.n < p + 4) return NXVIDEO_ERROR_FORMAT;
        first_flags = nxv_rb32(b.p + p);
        p += 4;
    }
    if (flags & TRUN_DURATION) fsz += 4;
    if (flags & TRUN_SIZE) fsz += 4;
    if (flags & TRUN_FLAGS) fsz += 4;
    if (flags & TRUN_CTS) fsz += 4;
    if ((uint64_t)count * fsz > b.n - p) return NXVIDEO_ERROR_FORMAT;
    /* Without per-sample fields the box does not bound the count. */
    if ((uint64_t)t->count + count > NXVIDEO_MAX_INDEX_ENTRIES) return NXVIDEO_ERROR_LIMIT;

    for (uint32_t i = 0; i < count; i++) {
        nxv_sample_t s;
        uint32_t sf = dflags;
        int ended = 0;
        nxvideo_error_t err;
        s.duration = ddur;
        s.size = dsize;
        s.cts = 0;
        if (flags & TRUN_DURATION) { s.duration = nxv_rb32(b.p + p); p += 4; }
        if (flags & TRUN_SIZE) { s.size = nxv_rb32(b.p + p); p += 4; }
        if (flags & TRUN_FLAGS) { sf = nxv_rb32(b.p + p); p += 4; }
        if (flags & TRUN_CTS) { s.cts = (int32_t)nxv_rb32(b.p + p); p += 4; }
        if (i == 0 && (flags & TRUN_FIRST_FLAGS)) sf = first_flags;
        if (*dts > MP4_MAX_TIME) return NXVIDEO_ERROR_FORMAT;
        s.offset = pos;
        s.dts = *dts;
        s.flags = (ti->audio || !(sf & (SAMPLE_IS_NON_SYNC | SAMPLE_DEPENDS_YES))) ? NXV_SAMPLE_KEY : 0;
        if (!ti->ended) {
            if ((err = add_sample(c, t, &s, &ended)) != NXVIDEO_SUCCESS) return err;
            if (ended) ti->ended = 1;
        }
        if (pos > UINT64_MAX - s.size) return NXVIDEO_ERROR_FORMAT;
        pos += s.size;
        *dts += s.duration;
    }
    *data_pos = pos;
    return NXVIDEO_SUCCESS;
}

static nxvideo_error_t parse_traf(mp4_ctx_t *c, span_t traf, uint64_t moof_off, uint64_t *implicit) {
    struct nxvideo_demuxer *d = c->d;
    span_t tfhd, tfdt;
    uint32_t flags, ddur, dsize, dflags;
    uint64_t base, data_pos;
    int64_t dts;
    mp4_tinfo_t *ti;
    int slot = 0, rc;
    size_t p = 8, pos = 0;
    box_t b;
    nxvideo_error_t err;

    rc = find_child(traf, BOX('t','f','h','d'), &tfhd);
    if (rc < 0) return (nxvideo_error_t)rc;
    if (rc == 0 || tfhd.n < 8) return NXVIDEO_ERROR_FORMAT;
    flags = nxv_rb24(tfhd.p + 1);
    ti = find_tinfo(c, nxv_rb32(tfhd.p + 4), &slot);
    if (!ti) return NXVIDEO_SUCCESS;            /* a track that is not kept */
    ddur = ti->trex_duration;
    dsize = ti->trex_size;
    dflags = ti->trex_flags;
    base = (flags & TFHD_BASE_IS_MOOF) ? moof_off : *implicit;
    if (flags & TFHD_BASE_DATA_OFFSET) {
        if (tfhd.n < p + 8) return NXVIDEO_ERROR_FORMAT;
        base = nxv_rb64(tfhd.p + p);
        p += 8;
    }
    if (flags & TFHD_STSD_INDEX) p += 4;
    if (flags & TFHD_DEFAULT_DURATION) {
        if (tfhd.n < p + 4) return NXVIDEO_ERROR_FORMAT;
        ddur = nxv_rb32(tfhd.p + p);
        p += 4;
    }
    if (flags & TFHD_DEFAULT_SIZE) {
        if (tfhd.n < p + 4) return NXVIDEO_ERROR_FORMAT;
        dsize = nxv_rb32(tfhd.p + p);
        p += 4;
    }
    if (flags & TFHD_DEFAULT_FLAGS) {
        if (tfhd.n < p + 4) return NXVIDEO_ERROR_FORMAT;
        dflags = nxv_rb32(tfhd.p + p);
        p += 4;
    }

    dts = ti->next_dts;
    rc = find_child(traf, BOX('t','f','d','t'), &tfdt);
    if (rc < 0) return (nxvideo_error_t)rc;
    if (rc) {
        uint64_t v;
        if (tfdt.n < 8) return NXVIDEO_ERROR_FORMAT;
        if (tfdt.p[0] == 1) {
            if (tfdt.n < 12) return NXVIDEO_ERROR_FORMAT;
            v = nxv_rb64(tfdt.p + 4);
        } else {
            v = nxv_rb32(tfdt.p + 4);
        }
        if (v > (uint64_t)MP4_MAX_TIME) return NXVIDEO_ERROR_FORMAT;
        dts = (int64_t)v;
    }

    data_pos = base;
    while ((rc = next_box(traf.p, traf.n, &pos, &b)) > 0) {
        if (b.type != BOX('t','r','u','n')) continue;
        err = parse_trun(c, &d->tracks[slot], ti, b.body, base, &data_pos, ddur, dsize, dflags, &dts);
        if (err != NXVIDEO_SUCCESS) return err;
    }
    if (rc < 0) return (nxvideo_error_t)rc;
    ti->next_dts = dts;
    *implicit = data_pos;
    return NXVIDEO_SUCCESS;
}

static nxvideo_error_t parse_moof(mp4_ctx_t *c, span_t moof, uint64_t moof_off) {
    size_t pos = 0;
    box_t b;
    int rc;
    uint64_t implicit = moof_off;   /* first traf: the moof; later ones follow the previous data */
    nxvideo_error_t err;
    while ((rc = next_box(moof.p, moof.n, &pos, &b)) > 0) {
        if (b.type != BOX('t','r','a','f')) continue;
        if ((err = parse_traf(c, b.body, moof_off, &implicit)) != NXVIDEO_SUCCESS) return err;
    }
    return rc < 0 ? (nxvideo_error_t)rc : NXVIDEO_SUCCESS;
}

/* ---- top level ---- */

typedef struct {
    uint64_t off;       /* start of the box */
    uint64_t body;      /* start of its body */
    uint64_t size;      /* body size; UINT64_MAX: to the end of a file of unknown size */
    uint32_t type;
} top_box_t;

/* Reads the top-level box header at off. 1 read, 0 at the end of the file,
 * < 0 error. */
static int read_top(mp4_ctx_t *c, uint64_t off, top_box_t *tb) {
    uint8_t h[16];
    int64_t got;
    uint64_t size, hdr = 8;
    if (c->size_known && off >= c->file_size) return 0;
    got = nxv_io_read_some(&c->d->io, off, h, 16);
    if (got < 0) return (int)got;
    if (got < 8) return 0;      /* a few stray bytes at the end */
    size = nxv_rb32(h);
    tb->type = nxv_rb32(h + 4);
    if (size == 1) {
        if (got < 16) return NXVIDEO_ERROR_IO;
        size = nxv_rb64(h + 8);
        hdr = 16;
    } else if (size == 0) {
        if (!c->size_known) {
            tb->off = off;
            tb->body = off + hdr;
            tb->size = UINT64_MAX;
            return 1;
        }
        size = c->file_size - off;
    }
    if (size < hdr) return NXVIDEO_ERROR_FORMAT;
    if (off > UINT64_MAX - size) return NXVIDEO_ERROR_FORMAT;
    tb->off = off;
    tb->body = off + hdr;
    tb->size = size - hdr;
    return 1;
}

/* Reads a whole moov / moof body into memory. */
static nxvideo_error_t load_body(mp4_ctx_t *c, const top_box_t *tb, uint8_t **out) {
    uint8_t *buf;
    nxvideo_error_t err;
    *out = NULL;
    if (tb->size == UINT64_MAX || tb->size > NXVIDEO_MAX_HEADER_SIZE) return NXVIDEO_ERROR_LIMIT;
    /* Do not allocate for a box the file cannot hold. */
    if (c->size_known && tb->body + tb->size > c->file_size) return NXVIDEO_ERROR_IO;
    buf = (uint8_t *)malloc(tb->size ? (size_t)tb->size : 1u);
    if (!buf) return NXVIDEO_ERROR_NO_MEMORY;
    err = nxv_io_read_at(&c->d->io, tb->body, buf, (size_t)tb->size);
    if (err != NXVIDEO_SUCCESS) { free(buf); return err; }
    *out = buf;
    return NXVIDEO_SUCCESS;
}

/* Calls back for every top-level box of the given type. */
static nxvideo_error_t walk_top(mp4_ctx_t *c, uint32_t want, int stop_after_first,
                                nxvideo_error_t (*fn)(mp4_ctx_t *, const top_box_t *), int *found) {
    uint64_t off = 0;
    *found = 0;
    for (uint32_t n = 0; ; n++) {
        top_box_t tb;
        int rc;
        nxvideo_error_t err;
        if (n >= MP4_MAX_TOP_BOXES) return NXVIDEO_ERROR_LIMIT;
        rc = read_top(c, off, &tb);
        if (rc < 0) return (nxvideo_error_t)rc;
        if (rc == 0) return NXVIDEO_SUCCESS;
        if (tb.type == want) {
            *found = 1;
            if ((err = fn(c, &tb)) != NXVIDEO_SUCCESS) return err;
            if (stop_after_first) return NXVIDEO_SUCCESS;
        }
        if (tb.size == UINT64_MAX || tb.body > UINT64_MAX - tb.size) return NXVIDEO_SUCCESS;
        off = tb.body + tb.size;
    }
}

static nxvideo_error_t on_moov(mp4_ctx_t *c, const top_box_t *tb) {
    uint8_t *buf;
    span_t s;
    nxvideo_error_t err = load_body(c, tb, &buf);
    if (err != NXVIDEO_SUCCESS) return err;
    s.p = buf;
    s.n = (size_t)tb->size;
    err = parse_moov(c, s);
    free(buf);
    return err;
}

static nxvideo_error_t on_moof(mp4_ctx_t *c, const top_box_t *tb) {
    uint8_t *buf;
    span_t s;
    nxvideo_error_t err = load_body(c, tb, &buf);
    /* A fragment cut off at the end of a partly written file ends the index. */
    if (err == NXVIDEO_ERROR_IO && c->size_known) return NXVIDEO_SUCCESS;
    if (err != NXVIDEO_SUCCESS) return err;
    s.p = buf;
    s.n = (size_t)tb->size;
    err = parse_moof(c, s, tb->off);
    free(buf);
    return err;
}

/* Greatest common divisor, for frame rates */
static uint64_t gcd64(uint64_t a, uint64_t b) {
    while (b) { uint64_t r = a % b; a = b; b = r; }
    return a;
}

/* Stream fields that depend on the whole index. */
static void finish_tracks(mp4_ctx_t *c) {
    struct nxvideo_demuxer *d = c->d;
    int64_t total = 0;
    for (int i = 0; i < d->ntracks; i++) {
        nxv_track_t *t = &d->tracks[i];
        nxvideo_stream_t *st = &t->st;
        uint64_t ticks = 0, bytes = 0;
        int64_t first = INT64_MAX, end;
        for (uint32_t k = 0; k < t->count; k++) {
            const nxv_sample_t *s = &t->samples[k];
            int64_t pts = s->dts + s->cts;      /* both bounded by MP4_MAX_TIME */
            if (pts < first) first = pts;
            ticks += s->duration;
            bytes += s->size;
        }
        st->sample_count = t->count;
        st->start_us = t->count ? nxv_ticks_to_us(t, first) : t->offset_us;
        if (st->duration_us == 0 && ticks) {
            uint64_t shift = (uint64_t)t->tick_shift;
            uint64_t tk = ticks > shift ? ticks - shift : 0;
            uint64_t us = nxv_muldiv(tk, 1000000u, t->ts_den);
            st->duration_us = us > (uint64_t)MP4_MAX_TIME ? MP4_MAX_TIME : (int64_t)us;
        }
        if (st->duration_us > 0)
            st->bitrate = (int64_t)nxv_muldiv(bytes, 8000000u, (uint64_t)st->duration_us);
        if (st->type == NXVIDEO_MEDIA_VIDEO && t->count && ticks) {
            uint64_t num = (uint64_t)t->count * t->ts_den, den = ticks, g = gcd64(num, den);
            num /= g;
            den /= g;
            while (num > INT32_MAX || den > INT32_MAX) { num >>= 1; den >>= 1; }
            if (num && den) { st->frame_rate.num = (int32_t)num; st->frame_rate.den = (int32_t)den; }
        }
        if (st->frame_rate.den == 0) { st->frame_rate.num = 0; st->frame_rate.den = 1; }
        end = t->offset_us + st->duration_us;
        if (end > total) total = end;
    }
    if (total == 0 && c->movie_ts)
        total = (int64_t)nxv_muldiv(c->movie_duration, 1000000u, c->movie_ts);
    d->duration_us = total > MP4_MAX_TIME ? MP4_MAX_TIME : total;
}

static int mp4_probe(const uint8_t *head, size_t len) {
    uint32_t size, type;
    if (!head || len < 8) return 0;
    size = nxv_rb32(head);
    type = nxv_rb32(head + 4);
    if (size != 0 && size != 1 && size < 8) return 0;
    switch (type) {
    case BOX('f','t','y','p'): return 100;
    case BOX('m','o','o','v'): return 90;
    case BOX('m','d','a','t'): case BOX('w','i','d','e'):
    case BOX('f','r','e','e'): case BOX('s','k','i','p'): return 50;
    default: return 0;
    }
}

static nxvideo_error_t mp4_open(struct nxvideo_demuxer *d) {
    mp4_ctx_t c;
    nxvideo_error_t err;
    int found;
    if (!d) return NXVIDEO_ERROR_INVALID;
    memset(&c, 0, sizeof c);
    c.d = d;
    if (d->io.size >= 0) { c.size_known = 1; c.file_size = (uint64_t)d->io.size; }
    d->container = "mp4";

    err = walk_top(&c, BOX('m','o','o','v'), 1, on_moov, &found);
    if (err != NXVIDEO_SUCCESS) return err;
    if (!found) return NXVIDEO_ERROR_FORMAT;
    if (c.have_mvex) {
        err = walk_top(&c, BOX('m','o','o','f'), 0, on_moof, &found);
        if (err != NXVIDEO_SUCCESS) return err;
    }
    if (d->ntracks == 0) return c.traks_seen ? NXVIDEO_ERROR_UNSUPPORTED : NXVIDEO_ERROR_FORMAT;
    finish_tracks(&c);
    return NXVIDEO_SUCCESS;
}

const nxv_format_t nxv_format_mp4 = { "mp4", mp4_probe, mp4_open };
