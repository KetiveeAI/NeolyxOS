/*
 * NXAudio - MPEG audio Layer III decoder (MPEG-1, MPEG-2 and MPEG-2.5)
 *
 * Written from ISO/IEC 11172-3 and ISO/IEC 13818-3. One frame goes through
 * these steps:
 *
 *   header and side information
 *   bit reservoir: the frame's main data may start in earlier frames
 *   scalefactors, Huffman-coded spectrum (big values and count1 regions)
 *   requantisation (|v|^(4/3), global gain, scalefactors, subblock gain)
 *   stereo: mid/side and intensity
 *   short blocks: reorder; long blocks: alias reduction
 *   IMDCT (36 or 3 x 12 points), window, overlap-add, frequency inversion
 *   polyphase synthesis filterbank (32 subbands, 512-tap window)
 *
 * The transforms are written as the plain sums of the standard, with the
 * cosine tables computed at create time. No fast DCT: clarity first.
 *
 * Not decoded (the frame fails with NXAUDIO_ERROR_UNSUPPORTED): Layer I and
 * II, free-format streams, mixed blocks at 8 kHz, mixed blocks combined
 * with intensity stereo. The optional CRC-16 of a frame is skipped, not
 * checked.
 *
 * The second half of the file is the stream decoder behind
 * nxaudio_decoder_open(): ID3v2 skipping, frame sync, the Xing / Info / VBRI
 * frame, encoder delay and padding, and seeking.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <math.h>
#include "nxa_internal.h"
#include "mp3_tables.h"

#define MP3_PI          3.14159265358979323846
#define MAIN_KEEP       511                     /* the largest main_data_begin */
#define MAIN_PAD        16                      /* zero bytes after the main data */
#define MAIN_BUF        (MAIN_KEEP + NXAUDIO_MP3_MAX_FRAME_BYTES + MAIN_PAD)
#define MAX_LINBITS_VAL 8206                    /* 15 + (2^13 - 1) */
#define PREROLL_FRAMES  10                      /* frames decoded and dropped before a seek target */
#define INDEX_STEP      16

/* ============ Frame header ============ */
typedef struct {
    int version;        /* 0: MPEG-1, 1: MPEG-2, 2: MPEG-2.5 */
    int layer;          /* 1, 2, 3 */
    int crc;            /* 1: 16 bits of CRC follow the header */
    int bitrate;        /* bits per second; 0: free format */
    int sr_index;       /* row of the band tables, 0 .. 8 */
    int sample_rate;
    int mode;           /* 0 stereo, 1 joint stereo, 2 dual channel, 3 mono */
    int mode_ext;
    int channels;
    int frame_bytes;    /* 0 for free format */
    int samples;        /* per channel */
    int side_bytes;
} mp3_hdr_t;

/* 0, or NXAUDIO_ERROR_FORMAT when the four bytes are no MPEG audio header. */
static int mp3_hdr_parse(const uint8_t *b, mp3_hdr_t *h) {
    static const uint16_t br_v1[3][15] = {
        { 0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448 },    /* Layer I */
        { 0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384 },       /* Layer II */
        { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320 },        /* Layer III */
    };
    static const uint16_t br_v2[2][15] = {
        { 0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256 },       /* Layer I */
        { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160 },            /* Layer II and III */
    };
    static const int rates[3] = { 44100, 48000, 32000 };
    int ver = (b[1] >> 3) & 3, lay = (b[1] >> 1) & 3, bri = b[2] >> 4, sri = (b[2] >> 2) & 3;

    if (b[0] != 0xFF || (b[1] & 0xE0) != 0xE0) return NXAUDIO_ERROR_FORMAT;
    if (ver == 1 || lay == 0 || bri == 15 || sri == 3 || (b[3] & 3) == 2) return NXAUDIO_ERROR_FORMAT;
    h->version = (ver == 3) ? 0 : (ver == 2) ? 1 : 2;
    h->layer = 4 - lay;
    h->crc = !(b[1] & 1);
    h->sr_index = h->version * 3 + sri;
    h->sample_rate = rates[sri] >> h->version;
    h->mode = b[3] >> 6;
    h->mode_ext = (b[3] >> 4) & 3;
    h->channels = h->mode == 3 ? 1 : 2;
    if (h->version == 0) h->bitrate = br_v1[h->layer - 1][bri] * 1000;
    else h->bitrate = br_v2[h->layer == 1 ? 0 : 1][bri] * 1000;
    {
        const int pad = (b[2] >> 1) & 1;
        if (h->layer == 1) {
            h->samples = 384;
            h->frame_bytes = (12 * h->bitrate / h->sample_rate + pad) * 4;
        } else if (h->layer == 2 || h->version == 0) {
            h->samples = 1152;
            h->frame_bytes = 144 * h->bitrate / h->sample_rate + pad;
        } else {
            h->samples = 576;
            h->frame_bytes = 72 * h->bitrate / h->sample_rate + pad;
        }
    }
    if (h->version == 0) h->side_bytes = h->channels == 1 ? 17 : 32;
    else h->side_bytes = h->channels == 1 ? 9 : 17;
    if (h->bitrate == 0) h->frame_bytes = 0;
    else if (h->layer == 3 && h->frame_bytes < 4 + h->crc * 2 + h->side_bytes) return NXAUDIO_ERROR_FORMAT;
    return 0;
}

static void mp3_fill_info(const mp3_hdr_t *h, nxaudio_mp3_frame_info_t *info) {
    info->sample_rate = (uint32_t)h->sample_rate;
    info->channels = (uint32_t)h->channels;
    info->samples = (uint32_t)h->samples;
    info->frame_bytes = (uint32_t)h->frame_bytes;
    info->bitrate = (uint32_t)h->bitrate;
    info->version = h->version == 0 ? 1u : h->version == 1 ? 2u : 25u;
}

nxaudio_error_t nxaudio_mp3_parse_header(const uint8_t *data, size_t size, nxaudio_mp3_frame_info_t *info) {
    mp3_hdr_t h;
    if (!data || !info) return NXAUDIO_ERROR_INVALID;
    memset(info, 0, sizeof *info);
    if (size < 4 || mp3_hdr_parse(data, &h) != 0) return NXAUDIO_ERROR_FORMAT;
    mp3_fill_info(&h, info);
    if (h.layer != 3 || h.bitrate == 0) return NXAUDIO_ERROR_UNSUPPORTED;
    return NXAUDIO_SUCCESS;
}

/* ============ Decoder state ============ */
typedef struct {
    int part2_3_length, big_values, global_gain, scalefac_compress;
    int window_switching, block_type, mixed;
    int table_select[3], subblock_gain[3];
    int region0_count, region1_count;
    int preflag, scalefac_scale, count1table_select;
} mp3_gr_t;

/* One scalefactor band of a granule, in the order of the bitstream. */
typedef struct {
    uint16_t start, width;
    uint8_t  sfb, win;      /* win 3: a long band */
} mp3_band_t;

struct nxaudio_mp3 {
    /* Huffman trees: child index, 0 for "no such code", or -(value + 1). */
    int16_t  hnode[MP3_NUM_TREES][256][2];
    int16_t  qnode[16][2];

