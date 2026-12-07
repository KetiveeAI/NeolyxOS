/*
 * NXVideo - AVI container (RIFF 'AVI ', with OpenDML 'AVIX' extensions)
 *
 * Layout read here:
 *
 *   RIFF 'AVI '
 *     LIST 'hdrl'   avih, then one LIST 'strl' per stream:
 *                   strh (stream header), strf (BITMAPINFOHEADER or
 *                   WAVEFORMATEX), strd, strn, indx (OpenDML super index)
 *     LIST 'movi'   the sample chunks 'NNxx' (NN = stream number), maybe
 *                   grouped in LIST 'rec ', maybe with 'ix##' index chunks
 *     idx1          the AVI 1.0 index
 *   RIFF 'AVIX'     OpenDML continuation: LIST 'movi' only
 *
 * The sample index is built from, in order of preference:
 *   1. the OpenDML indexes (indx -> ix##), when every stream has one,
 *   2. idx1 (plus a scan of any AVIX movi lists it cannot cover),
 *   3. a scan of the movi chunks.
 *
 * Every size and offset comes from the file and is checked before use.
 * Headers and indexes held in memory are bounded by NXVIDEO_MAX_HEADER_SIZE,
 * samples by NXVIDEO_MAX_INDEX_ENTRIES per track.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "../nxv_internal.h"

#define AVI_MAX_STRL        100     /* stream numbers are two decimal digits */
#define AVI_MAX_EXT_MOVI    256     /* AVIX movi lists remembered for scanning */
#define AVI_KEYFRAME        0x10u   /* idx1 AVIIF_KEYFRAME */
#define AVI_STD_NOT_KEY     0x80000000u

#define TAG_RIFF NXV_TAG('R', 'I', 'F', 'F')
#define TAG_AVI  NXV_TAG('A', 'V', 'I', ' ')
#define TAG_AVIX NXV_TAG('A', 'V', 'I', 'X')
#define TAG_LIST NXV_TAG('L', 'I', 'S', 'T')
#define TAG_HDRL NXV_TAG('h', 'd', 'r', 'l')
#define TAG_MOVI NXV_TAG('m', 'o', 'v', 'i')
#define TAG_IDX1 NXV_TAG('i', 'd', 'x', '1')
#define TAG_AVIH NXV_TAG('a', 'v', 'i', 'h')
#define TAG_STRL NXV_TAG('s', 't', 'r', 'l')
#define TAG_STRH NXV_TAG('s', 't', 'r', 'h')
#define TAG_STRF NXV_TAG('s', 't', 'r', 'f')
#define TAG_STRD NXV_TAG('s', 't', 'r', 'd')
#define TAG_INDX NXV_TAG('i', 'n', 'd', 'x')
#define TAG_REC  NXV_TAG('r', 'e', 'c', ' ')
#define TAG_VIDS NXV_TAG('v', 'i', 'd', 's')
#define TAG_AUDS NXV_TAG('a', 'u', 'd', 's')

/* How a track's sample times are counted */
enum {
    AVI_K_FRAMES = 1,   /* one tick per chunk (video, VBR audio) */
    AVI_K_PCM,          /* PCM: ticks are sample frames, from bytes / block_align */
    AVI_K_CBR,          /* other audio with dwSampleSize: ticks from bytes / dwSampleSize */
};

typedef struct {
    uint32_t       stream_no;
    int            kind;
    uint32_t       unit;        /* bytes per tick for AVI_K_PCM / AVI_K_CBR */
    int            all_key;     /* every sample decodes on its own */
    int64_t        next_dts;    /* ticks of everything indexed so far */
    const uint8_t *indx;        /* the strl 'indx' chunk, inside ctx.hdrl */
    size_t         indx_len;
} avi_trk_t;

typedef struct {
    struct nxvideo_demuxer *d;
    int64_t   fsize;                    /* -1: unknown */
    int       map[AVI_MAX_STRL];        /* stream number -> track index, -1: not kept */
    avi_trk_t trk[NXVIDEO_MAX_STREAMS];
    uint32_t  avih_usec;
    int       have_movi;
    uint64_t  movi_pos;                 /* offset of the 'movi' list type */
    uint64_t  movi_end;
    uint64_t  ext_pos[AVI_MAX_EXT_MOVI];
    uint64_t  ext_end[AVI_MAX_EXT_MOVI];
    int       next;
    uint8_t  *hdrl;
    size_t    hdrl_len;
    uint8_t  *idx1;
    size_t    idx1_len;
    int       have_idx1;
    uint8_t  *ixbuf;
    size_t    ixcap;
    uint64_t  scan_budget;              /* chunk headers a movi scan may still read */
} avi_ctx_t;

static uint64_t rl64(const uint8_t *p) {
    return (uint64_t)nxv_rl32(p) | ((uint64_t)nxv_rl32(p + 4) << 32);
}

static uint64_t gcd_u64(uint64_t a, uint64_t b) {
    while (b) { uint64_t r = a % b; a = b; b = r; }
    return a;
}

/* Stream number of a chunk id 'NNxx', or -1 */
static int chunk_stream(uint32_t id) {
    uint8_t c0 = (uint8_t)id, c1 = (uint8_t)(id >> 8);
    if (c0 < '0' || c0 > '9' || c1 < '0' || c1 > '9') return -1;
    return (c0 - '0') * 10 + (c1 - '0');
}