    float    pow43[MAX_LINBITS_VAL + 1];
    float    imdct_long[3][36][18];     /* window types 0, 1 (start), 3 (stop), window included */
    float    imdct_short[12][6];
    float    synth_cos[64][32];
    float    synth_win[512];
    float    alias_cs[8], alias_ca[8];

    /* bit reservoir */
    uint8_t  main[MAIN_BUF];
    int      main_len;

    /* per channel, kept between granules and frames */
    int      scf_l[2][23];
    int      scf_s[2][14][3];
    int      scf_l_max[23];             /* MPEG-2 intensity: the "not intensity" value per band */
    int      scf_s_max[14][3];
    float    overlap[2][32][18];
    float    synth_v[2][1024];
    int      synth_off[2];

    /* work space of one granule */
    int16_t  is[576];
    float    xr[2][576];
    float    tmp[576];
    int      nz[2];                     /* lines of xr[ch] that can be non-zero */
};

/* Put one code into a tree. Returns 0, or -1 when the table is not a prefix
 * code (cannot happen with the tables in mp3_tables.h). */
static int tree_add(int16_t (*node)[2], int *count, int max_nodes, uint32_t code, int len, int value) {
    int at = 0;
    for (int b = len - 1; b >= 0; b--) {
        int bit = (int)((code >> b) & 1);
        if (b == 0) {
            if (node[at][bit] != 0) return -1;
            node[at][bit] = (int16_t)(-(value + 1));
        } else {
            if (node[at][bit] < 0) return -1;
            if (node[at][bit] == 0) {
                if (*count >= max_nodes) return -1;
                node[at][bit] = (int16_t)(*count);
                (*count)++;
            }
            at = node[at][bit];
        }
    }
    return 0;
}

void nxaudio_mp3_reset(nxaudio_mp3_t *m) {
    if (!m) return;
    m->main_len = 0;
    memset(m->scf_l, 0, sizeof m->scf_l);
    memset(m->scf_s, 0, sizeof m->scf_s);
    memset(m->overlap, 0, sizeof m->overlap);
    memset(m->synth_v, 0, sizeof m->synth_v);
    m->synth_off[0] = m->synth_off[1] = 0;
}

nxaudio_error_t nxaudio_mp3_create(nxaudio_mp3_t **out) {
    static const double alias_c[8] = { -0.6, -0.535, -0.33, -0.185, -0.095, -0.041, -0.0142, -0.0037 };
    nxaudio_mp3_t *m;
    if (!out) return NXAUDIO_ERROR_INVALID;
    *out = NULL;
    m = (nxaudio_mp3_t *)nxa_calloc(1, sizeof *m);
    if (!m) return NXAUDIO_ERROR_NO_MEMORY;

    for (int t = 0; t < MP3_NUM_TREES; t++) {
        const mp3_hufftab_t *ht = &mp3_hufftabs[t];
        int count = 1;
        for (int x = 0; x < ht->n; x++)
            for (int y = 0; y < ht->n; y++) {
                int i = x * ht->n + y;
                if (tree_add(m->hnode[t], &count, 256, ht->code[i], ht->len[i], (x << 4) | y) != 0) {
                    nxa_free(m);
                    return NXAUDIO_ERROR_INIT;
                }
            }
    }
    {
        int count = 1;
        for (int i = 0; i < 16; i++)
            if (tree_add(m->qnode, &count, 16, mp3_hcod_quad_a[i], mp3_hlen_quad_a[i], i) != 0) {
                nxa_free(m);
                return NXAUDIO_ERROR_INIT;
            }
    }

    for (int i = 0; i <= MAX_LINBITS_VAL; i++) m->pow43[i] = (float)pow((double)i, 4.0 / 3.0);

    /* IMDCT of 36 points: x[i] = sum X[k] cos(pi/72 (2i + 1 + 18)(2k + 1)),
     * multiplied by the window of the block type. */
    for (int wt = 0; wt < 3; wt++)
        for (int i = 0; i < 36; i++) {
            double w;
            if (wt == 0) w = sin(MP3_PI / 36.0 * (i + 0.5));
            else if (wt == 1) w = i < 18 ? sin(MP3_PI / 36.0 * (i + 0.5)) : i < 24 ? 1.0
                                : i < 30 ? sin(MP3_PI / 12.0 * (i - 18 + 0.5)) : 0.0;
            else w = i < 6 ? 0.0 : i < 12 ? sin(MP3_PI / 12.0 * (i - 6 + 0.5)) : i < 18 ? 1.0
                   : sin(MP3_PI / 36.0 * (i + 0.5));
            for (int k = 0; k < 18; k++)
                m->imdct_long[wt][i][k] = (float)(w * cos(MP3_PI / 72.0 * (2 * i + 1 + 18) * (2 * k + 1)));
        }
    for (int i = 0; i < 12; i++)
        for (int k = 0; k < 6; k++)
            m->imdct_short[i][k] = (float)(sin(MP3_PI / 12.0 * (i + 0.5)) *
                                           cos(MP3_PI / 24.0 * (2 * i + 1 + 6) * (2 * k + 1)));

    for (int i = 0; i < 64; i++)
        for (int k = 0; k < 32; k++)
            m->synth_cos[i][k] = (float)cos((16 + i) * (2 * k + 1) * MP3_PI / 64.0);
    for (int i = 0; i < 512; i++) {
        double h = (double)mp3_window_half[i <= 256 ? i : 512 - i] / 65536.0;
        m->synth_win[i] = (float)(((i >> 6) & 1) ? -h : h);
    }
    for (int i = 0; i < 8; i++) {
        double d = sqrt(1.0 + alias_c[i] * alias_c[i]);
        m->alias_cs[i] = (float)(1.0 / d);
        m->alias_ca[i] = (float)(alias_c[i] / d);
    }
    nxaudio_mp3_reset(m);
    *out = m;
    return NXAUDIO_SUCCESS;
}

void nxaudio_mp3_destroy(nxaudio_mp3_t *m) {
    nxa_free(m);
}

/* ============ Bit reader over a byte array ============
 * The array must have 4 readable bytes after any position that is read;
 * callers compare pos with their limit after reading. */
typedef struct {
    const uint8_t *p;
    uint32_t pos;       /* bits */
} bs_t;

/* n = 0 .. 24 */
static inline uint32_t bs_get(bs_t *b, int n) {
    const uint8_t *p = b->p + (b->pos >> 3);
    uint32_t v = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
    if (n == 0) return 0;
    v = (v << (b->pos & 7)) >> (32 - n);
    b->pos += (uint32_t)n;
    return v;
}

static inline uint32_t bs_bit(bs_t *b) {
    uint32_t v = (b->p[b->pos >> 3] >> (7 - (b->pos & 7))) & 1u;
    b->pos++;
    return v;
}

/* ============ Side information ============ */
static int read_side_info(const mp3_hdr_t *h, const uint8_t *p, int *main_data_begin, int scfsi[2], mp3_gr_t gr[2][2]) {
    bs_t b = { p, 0 };
    const int ngr = h->version == 0 ? 2 : 1;
    if (h->version == 0) {
        *main_data_begin = (int)bs_get(&b, 9);
        bs_get(&b, h->channels == 1 ? 5 : 3);
        for (int c = 0; c < h->channels; c++) scfsi[c] = (int)bs_get(&b, 4);
    } else {
        *main_data_begin = (int)bs_get(&b, 8);
        bs_get(&b, h->channels == 1 ? 1 : 2);
        scfsi[0] = scfsi[1] = 0;
    }
    for (int g = 0; g < ngr; g++) {
        for (int c = 0; c < h->channels; c++) {
            mp3_gr_t *r = &gr[g][c];
            r->part2_3_length = (int)bs_get(&b, 12);
            r->big_values = (int)bs_get(&b, 9);
            r->global_gain = (int)bs_get(&b, 8);
            r->scalefac_compress = (int)bs_get(&b, h->version == 0 ? 4 : 9);
            r->window_switching = (int)bs_get(&b, 1);
            r->mixed = 0;
            r->subblock_gain[0] = r->subblock_gain[1] = r->subblock_gain[2] = 0;
            if (r->window_switching) {
                r->block_type = (int)bs_get(&b, 2);
                r->mixed = (int)bs_get(&b, 1);
                r->table_select[0] = (int)bs_get(&b, 5);
                r->table_select[1] = (int)bs_get(&b, 5);
                r->table_select[2] = 0;
                for (int w = 0; w < 3; w++) r->subblock_gain[w] = (int)bs_get(&b, 3);
                r->region0_count = r->region1_count = 0;    /* implicit, see huffman_decode */
                if (r->block_type == 0) return NXAUDIO_ERROR_CORRUPT;
            } else {
                r->block_type = 0;
                for (int i = 0; i < 3; i++) r->table_select[i] = (int)bs_get(&b, 5);
                r->region0_count = (int)bs_get(&b, 4);
                r->region1_count = (int)bs_get(&b, 3);
            }
            r->preflag = h->version == 0 ? (int)bs_get(&b, 1) : 0;
            r->scalefac_scale = (int)bs_get(&b, 1);
            r->count1table_select = (int)bs_get(&b, 1);
            if (r->big_values > 288) return NXAUDIO_ERROR_CORRUPT;
        }
    }
    return 0;
}

/* ============ Scalefactors ============ */
static void read_scalefactors_v1(nxaudio_mp3_t *m, bs_t *b, const mp3_gr_t *r, int ch, int granule, int scfsi) {
    static const uint8_t slen1[16] = { 0, 0, 0, 0, 3, 1, 1, 1, 2, 2, 2, 3, 3, 3, 4, 4 };
    static const uint8_t slen2[16] = { 0, 1, 2, 3, 0, 1, 2, 3, 1, 2, 3, 1, 2, 3, 2, 3 };
    const int s1 = slen1[r->scalefac_compress], s2 = slen2[r->scalefac_compress];
    if (r->block_type == 2) {
        int first = 0;
        if (r->mixed) {
            for (int sfb = 0; sfb < 8; sfb++) m->scf_l[ch][sfb] = (int)bs_get(b, s1);
            first = 3;
        }
        for (int sfb = first; sfb < 6; sfb++)
            for (int w = 0; w < 3; w++) m->scf_s[ch][sfb][w] = (int)bs_get(b, s1);
        for (int sfb = 6; sfb < 12; sfb++)
            for (int w = 0; w < 3; w++) m->scf_s[ch][sfb][w] = (int)bs_get(b, s2);
        for (int w = 0; w < 3; w++) m->scf_s[ch][12][w] = m->scf_s[ch][13][w] = 0;
    } else {
        static const uint8_t group_end[4] = { 6, 11, 16, 21 };
        int sfb = 0;
        for (int k = 0; k < 4; k++) {
            /* In the second granule a group can be shared with the first. */
            if (granule == 0 || !(scfsi & (8 >> k))) {
                for (; sfb < group_end[k]; sfb++) m->scf_l[ch][sfb] = (int)bs_get(b, k < 2 ? s1 : s2);
            } else {
                sfb = group_end[k];
            }
        }
        m->scf_l[ch][21] = m->scf_l[ch][22] = 0;
    }
}

/* MPEG-2 / 2.5. Returns the preflag. is_right: the right channel of a frame
 * with intensity stereo, whose scalefactors are intensity positions. */
static int read_scalefactors_v2(nxaudio_mp3_t *m, bs_t *b, const mp3_gr_t *r, int ch, int is_right) {
    static const uint8_t nr_of_sfb[6][3][4] = {
        { { 6, 5, 5, 5 },   { 9, 9, 9, 9 },    { 6, 9, 9, 9 } },
        { { 6, 5, 7, 3 },   { 9, 9, 12, 6 },   { 6, 9, 12, 6 } },
        { { 11, 10, 0, 0 }, { 18, 18, 0, 0 },  { 15, 18, 0, 0 } },
        { { 7, 7, 7, 0 },   { 12, 12, 12, 0 }, { 6, 15, 12, 0 } },
        { { 6, 6, 6, 3 },   { 12, 9, 9, 6 },   { 6, 12, 9, 6 } },
        { { 8, 8, 5, 0 },   { 15, 12, 9, 0 },  { 6, 18, 9, 0 } },
    };
    int sfc = r->scalefac_compress, slen[4], tab, preflag = 0, n = 0;
    int buf[40], maxv[40];
    const int blk = r->block_type == 2 ? (r->mixed ? 2 : 1) : 0;

    if (!is_right) {
        if (sfc < 400) {
            slen[0] = (sfc >> 4) / 5; slen[1] = (sfc >> 4) % 5; slen[2] = (sfc % 16) >> 2; slen[3] = sfc % 4;
            tab = 0;
        } else if (sfc < 500) {
            sfc -= 400;
            slen[0] = (sfc >> 2) / 5; slen[1] = (sfc >> 2) % 5; slen[2] = sfc % 4; slen[3] = 0;
            tab = 1;
        } else {
            sfc -= 500;
            slen[0] = sfc / 3; slen[1] = sfc % 3; slen[2] = 0; slen[3] = 0;
            tab = 2;
            preflag = 1;
        }
    } else {
        sfc >>= 1;
        if (sfc < 180) {
            slen[0] = sfc / 36; slen[1] = (sfc % 36) / 6; slen[2] = (sfc % 36) % 6; slen[3] = 0;
            tab = 3;
        } else if (sfc < 244) {
            sfc -= 180;
            slen[0] = (sfc % 64) >> 4; slen[1] = (sfc % 16) >> 2; slen[2] = sfc % 4; slen[3] = 0;
            tab = 4;
        } else {
            sfc -= 244;
            slen[0] = sfc / 3; slen[1] = sfc % 3; slen[2] = 0; slen[3] = 0;
            tab = 5;
        }
    }
    memset(buf, 0, sizeof buf);
    memset(maxv, 0, sizeof maxv);
    for (int k = 0; k < 4; k++)
        for (int j = 0; j < nr_of_sfb[tab][blk][k] && n < 40; j++, n++) {
            buf[n] = (int)bs_get(b, slen[k]);
            maxv[n] = (1 << slen[k]) - 1;
        }

    if (blk == 0) {
        for (int i = 0; i < 21; i++) { m->scf_l[ch][i] = buf[i]; if (is_right) m->scf_l_max[i] = maxv[i]; }
        m->scf_l[ch][21] = m->scf_l[ch][22] = 0;
    } else {
        const int first = blk == 2 ? 3 : 0, base = blk == 2 ? 6 : 0;
        if (blk == 2) for (int i = 0; i < 6; i++) { m->scf_l[ch][i] = buf[i]; if (is_right) m->scf_l_max[i] = maxv[i]; }
        for (int sfb = first; sfb < 12; sfb++)
            for (int w = 0; w < 3; w++) {
                int i = base + (sfb - first) * 3 + w;
                m->scf_s[ch][sfb][w] = buf[i];
                if (is_right) m->scf_s_max[sfb][w] = maxv[i];
            }
        for (int w = 0; w < 3; w++) m->scf_s[ch][12][w] = m->scf_s[ch][13][w] = 0;
    }
    return preflag;
}