/* 'NNpc' palette changes are not samples */
static int chunk_is_palette(uint32_t id) {
    return (uint8_t)(id >> 16) == 'p' && (uint8_t)(id >> 24) == 'c';
}

static nxvideo_error_t read_hdr(avi_ctx_t *c, uint64_t pos, uint32_t *id, uint32_t *size) {
    uint8_t h[8];
    nxvideo_error_t err = nxv_io_read_at(&c->d->io, pos, h, 8);
    if (err != NXVIDEO_SUCCESS) return err;
    *id = nxv_rl32(h);
    *size = nxv_rl32(h + 4);
    return NXVIDEO_SUCCESS;
}

/* Reads [pos, pos + size) into a new buffer, or less when the file ends
 * first. *out_len receives the count actually read. */
static nxvideo_error_t read_blob(avi_ctx_t *c, uint64_t pos, uint64_t size, uint8_t **out, size_t *out_len) {
    uint8_t *p;
    int64_t got;
    *out = NULL;
    *out_len = 0;
    if (size > NXVIDEO_MAX_HEADER_SIZE) return NXVIDEO_ERROR_LIMIT;
    p = (uint8_t *)malloc(size ? (size_t)size : 1);
    if (!p) return NXVIDEO_ERROR_NO_MEMORY;
    got = nxv_io_read_some(&c->d->io, pos, p, (size_t)size);
    if (got < 0) { free(p); return (nxvideo_error_t)got; }
    *out = p;
    *out_len = (size_t)got;
    return NXVIDEO_SUCCESS;
}

/* ---- adding samples ---- */

/* Append one movi chunk of track ti. key: 1 / 0 from an index, -1 when no
 * index says (a movi scan): then only the first sample counts as one. */
static nxvideo_error_t add_chunk(avi_ctx_t *c, int ti, uint64_t data, uint32_t size, int key) {
    nxv_track_t *t = &c->d->tracks[ti];
    avi_trk_t *a = &c->trk[ti];
    nxv_sample_t s;
    nxvideo_error_t err;

    if (data > UINT64_MAX - size) return NXVIDEO_ERROR_FORMAT;
    memset(&s, 0, sizeof s);
    if (key < 0) key = (t->count == 0);
    s.flags = (key || a->all_key) ? NXV_SAMPLE_KEY : 0;

    switch (a->kind) {
    case AVI_K_FRAMES:
        /* An empty video chunk is a dropped frame: it takes its time slot
         * but there is nothing to decode. */
        if (a->next_dts >= INT64_MAX - 1) return NXVIDEO_ERROR_FORMAT;
        s.dts = a->next_dts++;
        if (size == 0) return NXVIDEO_SUCCESS;
        s.offset = data;
        s.size = size;
        s.duration = 1;
        return nxv_track_add(t, &s);

    case AVI_K_PCM: {
        /* Whole frames only; a chunk larger than one packet may hold is
         * split on frame boundaries. */
        uint32_t step = (uint32_t)((NXVIDEO_MAX_PACKET_SIZE / a->unit) * a->unit);
        uint32_t left = size;
        if (a->unit == 0 || step == 0) return NXVIDEO_ERROR_FORMAT;
        if (size / a->unit == 0) return NXVIDEO_SUCCESS;
        while (left > 0) {
            uint32_t piece = left > step ? step : left;
            uint32_t frames = piece / a->unit;
            if (frames == 0) break;     /* a partial frame at the end */
            s.offset = data + (size - left);
            s.size = piece;
            s.dts = a->next_dts;
            s.duration = frames;
            err = nxv_track_add(t, &s);
            if (err != NXVIDEO_SUCCESS) return err;
            a->next_dts += frames;
            left -= piece;
        }
        return NXVIDEO_SUCCESS;
    }

    case AVI_K_CBR: {
        uint32_t ticks;
        if (a->unit == 0) return NXVIDEO_ERROR_FORMAT;
        if (size == 0) return NXVIDEO_SUCCESS;
        ticks = size / a->unit;
        s.offset = data;
        s.size = size;
        s.dts = a->next_dts;
        s.duration = ticks;
        err = nxv_track_add(t, &s);
        if (err != NXVIDEO_SUCCESS) return err;
        a->next_dts += ticks;
        return NXVIDEO_SUCCESS;
    }
    }
    return NXVIDEO_ERROR_FORMAT;
}

static void reset_samples(avi_ctx_t *c) {
    for (int i = 0; i < c->d->ntracks; i++) {
        c->d->tracks[i].count = 0;
        c->trk[i].next_dts = 0;
    }
}

static uint64_t total_samples(const avi_ctx_t *c) {
    uint64_t n = 0;
    for (int i = 0; i < c->d->ntracks; i++) n += c->d->tracks[i].count;
    return n;
}

/* ---- stream headers ---- */

static void append_hex16(char *dst, size_t cap, uint32_t v) {
    char tmp[7] = { '0', 'x', 0, 0, 0, 0, 0 };
    static const char hex[] = "0123456789ABCDEF";
    for (int i = 0; i < 4; i++) tmp[2 + i] = hex[(v >> (12 - 4 * i)) & 15];
    nxv_append_str(dst, cap, tmp);
}