/* ============ Huffman-coded spectrum ============
 * Fills m->is[0 .. 575]. Returns the number of lines decoded (the rest is
 * zero) or a negative error. `end` is the bit where this granule's data
 * stops. */
static int huffman_decode(nxaudio_mp3_t *m, bs_t *b, uint32_t end, const mp3_hdr_t *h, const mp3_gr_t *r) {
    const uint16_t *lb = mp3_sfb_long[h->sr_index];
    int r1, r2, i = 0;
    const int bv = r->big_values * 2;

    /* Region boundaries. With window switching they are fixed: the first
     * region is three short bands (block type 2) or eight long bands. */
    if (r->window_switching) {
        r1 = r->block_type == 2 ? 3 * mp3_sfb_short[h->sr_index][3] : lb[8];
        r2 = 576;
    } else {
        int a = r->region0_count + 1, c = a + r->region1_count + 1;
        if (c > 22) c = 22;
        r1 = lb[a];
        r2 = lb[c];
    }
    if (r1 > bv) r1 = bv;
    if (r2 > bv) r2 = bv;

    while (i < bv) {
        const int region = i < r1 ? 0 : i < r2 ? 1 : 2;
        const int stop = region == 0 ? r1 : region == 1 ? r2 : bv;
        const int sel = r->table_select[region];
        const int tree = mp3_sel_tree[sel], linbits = mp3_sel_linbits[sel];
        if (tree == -2) return NXAUDIO_ERROR_CORRUPT;
        if (tree == -1) {
            for (; i < stop; i++) m->is[i] = 0;
            continue;
        }
        for (; i < stop; i += 2) {
            int node = 0, x, y;
            if (b->pos >= end) return NXAUDIO_ERROR_CORRUPT;
            for (;;) {
                int c = m->hnode[tree][node][bs_bit(b)];
                if (c < 0) { node = -c - 1; break; }
                if (c == 0) return NXAUDIO_ERROR_CORRUPT;
                node = c;
            }
            x = node >> 4;
            y = node & 15;
            if (x == 15 && linbits) x += (int)bs_get(b, linbits);
            if (x && bs_bit(b)) x = -x;
            if (y == 15 && linbits) y += (int)bs_get(b, linbits);
            if (y && bs_bit(b)) y = -y;
            m->is[i] = (int16_t)x;
            m->is[i + 1] = (int16_t)y;
        }
    }
    if (b->pos > end) return NXAUDIO_ERROR_CORRUPT;

    /* count1 region: quadruples of -1, 0, 1 up to the end of the data. */
    while (i <= 572 && b->pos < end) {
        int v;
        uint32_t mark = b->pos;
        if (r->count1table_select) {
            v = (int)(bs_get(b, 4) ^ 15u);
        } else {
            int node = 0;
            for (;;) {
                int c = m->qnode[node][bs_bit(b)];
                if (c < 0) { v = -c - 1; break; }
                if (c == 0) return NXAUDIO_ERROR_CORRUPT;
                node = c;
            }
        }
        for (int k = 0; k < 4; k++) {
            int s = (v >> (3 - k)) & 1;
            if (s && bs_bit(b)) s = -s;
            m->is[i + k] = (int16_t)s;
        }
        if (b->pos > end) {
            /* The last quadruple ran past the end: it is padding, not data. */
            b->pos = mark;
            break;
        }
        i += 4;
    }
    for (int k = i; k < 576; k++) m->is[k] = 0;
    return i;
}

/* The bands of a granule in bitstream order. Returns how many, or a
 * negative error. */
static int build_bands(const mp3_hdr_t *h, const mp3_gr_t *r, mp3_band_t bands[40]) {
    const uint16_t *lb = mp3_sfb_long[h->sr_index];
    const uint8_t *sb = mp3_sfb_short[h->sr_index];
    int n = 0, first_short = 0;
    if (r->block_type != 2 || r->mixed) {
        const int limit = r->block_type == 2 ? 36 : 576;
        /* Mixed blocks need a long band that ends at line 36 and a short
         * band that starts there. 8 kHz has neither. */
        for (int sfb = 0; sfb < 22 && lb[sfb] < limit; sfb++) {
            if (lb[sfb + 1] > limit) return NXAUDIO_ERROR_UNSUPPORTED;
            bands[n].start = lb[sfb];
            bands[n].width = (uint16_t)(lb[sfb + 1] - lb[sfb]);
            bands[n].sfb = (uint8_t)sfb;
            bands[n].win = 3;
            n++;
        }
        if (r->block_type != 2) return n;
        while (first_short < 13 && 3 * sb[first_short] < 36) first_short++;
        if (first_short >= 13 || 3 * sb[first_short] != 36) return NXAUDIO_ERROR_UNSUPPORTED;
    }
    for (int sfb = first_short; sfb < 13; sfb++) {
        const int width = sb[sfb + 1] - sb[sfb];
        for (int w = 0; w < 3; w++) {
            bands[n].start = (uint16_t)(3 * sb[sfb] + w * width);
            bands[n].width = (uint16_t)width;
            bands[n].sfb = (uint8_t)sfb;
            bands[n].win = (uint8_t)w;
            n++;
        }
    }
    return n;
}

/* xr = sign(is) * |is|^(4/3) * 2^(gain / 4) */
static void requantize(nxaudio_mp3_t *m, const mp3_gr_t *r, int ch, const mp3_band_t *bands, int nbands, int lines) {
    static const uint8_t pretab[22] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3, 3, 2, 0 };
    const int mult = r->scalefac_scale ? 4 : 2;
    float *xr = m->xr[ch];
    for (int k = 0; k < nbands; k++) {
        const mp3_band_t *bd = &bands[k];
        int e4, end = bd->start + bd->width;
        float gain;
        if (bd->start >= lines) {
            for (int i = bd->start; i < end; i++) xr[i] = 0.0f;
            continue;
        }
        if (bd->win == 3)
            e4 = r->global_gain - 210 - mult * (m->scf_l[ch][bd->sfb] + (r->preflag ? pretab[bd->sfb] : 0));
        else
            e4 = r->global_gain - 210 - 8 * r->subblock_gain[bd->win] - mult * m->scf_s[ch][bd->sfb][bd->win];
        gain = (float)pow(2.0, 0.25 * (double)e4);
        for (int i = bd->start; i < end; i++) {
            const int v = m->is[i];
            xr[i] = v >= 0 ? m->pow43[v] * gain : -m->pow43[-v] * gain;
        }
    }
}

/* ============ Stereo ============ */
static int stereo_process(nxaudio_mp3_t *m, const mp3_hdr_t *h, const mp3_gr_t *gr0, const mp3_gr_t *gr1,
                          const mp3_band_t *bands, int nbands) {
    const float isqrt2 = 0.70710678118654752f;
    const int ms = h->mode_ext & 2, intensity = h->mode_ext & 1;
    float *l = m->xr[0], *r = m->xr[1];
    int last[4] = { -1, -1, -1, -1 };   /* last band with a non-zero right line, per window (3: long) */

    if (!intensity) {
        if (ms) {
            const int n = m->nz[0] > m->nz[1] ? m->nz[0] : m->nz[1];
            for (int i = 0; i < n; i++) {
                const float a = l[i], b = r[i];
                l[i] = (a + b) * isqrt2;
                r[i] = (a - b) * isqrt2;
            }
            m->nz[0] = m->nz[1] = n;
        }
        return 0;
    }
    /* Intensity positions live in the right channel's scalefactors, so the
     * band layout is the right channel's. Mixed blocks are not handled. */
    if (gr1->mixed || gr0->mixed) return NXAUDIO_ERROR_UNSUPPORTED;
    (void)gr0;

    for (int k = 0; k < nbands; k++) {
        const mp3_band_t *bd = &bands[k];
        for (int i = bd->start; i < bd->start + bd->width; i++)
            if (r[i] != 0.0f) { last[bd->win] = k; break; }
    }
    for (int k = 0; k < nbands; k++) {
        const mp3_band_t *bd = &bands[k];
        const int end = bd->start + bd->width;
        int coded = 0;
        if (k > last[bd->win]) {
            int pos, illegal;
            if (bd->win == 3) {
                const int sfb = bd->sfb < 21 ? bd->sfb : 20;    /* the last band uses the one before */
                pos = m->scf_l[1][sfb];
                illegal = h->version == 0 ? pos >= 7 : pos == m->scf_l_max[sfb];
            } else {
                const int sfb = bd->sfb < 12 ? bd->sfb : 11;
                pos = m->scf_s[1][sfb][bd->win];
                illegal = h->version == 0 ? pos >= 7 : pos == m->scf_s_max[sfb][bd->win];
            }
            if (!illegal) {
                float kl, kr;
                if (h->version == 0) {
                    /* left / right = tan(pos * pi / 12) */
                    if (pos == 6) { kl = 1.0f; kr = 0.0f; }
                    else {
                        const double t = tan((double)pos * MP3_PI / 12.0);
                        kl = (float)(t / (1.0 + t));
                        kr = (float)(1.0 / (1.0 + t));
                    }
                } else {
                    /* steps of 2^(-1/4) or 2^(-1/2), alternating sides */
                    const double io = (gr1->scalefac_compress & 1) ? 0.70710678118654752 : 0.84089641525371454;
                    if (pos == 0) { kl = kr = 1.0f; }
                    else if (pos & 1) { kl = (float)pow(io, (double)((pos + 1) / 2)); kr = 1.0f; }
                    else { kl = 1.0f; kr = (float)pow(io, (double)(pos / 2)); }
                }
                for (int i = bd->start; i < end; i++) {
                    const float a = l[i];
                    l[i] = a * kl;
                    r[i] = a * kr;
                }
                coded = 1;
            }
        }
        if (!coded && ms) {
            for (int i = bd->start; i < end; i++) {
                const float a = l[i], b = r[i];
                l[i] = (a + b) * isqrt2;
                r[i] = (a - b) * isqrt2;
            }
        }
    }
    m->nz[0] = m->nz[1] = 576;
    return 0;
}

/* ============ Hybrid filterbank ============ */

/* Short blocks arrive band by band, window by window. Put the three
 * windows of each frequency line next to each other. */
static void reorder_short(nxaudio_mp3_t *m, const mp3_hdr_t *h, const mp3_gr_t *r, int ch) {
    const uint8_t *sb = mp3_sfb_short[h->sr_index];
    float *xr = m->xr[ch], *t = m->tmp;
    int first = 0;
    if (r->mixed) while (3 * sb[first] < 36) first++;
    for (int sfb = first; sfb < 13; sfb++) {
        const int start = 3 * sb[sfb], width = sb[sfb + 1] - sb[sfb];
        for (int w = 0; w < 3; w++)
            for (int i = 0; i < width; i++)
                t[start + 3 * i + w] = xr[start + w * width + i];
    }
    memcpy(xr + 3 * sb[first], t + 3 * sb[first], (size_t)(576 - 3 * sb[first]) * sizeof(float));
}

static void alias_reduce(nxaudio_mp3_t *m, int ch, int subbands) {
    float *xr = m->xr[ch];
    for (int sb = 1; sb < subbands; sb++)
        for (int i = 0; i < 8; i++) {
            const float lo = xr[18 * sb - 1 - i], hi = xr[18 * sb + i];
            xr[18 * sb - 1 - i] = lo * m->alias_cs[i] - hi * m->alias_ca[i];
            xr[18 * sb + i] = hi * m->alias_cs[i] + lo * m->alias_ca[i];
        }
}

/* IMDCT, window and overlap-add of all 32 subbands; then the frequency
 * inversion. xr[ch] goes in as 576 frequency lines and comes out as 18 time
 * samples for each subband. */
static void hybrid(nxaudio_mp3_t *m, const mp3_gr_t *r, int ch) {
    float *xr = m->xr[ch];
    for (int sb = 0; sb < 32; sb++) {
        float *x = xr + 18 * sb, *ov = m->overlap[ch][sb];
        float out[36];
        const int is_short = r->block_type == 2 && !(r->mixed && sb < 2);
        int any = 0;
        for (int k = 0; k < 18; k++) if (x[k] != 0.0f) { any = 1; break; }
        if (!any) {
            memcpy(x, ov, 18 * sizeof(float));
            memset(ov, 0, 18 * sizeof(float));
        } else {
            if (is_short) {
                memset(out, 0, sizeof out);
                for (int w = 0; w < 3; w++)
                    for (int i = 0; i < 12; i++) {
                        float s = 0.0f;
                        for (int k = 0; k < 6; k++) s += x[3 * k + w] * m->imdct_short[i][k];
                        out[6 + 6 * w + i] += s;
                    }
            } else {
                const int wt = (r->block_type == 2) ? 0 : r->block_type == 3 ? 2 : r->block_type;
                const float (*tab)[18] = m->imdct_long[wt];
                for (int i = 0; i < 36; i++) {
                    float s = 0.0f;
                    for (int k = 0; k < 18; k++) s += x[k] * tab[i][k];
                    out[i] = s;
                }
            }
            for (int i = 0; i < 18; i++) {
                x[i] = out[i] + ov[i];
                ov[i] = out[18 + i];
            }
        }
        if (sb & 1) for (int i = 1; i < 18; i += 2) x[i] = -x[i];
    }
}