static void set_video_codec(nxvideo_stream_t *st, uint32_t comp, int bits, int32_t height) {
    int topdown = height < 0;
    st->codec = NXVIDEO_CODEC_UNKNOWN;
    st->raw_layout = NXV_RAW_NONE;

    if (comp == 0) {                                /* BI_RGB */
        if (bits == 24) {
            st->codec = NXVIDEO_CODEC_RAWVIDEO;
            st->raw_format = NXVIDEO_PIXEL_BGR24;
            st->raw_layout = topdown ? NXV_RAW_BGR24_TOPDOWN : NXV_RAW_BGR24_BOTTOMUP;
        } else if (bits == 32) {
            st->codec = NXVIDEO_CODEC_RAWVIDEO;
            st->raw_format = NXVIDEO_PIXEL_BGRA32;
            st->raw_layout = topdown ? NXV_RAW_BGRA_TOPDOWN : NXV_RAW_BGRA_BOTTOMUP;
        } else {
            st->codec_name[0] = 0;
            nxv_append_str(st->codec_name, sizeof st->codec_name, "RGB");
            nxv_append_int(st->codec_name, sizeof st->codec_name, bits);
            return;
        }
    } else if (comp == NXV_TAG('M', 'J', 'P', 'G') || comp == NXV_TAG('m', 'j', 'p', 'g') ||
               comp == NXV_TAG('A', 'V', 'R', 'n') || comp == NXV_TAG('A', 'V', 'D', 'J') ||
               comp == NXV_TAG('d', 'm', 'b', '1')) {
        st->codec = NXVIDEO_CODEC_MJPEG;
    } else if (comp == NXV_TAG('I', '4', '2', '0') || comp == NXV_TAG('I', 'Y', 'U', 'V')) {
        st->codec = NXVIDEO_CODEC_RAWVIDEO;
        st->raw_format = NXVIDEO_PIXEL_YUV420P;
        st->raw_layout = NXV_RAW_I420;
    } else if (comp == NXV_TAG('Y', 'V', '1', '2')) {
        st->codec = NXVIDEO_CODEC_RAWVIDEO;
        st->raw_format = NXVIDEO_PIXEL_YUV420P;
        st->raw_layout = NXV_RAW_YV12;
    } else if (comp == NXV_TAG('Y', 'U', 'Y', '2')) {
        st->codec = NXVIDEO_CODEC_RAWVIDEO;
        st->raw_format = NXVIDEO_PIXEL_YUV422P;
        st->raw_layout = NXV_RAW_YUY2;
    } else if (comp == NXV_TAG('U', 'Y', 'V', 'Y')) {
        st->codec = NXVIDEO_CODEC_RAWVIDEO;
        st->raw_format = NXVIDEO_PIXEL_YUV422P;
        st->raw_layout = NXV_RAW_UYVY;
    } else if (comp == NXV_TAG('Y', '8', '0', '0') || comp == NXV_TAG('G', 'R', 'A', 'Y') ||
               comp == NXV_TAG('Y', '8', ' ', ' ')) {
        st->codec = NXVIDEO_CODEC_RAWVIDEO;
        st->raw_format = NXVIDEO_PIXEL_GRAY8;
        st->raw_layout = NXV_RAW_GRAY8;
    } else if (comp == NXV_TAG('H', '2', '6', '4') || comp == NXV_TAG('h', '2', '6', '4') ||
               comp == NXV_TAG('a', 'v', 'c', '1') || comp == NXV_TAG('A', 'V', 'C', '1') ||
               comp == NXV_TAG('X', '2', '6', '4') || comp == NXV_TAG('x', '2', '6', '4')) {
        st->codec = NXVIDEO_CODEC_H264;
    }

    if (st->codec == NXVIDEO_CODEC_UNKNOWN) nxv_tag_name(comp, st->codec_name, sizeof st->codec_name);
    else nxv_copy_name(st->codec_name, sizeof st->codec_name, nxvideo_codec_name(st->codec));
}

static nxvideo_error_t setup_video(avi_ctx_t *c, nxv_track_t *t, avi_trk_t *a,
                                   const uint8_t *strf, size_t flen, uint32_t scale, uint32_t rate) {
    int32_t w, h;
    int64_t ah;
    int bits;
    uint32_t comp;
    nxvideo_error_t err;
    uint64_t g;

    if (flen < 40) return NXVIDEO_ERROR_FORMAT;
    w = (int32_t)nxv_rl32(strf + 4);
    h = (int32_t)nxv_rl32(strf + 8);
    bits = (int)nxv_rl16(strf + 14);
    comp = nxv_rl32(strf + 16);
    ah = h < 0 ? -(int64_t)h : (int64_t)h;
    err = nxv_check_dimensions(w, ah);
    if (err == NXVIDEO_ERROR_INVALID) return NXVIDEO_ERROR_FORMAT;
    if (err != NXVIDEO_SUCCESS) return err;

    t->st.type = NXVIDEO_MEDIA_VIDEO;
    t->st.width = w;
    t->st.height = (int32_t)ah;
    t->st.bits_per_pixel = bits;
    t->st.fourcc = comp;
    set_video_codec(&t->st, comp, bits, h);

    /* Codec data after the BITMAPINFOHEADER (not for raw pictures, where
     * it would be a palette the engine does not use). */
    if (flen > 40 && t->st.codec != NXVIDEO_CODEC_RAWVIDEO) {
        err = nxv_track_set_extradata(t, strf + 40, flen - 40);
        if (err != NXVIDEO_SUCCESS) return err;
    }

    if (scale == 0 || rate == 0) {
        /* fall back to the main header's frame period */
        if (c->avih_usec == 0) return NXVIDEO_ERROR_FORMAT;
        scale = c->avih_usec;
        rate = 1000000u;
    }
    g = gcd_u64(scale, rate);
    t->ts_num = (uint32_t)(scale / g);
    t->ts_den = (uint32_t)(rate / g);
    if (t->ts_den <= INT32_MAX && t->ts_num <= INT32_MAX) {
        t->st.frame_rate.num = (int32_t)t->ts_den;
        t->st.frame_rate.den = (int32_t)t->ts_num;
    }
    a->kind = AVI_K_FRAMES;
    a->all_key = t->st.codec == NXVIDEO_CODEC_MJPEG || t->st.codec == NXVIDEO_CODEC_RAWVIDEO;
    return NXVIDEO_SUCCESS;
}