/* One time slot: 32 subband samples in, 32 PCM samples out (to pcm[0],
 * pcm[step], ...). */
static void synth_slot(nxaudio_mp3_t *m, int ch, const float *s, float *pcm, int step) {
    float *v = m->synth_v[ch];
    int off = (m->synth_off[ch] - 64) & 1023;
    m->synth_off[ch] = off;
    for (int i = 0; i < 64; i++) {
        const float *c = m->synth_cos[i];
        float a = 0.0f;
        for (int k = 0; k < 32; k++) a += c[k] * s[k];
        v[(off + i) & 1023] = a;
    }
    for (int j = 0; j < 32; j++) {
        float a = 0.0f;
        for (int i = 0; i < 8; i++) {
            a += m->synth_win[64 * i + j] * v[(off + 128 * i + j) & 1023];
            a += m->synth_win[64 * i + 32 + j] * v[(off + 128 * i + 96 + j) & 1023];
        }
        pcm[j * step] = a;
    }
}

/* ============ One frame ============ */
int nxaudio_mp3_decode_frame(nxaudio_mp3_t *m, const uint8_t *data, size_t size, float *pcm,
                             nxaudio_mp3_frame_info_t *info) {
    mp3_hdr_t h;
    mp3_gr_t gr[2][2];
    mp3_band_t bands[2][40];
    int nbands[2] = { 0, 0 };
    int main_data_begin = 0, scfsi[2] = { 0, 0 }, ngr, keep, main_bytes, hdr_bytes, err;
    bs_t b;
    uint32_t bitpos, limit;

    if (info) memset(info, 0, sizeof *info);
    if (!m || !data || !pcm) return NXAUDIO_ERROR_INVALID;
    if (size < 4 || mp3_hdr_parse(data, &h) != 0) return NXAUDIO_ERROR_FORMAT;
    if (info) mp3_fill_info(&h, info);
    if (h.layer != 3 || h.bitrate == 0) return NXAUDIO_ERROR_UNSUPPORTED;
    if (size < (size_t)h.frame_bytes) { nxaudio_mp3_reset(m); return NXAUDIO_ERROR_CORRUPT; }

    hdr_bytes = 4 + h.crc * 2;
    memset(gr, 0, sizeof gr);
    err = read_side_info(&h, data + hdr_bytes, &main_data_begin, scfsi, gr);
    if (err != 0) { nxaudio_mp3_reset(m); return err; }
    ngr = h.version == 0 ? 2 : 1;

    /* Bit reservoir: keep the tail of the earlier main data, append this
     * frame's, and start main_data_begin bytes before the new part. */
    main_bytes = h.frame_bytes - hdr_bytes - h.side_bytes;
    keep = m->main_len < MAIN_KEEP ? m->main_len : MAIN_KEEP;
    memmove(m->main, m->main + m->main_len - keep, (size_t)keep);
    memcpy(m->main + keep, data + hdr_bytes + h.side_bytes, (size_t)main_bytes);
    m->main_len = keep + main_bytes;
    memset(m->main + m->main_len, 0, MAIN_PAD);
    if (main_data_begin > keep) return 0;      /* needs frames the decoder has not seen */

    b.p = m->main;
    bitpos = (uint32_t)(keep - main_data_begin) * 8u;
    limit = (uint32_t)m->main_len * 8u;

    for (int g = 0; g < ngr; g++) {
        for (int c = 0; c < h.channels; c++) {
            const mp3_gr_t *r = &gr[g][c];
            const uint32_t end = bitpos + (uint32_t)r->part2_3_length;
            int lines, preflag = r->preflag;
            if (end > limit) { nxaudio_mp3_reset(m); return NXAUDIO_ERROR_CORRUPT; }
            b.pos = bitpos;
            if (h.version == 0) read_scalefactors_v1(m, &b, r, c, g, scfsi[c]);
            else preflag = read_scalefactors_v2(m, &b, r, c, h.mode == 1 && (h.mode_ext & 1) && c == 1);
            if (b.pos > end) { nxaudio_mp3_reset(m); return NXAUDIO_ERROR_CORRUPT; }
            lines = huffman_decode(m, &b, end, &h, r);
            if (lines < 0) { nxaudio_mp3_reset(m); return lines; }
            bitpos = end;

            nbands[c] = build_bands(&h, r, bands[c]);
            if (nbands[c] < 0) { nxaudio_mp3_reset(m); return nbands[c]; }
            gr[g][c].preflag = preflag;
            requantize(m, &gr[g][c], c, bands[c], nbands[c], lines);
            m->nz[c] = lines;
        }
        if (h.mode == 1 && h.channels == 2) {
            err = stereo_process(m, &h, &gr[g][0], &gr[g][1], bands[1], nbands[1]);
            if (err != 0) { nxaudio_mp3_reset(m); return err; }
        }
        for (int c = 0; c < h.channels; c++) {
            const mp3_gr_t *r = &gr[g][c];
            float slot[32];
            if (r->block_type == 2) reorder_short(m, &h, r, c);
            if (r->block_type != 2) alias_reduce(m, c, 32);
            else if (r->mixed) alias_reduce(m, c, 2);
            hybrid(m, r, c);
            for (int t = 0; t < 18; t++) {
                for (int sb = 0; sb < 32; sb++) slot[sb] = m->xr[c][18 * sb + t];
                synth_slot(m, c, slot, pcm + (size_t)(g * 576 + t * 32) * (size_t)h.channels + (size_t)c, h.channels);
            }
        }
    }
    return h.samples;
}

/* ===========================================================================
 * Stream decoder
 * =========================================================================*/
typedef struct {
    nxaudio_mp3_t *dec;
    mp3_hdr_t   first;          /* the stream's parameters */
    uint32_t    spf;            /* samples per frame and channel */
    uint64_t    data_start;     /* offset of the first audio frame */

    /* Raw positions count the decoder's output from the first audio frame;
     * the caller sees raw - start_skip. */
    uint64_t    start_skip;
    uint64_t    end_raw;        /* UINT64_MAX: not known */
    uint64_t    raw_pos;        /* next raw sample to hand out */

    uint64_t    next_off;       /* where the next frame is searched */
    uint64_t    next_frame;     /* and its number */
    int         ended;
    nxaudio_error_t pending;    /* error to report when nothing else is left to return */

    /* frame index for seeking: offset of every INDEX_STEP-th frame */
    uint64_t   *index;
    size_t      index_len, index_cap;
    uint64_t    scan_off, scan_frame;
    int         scan_done;

    uint32_t    pcm_pos, pcm_len;       /* frames */
    uint8_t     frame[NXAUDIO_MP3_MAX_FRAME_BYTES + 4];
    float       pcm[NXAUDIO_MP3_MAX_FRAME_SAMPLES * 2];
} mp3s_t;