static const uint8_t k_guid_tail[12] = { 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 };

static nxvideo_error_t setup_audio(nxv_track_t *t, avi_trk_t *a, const uint8_t *strf, size_t flen,
                                   uint32_t scale, uint32_t rate, uint32_t sample_size) {
    uint32_t tag, ch, sr, avg, align, bits, cb = 0;
    nxvideo_sample_format_t sf = NXVIDEO_SAMPLE_NONE;
    nxvideo_error_t err;

    if (flen < 14) return NXVIDEO_ERROR_FORMAT;
    tag = nxv_rl16(strf);
    ch = nxv_rl16(strf + 2);
    sr = nxv_rl32(strf + 4);
    avg = nxv_rl32(strf + 8);
    align = nxv_rl16(strf + 12);
    bits = flen >= 16 ? nxv_rl16(strf + 14) : 0;
    if (flen >= 18) cb = nxv_rl16(strf + 16);
    if (ch == 0 || sr == 0) return NXVIDEO_ERROR_FORMAT;
    if (ch > NXVIDEO_MAX_CHANNELS || sr > NXVIDEO_MAX_SAMPLE_RATE) return NXVIDEO_ERROR_LIMIT;

    t->st.fourcc = tag;
    if (tag == 0xFFFEu && flen >= 40 && cb >= 22) {
        /* WAVE_FORMAT_EXTENSIBLE: the real tag is the start of the
         * SubFormat GUID xxxxxxxx-0000-0010-8000-00AA00389B71 */
        uint32_t sub = nxv_rl32(strf + 24);
        if (sub <= 0xFFFFu && memcmp(strf + 28, k_guid_tail, sizeof k_guid_tail) == 0) tag = sub;
    }

    t->st.type = NXVIDEO_MEDIA_AUDIO;
    t->st.channels = (int32_t)ch;
    t->st.sample_rate = (int32_t)sr;
    t->st.bits_per_sample = (int32_t)bits;
    t->st.bitrate = (int64_t)avg * 8;
    t->st.codec = NXVIDEO_CODEC_UNKNOWN;

    switch (tag) {
    case 1:
        if (bits == 8) sf = NXVIDEO_SAMPLE_U8;
        else if (bits == 16) sf = NXVIDEO_SAMPLE_S16LE;
        else if (bits == 24) sf = NXVIDEO_SAMPLE_S24LE;
        else if (bits == 32) sf = NXVIDEO_SAMPLE_S32LE;
        break;
    case 3:
        if (bits == 32) sf = NXVIDEO_SAMPLE_F32LE;
        else if (bits == 64) sf = NXVIDEO_SAMPLE_F64LE;
        break;
    case 6: if (bits == 8 || bits == 0) { sf = NXVIDEO_SAMPLE_ALAW; bits = 8; } break;
    case 7: if (bits == 8 || bits == 0) { sf = NXVIDEO_SAMPLE_MULAW; bits = 8; } break;
    case 0x55: t->st.codec = NXVIDEO_CODEC_MP3; break;
    case 0xFF: case 0x1610: t->st.codec = NXVIDEO_CODEC_AAC; break;
    case 0x2000: t->st.codec = NXVIDEO_CODEC_AC3; break;
    default: break;
    }

    if (sf != NXVIDEO_SAMPLE_NONE) {
        /* PCM: the frame size follows from the layout. nBlockAlign is not
         * trusted: a wrong value would put every timestamp off. */
        t->st.codec = NXVIDEO_CODEC_PCM;
        t->st.sample_format = sf;
        t->st.bits_per_sample = (int32_t)bits;
        t->st.block_align = (int32_t)(ch * (bits / 8));
        t->ts_num = 1;
        t->ts_den = sr;
        a->kind = AVI_K_PCM;
        a->unit = (uint32_t)t->st.block_align;
        nxv_copy_name(t->st.codec_name, sizeof t->st.codec_name, nxvideo_codec_name(NXVIDEO_CODEC_PCM));
    } else {
        uint64_t g;
        t->st.block_align = (int32_t)align;
        if (t->st.codec == NXVIDEO_CODEC_UNKNOWN) {
            /* PCM in a layout the engine has no name for, or another codec */
            t->st.codec_name[0] = 0;
            nxv_append_str(t->st.codec_name, sizeof t->st.codec_name, (tag == 1 || tag == 3) ? "PCM " : "audio ");
            if (tag == 1 || tag == 3) {
                nxv_append_int(t->st.codec_name, sizeof t->st.codec_name, bits);
                nxv_append_str(t->st.codec_name, sizeof t->st.codec_name, "-bit");
            } else {
                append_hex16(t->st.codec_name, sizeof t->st.codec_name, tag);
            }
        } else {
            nxv_copy_name(t->st.codec_name, sizeof t->st.codec_name, nxvideo_codec_name(t->st.codec));
        }
        if (scale == 0 || rate == 0) return NXVIDEO_ERROR_FORMAT;
        g = gcd_u64(scale, rate);
        t->ts_num = (uint32_t)(scale / g);
        t->ts_den = (uint32_t)(rate / g);
        a->kind = sample_size ? AVI_K_CBR : AVI_K_FRAMES;
        a->unit = sample_size;
        /* codec data (AAC AudioSpecificConfig...) after WAVEFORMATEX */
        if (tag == nxv_rl16(strf) && cb > 0 && flen > 18) {
            size_t n = flen - 18 < cb ? flen - 18 : cb;
            err = nxv_track_set_extradata(t, strf + 18, n);
            if (err != NXVIDEO_SUCCESS) return err;
        }
    }
    a->all_key = 1;
    return NXVIDEO_SUCCESS;
}

/* One LIST 'strl' (p, n: its contents after the list type). no is the
 * stream number used by the movi chunk ids. */
static nxvideo_error_t parse_strl(avi_ctx_t *c, const uint8_t *p, size_t n, uint32_t no) {
    const uint8_t *strh = NULL, *strf = NULL, *strd = NULL, *indx = NULL;
    size_t hlen = 0, flen = 0, dlen = 0, ilen = 0, pos = 0;
    struct nxvideo_demuxer *d = c->d;
    uint32_t type, scale, rate, start, ssize;
    nxv_track_t *t;
    avi_trk_t *a;
    nxvideo_error_t err;
    int ti;

    while (n - pos >= 8) {
        uint32_t id = nxv_rl32(p + pos), size = nxv_rl32(p + pos + 4);
        size_t avail = n - pos - 8;
        size_t len = size < avail ? size : avail;
        const uint8_t *data = p + pos + 8;
        if (id == TAG_STRH && !strh) { strh = data; hlen = len; }
        else if (id == TAG_STRF && !strf) { strf = data; flen = len; }
        else if (id == TAG_STRD && !strd) { strd = data; dlen = len; }
        else if (id == TAG_INDX && !indx) { indx = data; ilen = len; }
        if ((uint64_t)size + (size & 1) >= avail) break;
        pos += 8 + (size_t)size + (size & 1);
    }

    if (!strh || hlen < 36) return NXVIDEO_ERROR_FORMAT;
    type = nxv_rl32(strh);
    if (type != TAG_VIDS && type != TAG_AUDS) return NXVIDEO_SUCCESS;   /* text, MIDI...: not kept */
    if (no >= AVI_MAX_STRL || d->ntracks >= NXVIDEO_MAX_STREAMS) return NXVIDEO_SUCCESS;
    if (!strf) return NXVIDEO_ERROR_FORMAT;

    scale = nxv_rl32(strh + 20);
    rate = nxv_rl32(strh + 24);
    start = nxv_rl32(strh + 28);
    ssize = hlen >= 48 ? nxv_rl32(strh + 44) : 0;

    ti = d->ntracks;
    t = &d->tracks[ti];
    a = &c->trk[ti];
    memset(t, 0, sizeof *t);
    memset(a, 0, sizeof *a);
    a->stream_no = no;

    if (type == TAG_VIDS) err = setup_video(c, t, a, strf, flen, scale, rate);
    else err = setup_audio(t, a, strf, flen, scale, rate, ssize);
    if (err != NXVIDEO_SUCCESS) return err;     /* demux.c frees the slot */

    if (!t->extradata && strd && dlen > 0) {
        err = nxv_track_set_extradata(t, strd, dlen);
        if (err != NXVIDEO_SUCCESS) return err;
    }
    if (start && scale && rate) {
        /* dwStart, in strh ticks, delays the whole stream */
        uint64_t us = nxv_muldiv(start, (uint64_t)scale * 1000000u, rate);
        if (us > (uint64_t)INT64_MAX / 8) us = (uint64_t)INT64_MAX / 8;
        t->offset_us = (int64_t)us;
    }
    a->indx = indx;
    a->indx_len = ilen;
    d->ntracks++;
    c->map[no] = ti;
    return NXVIDEO_SUCCESS;
}

static nxvideo_error_t parse_hdrl(avi_ctx_t *c) {
    const uint8_t *p = c->hdrl;
    size_t n = c->hdrl_len, pos = 4;   /* after the list type */
    uint32_t strl_no = 0;
    nxvideo_error_t err;

    if (n < 4) return NXVIDEO_ERROR_FORMAT;
    while (n - pos >= 8) {
        uint32_t id = nxv_rl32(p + pos), size = nxv_rl32(p + pos + 4);
        size_t avail = n - pos - 8;
        size_t len = size < avail ? size : avail;
        const uint8_t *data = p + pos + 8;
        if (id == TAG_AVIH && len >= 4) {
            c->avih_usec = nxv_rl32(data);
        } else if (id == TAG_LIST && len >= 4 && nxv_rl32(data) == TAG_STRL) {
            err = parse_strl(c, data + 4, len - 4, strl_no);
            if (err != NXVIDEO_SUCCESS) return err;
            strl_no++;
        }
        if ((uint64_t)size + (size & 1) >= avail) break;
        pos += 8 + (size_t)size + (size & 1);
    }
    return NXVIDEO_SUCCESS;
}