/* Move the source to an absolute offset, also on a reader that can only
 * read forward. */
static int src_goto(nxa_src_t *s, uint64_t off) {
    const uint64_t at = nxa_src_tell(s);
    if (off >= at) return nxa_src_skip(s, off - at);
    return nxa_src_seek(s, off);
}

static int hdr_compatible(const mp3_hdr_t *a, const mp3_hdr_t *b) {
    return a->version == b->version && a->layer == b->layer && a->sample_rate == b->sample_rate &&
           a->channels == b->channels && b->bitrate != 0;
}

/* Find the next frame of the stream at or after *off. 1 and the header, or
 * 0 at the end of the data. Bytes that are no frame (tags, damage) are
 * stepped over. */
static int next_frame_at(nxaudio_decoder_t *dec, const mp3s_t *s, uint64_t *off, mp3_hdr_t *h) {
    uint8_t b[4];
    for (;;) {
        if (src_goto(&dec->src, *off) != 0) return 0;
        if (nxa_src_read(&dec->src, b, 4) != 4) return 0;
        if (mp3_hdr_parse(b, h) == 0 && hdr_compatible(&s->first, h)) return 1;
        (*off)++;
    }
}

/* Extend the index until it covers `frame` (or the data ends), then return
 * the offset of that frame. 1 when found. Allocates; never called from the
 * read path. */
static int index_locate(nxaudio_decoder_t *dec, mp3s_t *s, uint64_t frame, uint64_t *off_out) {
    mp3_hdr_t h;
    uint64_t off, k;
    while (!s->scan_done && s->scan_frame <= frame) {
        uint64_t at = s->scan_off;
        if (!next_frame_at(dec, s, &at, &h)) { s->scan_done = 1; break; }
        if (s->scan_frame % INDEX_STEP == 0) {
            if (s->index_len == s->index_cap) {
                size_t ncap = s->index_cap ? s->index_cap * 2 : 64;
                uint64_t *ni;
                if (ncap > SIZE_MAX / sizeof(uint64_t)) return 0;
                ni = (uint64_t *)nxa_alloc(ncap * sizeof(uint64_t));
                if (!ni) return 0;
                if (s->index_len) memcpy(ni, s->index, s->index_len * sizeof(uint64_t));
                nxa_free(s->index);
                s->index = ni;
                s->index_cap = ncap;
            }
            s->index[s->index_len++] = at;
        }
        s->scan_off = at + (uint64_t)h.frame_bytes;
        s->scan_frame++;
    }
    if (frame >= s->scan_frame) return 0;
    off = s->index[frame / INDEX_STEP];
    for (k = frame - frame % INDEX_STEP; ; k++) {
        if (!next_frame_at(dec, s, &off, &h)) return 0;
        if (k == frame) break;
        off += (uint64_t)h.frame_bytes;
    }
    *off_out = off;
    return 1;
}

static void mp3s_close(nxaudio_decoder_t *dec) {
    mp3s_t *s = (mp3s_t *)dec->priv;
    if (!s) return;
    nxaudio_mp3_destroy(s->dec);
    nxa_free(s->index);
    nxa_free(s);
    dec->priv = NULL;
}

static nxaudio_error_t mp3s_open(nxaudio_decoder_t *dec) {
    nxa_src_t *src = &dec->src;
    mp3s_t *s;
    uint8_t b[10];
    uint64_t off = 0, scan_end, frames = 0;
    mp3_hdr_t h, h2;
    int found = 0, saw_other_layer = 0, has_tag = 0;
    uint32_t enc_delay = 0, enc_padding = 0;
    int gapless = 0;
    nxaudio_error_t err;

    /* ID3v2 tags (there can be more than one). */
    for (int tags = 0; tags < 8; tags++) {
        uint32_t tag;
        if (src_goto(src, off) != 0 || nxa_src_read(src, b, 10) != 10) break;
        tag = nxa_id3v2_size(b);
        if (!tag) break;
        if (off + tag > NXAUDIO_MAX_TAG_BYTES) return NXAUDIO_ERROR_LIMIT;
        off += tag;
    }
    if (src->io_error) return NXAUDIO_ERROR_IO;

    /* The first frame: a header that is followed by a second header of the
     * same kind where the first frame ends. */
    scan_end = off + NXAUDIO_MAX_SYNC_SCAN;
    for (; off < scan_end; off++) {
        if (src_goto(src, off) != 0 || nxa_src_read(src, b, 4) != 4) break;
        if (mp3_hdr_parse(b, &h) != 0) continue;
        if (h.bitrate == 0) { saw_other_layer = 1; continue; }     /* free format */
        if (src_goto(src, off + (uint64_t)h.frame_bytes) != 0) break;
        if (nxa_src_read(src, b, 4) == 4) {
            if (mp3_hdr_parse(b, &h2) != 0 || h2.version != h.version || h2.layer != h.layer ||
                h2.sample_rate != h.sample_rate) continue;
        } else if (src->io_error) {
            break;
        }   /* else: a single frame that ends the file */
        if (h.layer != 3) { saw_other_layer = 1; break; }
        found = 1;
        break;
    }
    if (src->io_error) return NXAUDIO_ERROR_IO;
    if (!found) return saw_other_layer ? NXAUDIO_ERROR_UNSUPPORTED : NXAUDIO_ERROR_FORMAT;

    s = (mp3s_t *)nxa_calloc(1, sizeof *s);
    if (!s) return NXAUDIO_ERROR_NO_MEMORY;
    dec->priv = s;
    err = nxaudio_mp3_create(&s->dec);
    if (err != NXAUDIO_SUCCESS) { mp3s_close(dec); return err; }
    s->first = h;
    s->spf = (uint32_t)h.samples;
    s->data_start = off;
    s->end_raw = UINT64_MAX;

    /* A Xing / Info or VBRI frame carries the stream's length instead of
     * audio. */
    if (src_goto(src, off) == 0 && nxa_src_read(src, s->frame, (size_t)h.frame_bytes) == (size_t)h.frame_bytes) {
        const uint8_t *f = s->frame;
        const size_t n = (size_t)h.frame_bytes;
        size_t p = (size_t)(4 + h.crc * 2 + h.side_bytes);
        if (p + 8 <= n && (memcmp(f + p, "Xing", 4) == 0 || memcmp(f + p, "Info", 4) == 0)) {
            const uint32_t flags = nxa_rd32be(f + p + 4);
            has_tag = 1;
            p += 8;
            if ((flags & 1) && p + 4 <= n) { frames = nxa_rd32be(f + p); p += 4; }
            if (flags & 2) p += 4;
            if (flags & 4) p += 100;
            if (flags & 8) p += 4;
            /* The LAME extension: 9 bytes of encoder name, and at byte 21
             * the encoder delay and the padding, 12 bits each. Trusted only
             * from the writers known to fill it in. */
            if (p + 24 <= n && (memcmp(f + p, "LAME", 4) == 0 || memcmp(f + p, "Lavf", 4) == 0 ||
                                memcmp(f + p, "Lavc", 4) == 0)) {
                enc_delay = ((uint32_t)f[p + 21] << 4) | (f[p + 22] >> 4);
                enc_padding = ((uint32_t)(f[p + 22] & 15) << 8) | f[p + 23];
                gapless = 1;
            }
        } else if (36 + 18 <= n && memcmp(f + 36, "VBRI", 4) == 0) {
            has_tag = 1;
            frames = nxa_rd32be(f + 36 + 14);
        }
    }
    if (src->io_error) { mp3s_close(dec); return NXAUDIO_ERROR_IO; }
    if (has_tag) s->data_start = off + (uint64_t)h.frame_bytes;
    s->scan_off = s->data_start;
    s->next_off = s->data_start;

    /* Index entry 0, so that seeking to the start never allocates. */
    {
        uint64_t first_off;
        if (!index_locate(dec, s, 0, &first_off)) {
            /* A tag frame and nothing after it. */
            mp3s_close(dec);
            return src->io_error ? NXAUDIO_ERROR_IO : NXAUDIO_ERROR_CORRUPT;
        }
    }
    if (!frames && nxa_src_can_seek(src) && nxa_src_size(src) >= 0) {
        /* No length in the file: count the frames. */
        uint64_t dummy;
        (void)index_locate(dec, s, UINT64_MAX - 1, &dummy);
        frames = s->scan_frame;
        if (src->io_error) { mp3s_close(dec); return NXAUDIO_ERROR_IO; }
    }

    if (gapless) {
        /* The decoder itself delays the signal by 528 + 1 samples. */
        s->start_skip = (uint64_t)enc_delay + 529;
        if (frames) {
            uint64_t total = frames * s->spf;
            uint64_t end = total + 529 > enc_padding ? total + 529 - enc_padding : 0;
            s->end_raw = end < total ? end : total;
        }
    } else if (frames) {
        s->end_raw = frames * s->spf;
    }
    if (s->end_raw != UINT64_MAX && s->end_raw < s->start_skip) s->end_raw = s->start_skip;
    s->raw_pos = s->start_skip;

    dec->info.codec = NXAUDIO_CODEC_MP3;
    dec->info.sample_rate = (uint32_t)h.sample_rate;
    dec->info.channels = (uint32_t)h.channels;
    dec->info.bits_per_sample = 0;
    dec->info.is_float = 1;
    dec->info.lossless = 0;
    dec->info.bitrate = (uint32_t)h.bitrate;
    dec->info.total_frames = s->end_raw == UINT64_MAX ? 0 : s->end_raw - s->start_skip;
    return NXAUDIO_SUCCESS;
}