/* ---- file structure ---- */

/* The chunks of the first RIFF, then the movi lists of AVIX RIFFs. */
static nxvideo_error_t parse_riffs(avi_ctx_t *c) {
    uint8_t h[12];
    uint32_t riff_size;
    uint64_t riff_end, pos, next_riff;
    nxvideo_error_t err;

    err = nxv_io_read_at(&c->d->io, 0, h, 12);
    if (err != NXVIDEO_SUCCESS) return err == NXVIDEO_ERROR_IO ? NXVIDEO_ERROR_FORMAT : err;
    if (nxv_rl32(h) != TAG_RIFF || nxv_rl32(h + 8) != TAG_AVI) return NXVIDEO_ERROR_FORMAT;
    riff_size = nxv_rl32(h + 4);
    next_riff = 8 + (uint64_t)riff_size + (riff_size & 1);
    riff_end = 8 + (uint64_t)riff_size;
    if (riff_size < 4) {
        /* some live writers leave the size 0: take the whole file */
        if (c->fsize < 0) return NXVIDEO_ERROR_FORMAT;
        riff_end = (uint64_t)c->fsize;
        next_riff = riff_end;
    }
    if (c->fsize >= 0 && riff_end > (uint64_t)c->fsize) riff_end = (uint64_t)c->fsize;

    pos = 12;
    while (pos + 8 <= riff_end) {
        uint32_t id, size;
        uint64_t data, end;
        if (read_hdr(c, pos, &id, &size) != NXVIDEO_SUCCESS) break;    /* cut short */
        data = pos + 8;
        end = data + size;
        if (id == TAG_LIST && size >= 4) {
            uint8_t lt[4];
            if (nxv_io_read_at(&c->d->io, data, lt, 4) != NXVIDEO_SUCCESS) break;
            if (nxv_rl32(lt) == TAG_HDRL && !c->hdrl) {
                uint64_t want = end > riff_end ? riff_end - data : size;
                err = read_blob(c, data, want, &c->hdrl, &c->hdrl_len);
                if (err != NXVIDEO_SUCCESS) return err;
            } else if (nxv_rl32(lt) == TAG_MOVI && !c->have_movi) {
                c->have_movi = 1;
                c->movi_pos = data;
                c->movi_end = end > riff_end ? riff_end : end;
            }
        } else if (id == TAG_IDX1 && !c->have_idx1) {
            uint64_t want = end > riff_end ? riff_end - data : size;
            err = read_blob(c, data, want, &c->idx1, &c->idx1_len);
            if (err != NXVIDEO_SUCCESS) return err;
            c->have_idx1 = 1;
            c->idx1_len -= c->idx1_len % 16;
        }
        pos = end + (size & 1);
    }
    if (!c->hdrl) return NXVIDEO_ERROR_FORMAT;
    if (!c->have_movi) return NXVIDEO_ERROR_FORMAT;

    /* OpenDML continuation RIFFs. A file of unknown size stops at the
     * first read that fails. */
    pos = next_riff;
    while (c->next < AVI_MAX_EXT_MOVI) {
        uint64_t xend, q;
        if (c->fsize >= 0 && pos + 12 > (uint64_t)c->fsize) break;
        if (nxv_io_read_at(&c->d->io, pos, h, 12) != NXVIDEO_SUCCESS) break;
        riff_size = nxv_rl32(h + 4);
        if (nxv_rl32(h) != TAG_RIFF || nxv_rl32(h + 8) != TAG_AVIX || riff_size < 4) break;
        xend = pos + 8 + riff_size;
        if (c->fsize >= 0 && xend > (uint64_t)c->fsize) xend = (uint64_t)c->fsize;
        q = pos + 12;
        while (q + 8 <= xend && c->next < AVI_MAX_EXT_MOVI) {
            uint32_t id, size;
            uint8_t lt[4];
            if (read_hdr(c, q, &id, &size) != NXVIDEO_SUCCESS) break;
            if (id == TAG_LIST && size >= 4 &&
                nxv_io_read_at(&c->d->io, q + 8, lt, 4) == NXVIDEO_SUCCESS && nxv_rl32(lt) == TAG_MOVI) {
                uint64_t e = q + 8 + (uint64_t)size;
                c->ext_pos[c->next] = q + 8;
                c->ext_end[c->next] = e > xend ? xend : e;
                c->next++;
            }
            q += 8 + (uint64_t)size + (size & 1);
        }
        pos += 8 + (uint64_t)riff_size + (riff_size & 1);
    }
    return NXVIDEO_SUCCESS;
}

/* ---- index sources ---- */