static int64_t mp3s_read(nxaudio_decoder_t *dec, float *out, size_t frames) {
    mp3s_t *s = (mp3s_t *)dec->priv;
    const uint32_t ch = dec->info.channels;
    size_t done = 0;

    while (done < frames) {
        mp3_hdr_t h;
        uint64_t raw_start, lo, hi;
        int n;

        if (s->pcm_pos < s->pcm_len) {
            size_t take = s->pcm_len - s->pcm_pos;
            if (take > frames - done) take = frames - done;
            memcpy(out + done * ch, s->pcm + (size_t)s->pcm_pos * ch, take * ch * sizeof(float));
            s->pcm_pos += (uint32_t)take;
            s->raw_pos += take;
            done += take;
            continue;
        }
        if (s->ended || s->pending != NXAUDIO_SUCCESS) break;
        raw_start = s->next_frame * s->spf;
        if (s->end_raw != UINT64_MAX && raw_start >= s->end_raw) { s->ended = 1; break; }
        if (!next_frame_at(dec, s, &s->next_off, &h) ||
            nxa_src_read(&dec->src, s->frame + 4, (size_t)h.frame_bytes - 4) != (size_t)h.frame_bytes - 4) {
            /* No further frame, or one that is cut off by the end of the data. */
            s->ended = 1;
            if (dec->src.io_error) s->pending = NXAUDIO_ERROR_IO;
            break;
        }
        /* next_frame_at left the source just after the 4 header bytes. */
        if (src_goto(&dec->src, s->next_off) != 0 || nxa_src_read(&dec->src, s->frame, 4) != 4 ||
            nxa_src_read(&dec->src, s->frame + 4, (size_t)h.frame_bytes - 4) != (size_t)h.frame_bytes - 4) {
            s->ended = 1;
            if (dec->src.io_error) s->pending = NXAUDIO_ERROR_IO;
            break;
        }
        s->next_off += (uint64_t)h.frame_bytes;
        s->next_frame++;
        n = nxaudio_mp3_decode_frame(s->dec, s->frame, (size_t)h.frame_bytes, s->pcm, NULL);
        s->pcm_pos = s->pcm_len = 0;
        if (n < 0) { s->pending = (nxaudio_error_t)n; break; }
        if (n == 0) continue;
        lo = raw_start > s->raw_pos ? raw_start : s->raw_pos;
        hi = raw_start + (uint64_t)n;
        if (s->end_raw != UINT64_MAX && hi > s->end_raw) hi = s->end_raw;
        if (lo < hi) {
            s->pcm_pos = (uint32_t)(lo - raw_start);
            s->pcm_len = (uint32_t)(hi - raw_start);
            s->raw_pos = lo;    /* jumps only over frames that could not be decoded */
        }
    }
    if (done == 0 && s->pending != NXAUDIO_SUCCESS) {
        nxaudio_error_t e = s->pending;
        s->pending = NXAUDIO_SUCCESS;
        if (e == NXAUDIO_ERROR_IO) s->pending = e;      /* I/O errors are final */
        return e;
    }
    return (int64_t)done;
}

static nxaudio_error_t mp3s_seek(nxaudio_decoder_t *dec, uint64_t frame) {
    mp3s_t *s = (mp3s_t *)dec->priv;
    uint64_t raw, f, f0, off = 0;

    if (frame > UINT64_MAX - s->start_skip - 1) return NXAUDIO_ERROR_INVALID;
    raw = frame + s->start_skip;
    if (s->end_raw != UINT64_MAX && raw > s->end_raw) raw = s->end_raw;
    f = raw / s->spf;
    f0 = f > PREROLL_FRAMES ? f - PREROLL_FRAMES : 0;

    s->pcm_pos = s->pcm_len = 0;
    s->pending = NXAUDIO_SUCCESS;
    s->raw_pos = raw;
    nxaudio_mp3_reset(s->dec);
    if (!index_locate(dec, s, f0, &off)) {
        if (dec->src.io_error) return NXAUDIO_ERROR_IO;
        /* Past the last frame: the next read returns 0. */
        s->ended = 1;
        return NXAUDIO_SUCCESS;
    }
    s->next_off = off;
    s->next_frame = f0;
    s->ended = 0;
    return NXAUDIO_SUCCESS;
}

static uint64_t mp3s_tell(const nxaudio_decoder_t *dec) {
    const mp3s_t *s = (const mp3s_t *)dec->priv;
    return s->raw_pos - s->start_skip;
}

const nxa_codec_t nxa_codec_mp3 = {
    "mp3", mp3s_open, mp3s_read, NULL, mp3s_seek, mp3s_tell, NULL, mp3s_close,
};