/* Walk the chunks of one movi list. list_pos: offset of its 'movi' type. */
static nxvideo_error_t scan_movi(avi_ctx_t *c, uint64_t list_pos, uint64_t end) {
    uint64_t pos = list_pos + 4;
    nxvideo_error_t err;

    while (pos + 8 <= end) {
        uint32_t id, size;
        uint64_t data;
        int no;
        if (c->scan_budget == 0) return NXVIDEO_ERROR_LIMIT;
        c->scan_budget--;
        if (read_hdr(c, pos, &id, &size) != NXVIDEO_SUCCESS) break;    /* cut short */
        data = pos + 8;
        if (id == TAG_LIST && size >= 4) {
            uint8_t lt[4];
            if (nxv_io_read_at(&c->d->io, data, lt, 4) != NXVIDEO_SUCCESS) break;
            if (nxv_rl32(lt) == TAG_REC) { pos = data + 4; continue; }  /* step into 'rec ' */
        }
        if (size > end - data) break;   /* the last chunk is cut short: dropped */
        no = chunk_stream(id);
        if (no >= 0 && c->map[no] >= 0 && !chunk_is_palette(id)) {
            err = add_chunk(c, c->map[no], data, size, -1);
            if (err != NXVIDEO_SUCCESS) return err;
        }
        pos = data + size + (size & 1);
    }
    return NXVIDEO_SUCCESS;
}

static nxvideo_error_t scan_ext(avi_ctx_t *c) {
    for (int i = 0; i < c->next; i++) {
        nxvideo_error_t err = scan_movi(c, c->ext_pos[i], c->ext_end[i]);
        if (err != NXVIDEO_SUCCESS) return err;
    }
    return NXVIDEO_SUCCESS;
}

/* idx1 chunk offsets are relative to the 'movi' list type in most files
 * and absolute in some: the first entry decides, by checking which reading
 * finds that entry's chunk header. */
static uint64_t idx1_base(avi_ctx_t *c) {
    const uint64_t cand[2] = { c->movi_pos, 0 };
    for (size_t i = 0; i + 16 <= c->idx1_len; i += 16) {
        const uint8_t *e = c->idx1 + i;
        uint32_t ckid = nxv_rl32(e), off = nxv_rl32(e + 8), len = nxv_rl32(e + 12);
        if (chunk_stream(ckid) < 0) continue;
        for (int k = 0; k < 2; k++) {
            uint32_t id, size;
            if (read_hdr(c, cand[k] + off, &id, &size) == NXVIDEO_SUCCESS && id == ckid && size == len)
                return cand[k];
        }
        break;
    }
    return c->movi_pos;
}

static nxvideo_error_t use_idx1(avi_ctx_t *c) {
    uint64_t base = idx1_base(c);
    nxvideo_error_t err;
    for (size_t i = 0; i + 16 <= c->idx1_len; i += 16) {
        const uint8_t *e = c->idx1 + i;
        uint32_t ckid = nxv_rl32(e), flags = nxv_rl32(e + 4), off = nxv_rl32(e + 8), len = nxv_rl32(e + 12);
        int no = chunk_stream(ckid);
        if (no < 0 || c->map[no] < 0 || chunk_is_palette(ckid)) continue;
        /* base < 2^33, off < 2^32: no overflow */
        err = add_chunk(c, c->map[no], base + off + 8, len, (flags & AVI_KEYFRAME) ? 1 : 0);
        if (err != NXVIDEO_SUCCESS) return err;
    }
    return NXVIDEO_SUCCESS;
}

/* An AVISTDINDEX (bIndexType 1) of track ti, p/n its chunk contents. */
static nxvideo_error_t parse_std_index(avi_ctx_t *c, int ti, const uint8_t *p, size_t n) {
    uint32_t longs, count, stride;
    uint64_t base;
    int no;
    nxvideo_error_t err;

    if (n < 24) return NXVIDEO_ERROR_FORMAT;
    longs = nxv_rl16(p);
    count = nxv_rl32(p + 4);
    if (p[3] != 1 || longs < 2) return NXVIDEO_ERROR_FORMAT;
    no = chunk_stream(nxv_rl32(p + 8));
    if (no != (int)c->trk[ti].stream_no) return NXVIDEO_ERROR_FORMAT;
    stride = longs * 4;
    if ((uint64_t)count * stride > n - 24) return NXVIDEO_ERROR_FORMAT;
    base = rl64(p + 12);
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = p + 24 + (size_t)i * stride;
        uint32_t off = nxv_rl32(e), size = nxv_rl32(e + 4);
        if (base > UINT64_MAX - off) return NXVIDEO_ERROR_FORMAT;
        err = add_chunk(c, ti, base + off, size & ~AVI_STD_NOT_KEY, (size & AVI_STD_NOT_KEY) ? 0 : 1);
        if (err != NXVIDEO_SUCCESS) return err;
    }
    return NXVIDEO_SUCCESS;
}

/* The strl 'indx' of track ti: a super index (bIndexType 0) whose entries
 * point at 'ix##' chunks, or (rarely) a standard index kept inline. */
static nxvideo_error_t parse_super_index(avi_ctx_t *c, int ti) {
    const uint8_t *p = c->trk[ti].indx;
    size_t n = c->trk[ti].indx_len;
    uint32_t count;
    nxvideo_error_t err;

    if (!p || n < 24) return NXVIDEO_ERROR_FORMAT;
    if (p[3] == 1) return parse_std_index(c, ti, p, n);
    if (p[3] != 0 || nxv_rl16(p) != 4) return NXVIDEO_ERROR_FORMAT;
    count = nxv_rl32(p + 4);
    if ((uint64_t)count * 16 > n - 24) return NXVIDEO_ERROR_FORMAT;

    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = p + 24 + (size_t)i * 16;
        uint64_t off = rl64(e);
        uint32_t id, size, n2, stride;
        uint8_t h[24];
        uint64_t need;

        if (off > UINT64_MAX - 8 - 24) return NXVIDEO_ERROR_FORMAT;
        err = read_hdr(c, off, &id, &size);
        if (err != NXVIDEO_SUCCESS) return err;
        if ((uint8_t)id != 'i' || (uint8_t)(id >> 8) != 'x' || size < 24) return NXVIDEO_ERROR_FORMAT;
        err = nxv_io_read_at(&c->d->io, off + 8, h, 24);
        if (err != NXVIDEO_SUCCESS) return err;
        n2 = nxv_rl32(h + 4);
        stride = nxv_rl16(h) * 4u;
        if (stride < 8 || h[3] != 1) return NXVIDEO_ERROR_FORMAT;
        if (n2 > NXVIDEO_MAX_INDEX_ENTRIES) return NXVIDEO_ERROR_LIMIT;
        /* read only the entries in use, not a padded chunk */
        need = 24 + (uint64_t)n2 * stride;
        if (need > size) return NXVIDEO_ERROR_FORMAT;
        if (need > NXVIDEO_MAX_HEADER_SIZE) return NXVIDEO_ERROR_LIMIT;
        if (need > c->ixcap) {
            uint8_t *nb = (uint8_t *)realloc(c->ixbuf, (size_t)need);
            if (!nb) return NXVIDEO_ERROR_NO_MEMORY;
            c->ixbuf = nb;
            c->ixcap = (size_t)need;
        }
        err = nxv_io_read_at(&c->d->io, off + 8, c->ixbuf, (size_t)need);
        if (err != NXVIDEO_SUCCESS) return err;
        err = parse_std_index(c, ti, c->ixbuf, (size_t)need);
        if (err != NXVIDEO_SUCCESS) return err;
    }
    return NXVIDEO_SUCCESS;
}

static nxvideo_error_t build_index(avi_ctx_t *c) {
    struct nxvideo_demuxer *d = c->d;
    nxvideo_error_t err;
    int odml = d->ntracks > 0;

    for (int i = 0; i < d->ntracks; i++)
        if (!c->trk[i].indx) odml = 0;
    if (odml) {
        for (int i = 0; i < d->ntracks && odml; i++) {
            err = parse_super_index(c, i);
            if (err == NXVIDEO_ERROR_LIMIT || err == NXVIDEO_ERROR_NO_MEMORY) return err;
            if (err != NXVIDEO_SUCCESS) odml = 0;   /* damaged: use idx1 or a scan */
        }
        if (odml) return NXVIDEO_SUCCESS;
        reset_samples(c);
    }

    if (c->have_idx1) {
        err = use_idx1(c);
        if (err != NXVIDEO_SUCCESS) return err;
        if (total_samples(c) > 0) return scan_ext(c);    /* idx1 covers only the first RIFF */
        reset_samples(c);
    }

    err = scan_movi(c, c->movi_pos, c->movi_end);
    if (err != NXVIDEO_SUCCESS) return err;
    return scan_ext(c);
}

/* ---- format entry points ---- */

static int avi_probe(const uint8_t *head, size_t len) {
    if (!head || len < 12) return 0;
    if (nxv_rl32(head) != TAG_RIFF || nxv_rl32(head + 8) != TAG_AVI) return 0;
    return 100;
}

static nxvideo_error_t avi_open(struct nxvideo_demuxer *d) {
    avi_ctx_t *c;
    nxvideo_error_t err;

    if (!d) return NXVIDEO_ERROR_INVALID;
    c = (avi_ctx_t *)calloc(1, sizeof *c);
    if (!c) return NXVIDEO_ERROR_NO_MEMORY;
    c->d = d;
    c->fsize = d->io.size;
    for (int i = 0; i < AVI_MAX_STRL; i++) c->map[i] = -1;
    /* A scan reads one chunk header per sample, plus room for padding,
     * JUNK and index chunks between them. */
    c->scan_budget = (uint64_t)NXVIDEO_MAX_INDEX_ENTRIES * 4u;

    err = parse_riffs(c);
    if (err == NXVIDEO_SUCCESS) err = parse_hdrl(c);
    if (err == NXVIDEO_SUCCESS && d->ntracks == 0) err = NXVIDEO_ERROR_FORMAT;
    if (err == NXVIDEO_SUCCESS) err = build_index(c);
    if (err == NXVIDEO_SUCCESS) {
        /* A video stream with no keyframe in its index (a broken muxer)
         * can still be decoded from the start. */
        for (int i = 0; i < d->ntracks; i++) {
            nxv_track_t *t = &d->tracks[i];
            int any = 0;
            for (uint32_t k = 0; k < t->count && !any; k++) any = (t->samples[k].flags & NXV_SAMPLE_KEY) != 0;
            if (!any && t->count > 0) t->samples[0].flags |= NXV_SAMPLE_KEY;
        }
        d->container = "avi";
    }
    free(c->hdrl);
    free(c->idx1);
    free(c->ixbuf);
    free(c);
    return err;
}

const nxv_format_t nxv_format_avi = { "avi", avi_probe, avi_open };
