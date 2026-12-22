/*
 * NXH264 - public API: NAL unit handling (7.3.1, Annex B), picture start
 * and end, picture order count (8.2.1) and error concealment
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "h264_internal.h"

#define DEFAULT_MAX_DIM     8192
#define DEFAULT_MAX_PIXELS  ((int64_t)4096 * 4096)
#define DEFAULT_MAX_DPB     ((int64_t)512 << 20)
#define CONCEALED_SLICE     0xFFFFFFFFu     /* slice_num of a macroblock filled by concealment */

int nxh264_create(const nxh264_config_t *cfg, nxh264_t **out) {
    nxh264_t *d;
    if (!out) return NXH264_ERR_INVALID;
    *out = NULL;
    if (cfg && (cfg->max_width < 0 || cfg->max_height < 0 || cfg->max_pixels < 0 || cfg->max_dpb_bytes < 0))
        return NXH264_ERR_INVALID;
    d = (nxh264_t *)calloc(1, sizeof *d);
    if (!d) return NXH264_ERR_NOMEM;
    d->max_width = cfg && cfg->max_width ? cfg->max_width : DEFAULT_MAX_DIM;
    d->max_height = cfg && cfg->max_height ? cfg->max_height : DEFAULT_MAX_DIM;
    d->max_pixels = cfg && cfg->max_pixels ? cfg->max_pixels : DEFAULT_MAX_PIXELS;
    d->max_dpb_bytes = cfg && cfg->max_dpb_bytes ? cfg->max_dpb_bytes : DEFAULT_MAX_DPB;
    d->max_long_term_idx = -1;
    d->wait_intra = 1;
    if (h264_cavlc_init_tables(d) != NXH264_OK) {
        free(d);
        return NXH264_ERR_INVALID;
    }
    *out = d;
    return NXH264_OK;
}

void nxh264_destroy(nxh264_t *d) {
    if (!d) return;
    h264_dpb_free_all(d);
    free(d->mbs);
    free(d->rbsp);
    free(d);
}

const char *nxh264_strerror(int err) {
    switch (err) {
    case NXH264_OK: return "ok";
    case NXH264_ERR_INVALID: return "invalid argument";
    case NXH264_ERR_NOMEM: return "out of memory";
    case NXH264_ERR_DATA: return "damaged H.264 data";
    case NXH264_ERR_UNSUPPORTED: return "unsupported H.264 feature";
    case NXH264_ERR_LIMIT: return "H.264 stream over the configured size limits";
    case NXH264_ERR_AGAIN: return "no frame ready";
    default: return "unknown error";
    }
}

const char *nxh264_unsupported_reason(const nxh264_t *d) {
    return d && d->unsupported ? d->unsupported : "";
}

int nxh264_set_nal_length_size(nxh264_t *d, int bytes) {
    if (!d || bytes < 0 || bytes > 4) return NXH264_ERR_INVALID;
    d->nal_length_size = bytes;
    return NXH264_OK;
}

int nxh264_check_support(nxh264_t *d) {
    int limit = 0;
    if (!d) return NXH264_ERR_INVALID;
    for (int i = 0; i < H264_MAX_SPS; i++) {
        if (!d->sps[i].valid) continue;
        if (d->sps[i].unsupported) {
            d->unsupported = d->sps[i].unsupported;
            return NXH264_ERR_UNSUPPORTED;
        }
        if (d->sps[i].over_limit) limit = 1;
    }
    for (int i = 0; i < H264_MAX_PPS; i++)
        if (d->pps[i].valid && d->pps[i].unsupported) {
            d->unsupported = d->pps[i].unsupported;
            return NXH264_ERR_UNSUPPORTED;
        }
    return limit ? NXH264_ERR_LIMIT : NXH264_OK;
}

/* ------------------------------------------------------------------ output */

/* Pictures the caller has seen stop being valid at the next decode call. */
static void release_returned(nxh264_t *d) {
    for (int i = 0; i < d->outq_rd; i++) d->outq[i]->queued = 0;
    for (int i = d->outq_rd; i < d->outq_len; i++) d->outq[i - d->outq_rd] = d->outq[i];
    d->outq_len -= d->outq_rd;
    d->outq_rd = 0;
}

int nxh264_frames_ready(const nxh264_t *d) {
    return d ? d->outq_len - d->outq_rd : 0;
}

int nxh264_get_frame(nxh264_t *d, nxh264_frame_t *out) {
    const h264_pic_t *p;
    if (!d || !out) return NXH264_ERR_INVALID;
    if (d->outq_rd >= d->outq_len) return NXH264_ERR_AGAIN;
    p = d->outq[d->outq_rd++];
    out->plane[0] = p->plane[0] + (size_t)p->crop_y * (size_t)p->stride[0] + (size_t)p->crop_x;
    out->plane[1] = p->plane[1] + (size_t)(p->crop_y / 2) * (size_t)p->stride[1] + (size_t)(p->crop_x / 2);
    out->plane[2] = p->plane[2] + (size_t)(p->crop_y / 2) * (size_t)p->stride[2] + (size_t)(p->crop_x / 2);
    out->stride[0] = p->stride[0];
    out->stride[1] = p->stride[1];
    out->stride[2] = p->stride[2];
    out->width = p->vis_w;
    out->height = p->vis_h;
    out->pts = p->pts;
    out->poc = p->poc;
    out->keyframe = p->keyframe;
    out->corrupt = p->corrupt;
    out->full_range = p->full_range;
    out->matrix = p->matrix;
    out->slice_type = p->slice_type;
    out->sar_num = p->sar_num;
    out->sar_den = p->sar_den;
    return NXH264_OK;
}

/* ---------------------------------------------------------- picture handling */

/* 8.2.1: picture order count of the picture that starts with slice sh.
 * Sums are formed in 64 bits and wrapped, so hostile values cannot overflow. */
static void compute_poc(nxh264_t *d, const h264_slice_hdr_t *sh) {
    const h264_sps_t *s = &d->asps;
    int64_t top, bottom;

    d->frame_num_offset = 0;
    if (!sh->idr) {
        int64_t off = d->prev_frame_num_offset;
        if (d->prev_frame_num > sh->frame_num) off += (int64_t)1 << s->log2_max_frame_num;
        d->frame_num_offset = (int32_t)(off & 0x3FFFFFFF);
    }
    if (s->poc_type == 0) {
        int32_t max_lsb = (int32_t)1 << s->log2_max_poc_lsb;
        int32_t prev_msb = sh->idr ? 0 : d->prev_poc_msb, prev_lsb = sh->idr ? 0 : d->prev_poc_lsb;
        int64_t msb = prev_msb;
        if (sh->poc_lsb < prev_lsb && prev_lsb - sh->poc_lsb >= max_lsb / 2) msb += max_lsb;
        else if (sh->poc_lsb > prev_lsb && sh->poc_lsb - prev_lsb > max_lsb / 2) msb -= max_lsb;
        d->cur_poc_msb = (int32_t)(uint32_t)(uint64_t)msb;
        top = msb + sh->poc_lsb;
        bottom = top + sh->delta_poc_bottom;
    } else if (s->poc_type == 1) {
        int64_t abs_num = s->num_ref_frames_in_poc_cycle ? (int64_t)d->frame_num_offset + sh->frame_num : 0;
        int64_t expected = 0;
        if (sh->nal_ref_idc == 0 && abs_num > 0) abs_num--;
        if (abs_num > 0) {
            int64_t cycle = (abs_num - 1) / s->num_ref_frames_in_poc_cycle, sum = 0;
            int in_cycle = (int)((abs_num - 1) % s->num_ref_frames_in_poc_cycle);
            for (int i = 0; i < s->num_ref_frames_in_poc_cycle; i++) sum += s->offset_for_ref_frame[i];
            expected = cycle * sum;
            for (int i = 0; i <= in_cycle; i++) expected += s->offset_for_ref_frame[i];
        }
        if (sh->nal_ref_idc == 0) expected += s->offset_for_non_ref_pic;
        top = expected + sh->delta_poc[0];
        bottom = top + s->offset_for_top_to_bottom + sh->delta_poc[1];
    } else {
        top = sh->idr ? 0 : 2 * ((int64_t)d->frame_num_offset + sh->frame_num) - (sh->nal_ref_idc == 0);
        bottom = top;
    }
    d->cur_poc_top = (int32_t)(uint32_t)(uint64_t)top;
    d->cur_poc_bottom = (int32_t)(uint32_t)(uint64_t)bottom;
}

/* 7.4.1.2.4: does slice b start a new primary coded picture after slice a? */
static int is_new_picture(const nxh264_t *d, const h264_slice_hdr_t *a, const h264_slice_hdr_t *b) {
    const h264_sps_t *s = &d->asps;
    if (a->frame_num != b->frame_num || a->pps_id != b->pps_id) return 1;
    if ((a->nal_ref_idc == 0) != (b->nal_ref_idc == 0)) return 1;
    if (a->idr != b->idr || (a->idr && a->idr_pic_id != b->idr_pic_id)) return 1;
    if (s->poc_type == 0 && (a->poc_lsb != b->poc_lsb || a->delta_poc_bottom != b->delta_poc_bottom)) return 1;
    if (s->poc_type == 1 && (a->delta_poc[0] != b->delta_poc[0] || a->delta_poc[1] != b->delta_poc[1])) return 1;
    return 0;
}

static void drop_all_refs(nxh264_t *d) {
    for (int i = 0; i < H264_MAX_SLOTS; i++) d->pics[i].ref = 0;
    d->max_long_term_idx = -1;
}

/* Begin the picture whose first slice header is sh. Returns 1 when the
 * picture is to be skipped (waiting for an intra picture after a reset). */
static int start_picture(nxh264_t *d, const h264_slice_hdr_t *sh) {
    const h264_pps_t *pps = &d->pps[sh->pps_id];
    const h264_sps_t *sps = &d->sps[pps->sps_id];
    h264_pic_t *cur;
    int rc, lost = 0;

    if (d->wait_intra && !sh->idr && sh->type != H264_SLICE_I) return 1;

    if (!d->have_asps || memcmp(&d->asps, sps, sizeof *sps) != 0) {
        /* A new sequence parameter set takes effect (at an IDR picture in
         * a valid stream): finish the old sequence and resize. */
        h264_dpb_output_all(d);
        drop_all_refs(d);
        d->asps = *sps;
        d->have_asps = 0;
        rc = h264_dpb_configure(d);
        if (rc != NXH264_OK) return rc;
        d->have_asps = 1;
        if (!sh->idr) d->wait_intra = 1;
    }
    if (d->wait_intra) {
        d->wait_intra = 0;
        /* decoding starts here: no history to compare frame_num against */
        d->prev_ref_frame_num = d->prev_frame_num = sh->frame_num;
        d->prev_frame_num_offset = 0;
        d->prev_poc_msb = 0;
        d->prev_poc_lsb = sh->poc_lsb;
    }
    if (sh->idr) {
        /* 8.2.1: an IDR picture starts a new sequence. Earlier pictures
         * are all output first (no_output_of_prior_pics_flag is not used
         * to throw decoded pictures away). */
        h264_dpb_output_all(d);
        drop_all_refs(d);
        d->prev_ref_frame_num = d->prev_frame_num = 0;
        d->prev_frame_num_offset = 0;
    } else {
        int max_fn = 1 << d->asps.log2_max_frame_num;
        if (sh->frame_num != d->prev_ref_frame_num && sh->frame_num != (d->prev_ref_frame_num + 1) % max_fn) {
            /* 8.2.5.2; without gaps_in_frame_num_allowed_flag frames were lost */
            if (!d->asps.gaps_allowed) lost = 1;
            h264_frame_num_gap(d, sh->frame_num);
        }
    }

    rc = h264_dpb_get_free(d, &cur);
    if (rc != NXH264_OK) return rc;
    d->cur = cur;
    cur->busy = 1;
    cur->ref = 0;
    cur->needed_for_output = 0;
    cur->queued = 0;
    cur->non_existing = 0;
    cur->corrupt = 0;
    cur->keyframe = (uint8_t)sh->idr;
    cur->slice_type = (uint8_t)(sh->type == H264_SLICE_I ? 'I' : (sh->type == H264_SLICE_P ? 'P' : 'B'));
    cur->pts = d->cur_pts;
    cur->frame_num = cur->frame_num_wrap = sh->frame_num;
    cur->long_term_idx = 0;
    cur->crop_x = (int32_t)d->asps.crop_left;
    cur->crop_y = (int32_t)d->asps.crop_top;
    cur->vis_w = d->mb_w * 16 - (int32_t)(d->asps.crop_left + d->asps.crop_right);
    cur->vis_h = d->mb_h * 16 - (int32_t)(d->asps.crop_top + d->asps.crop_bottom);
    cur->full_range = d->asps.full_range;
    cur->matrix = d->asps.matrix;
    cur->sar_num = d->asps.sar_num;
    cur->sar_den = d->asps.sar_den;

    compute_poc(d, sh);
    cur->poc = h264_min(d->cur_poc_top, d->cur_poc_bottom);

    memset(d->mbs, 0, (size_t)d->mb_count * sizeof *d->mbs);
    d->slice_num = 0;
    d->mbs_decoded = 0;
    d->pic_error = lost;
    d->first = *sh;
    return NXH264_OK;
}

/* Fill the macroblocks no slice delivered: a copy of the same area of the
 * previous picture when there is one, mid grey otherwise. */
static void conceal(nxh264_t *d) {
    h264_pic_t *cur = d->cur;
    const h264_pic_t *src = d->last_decoded;
    if (src && (src == cur || !src->mem || src->mb_w != cur->mb_w || src->mb_h != cur->mb_h)) src = NULL;

    for (int addr = 0; addr < d->mb_count; addr++) {
        h264_mb_t *m = &d->mbs[addr];
        int mx = addr % d->mb_w, my = addr / d->mb_w;
        if (m->slice_num != 0) continue;
        d->pic_error = 1;
        memset(m, 0, sizeof *m);
        m->slice_num = CONCEALED_SLICE;
        m->flags = H264_MBF_INTRA;              /* no motion data to rely on */
        m->dbk_idc = 1;
        m->qp = (int8_t)d->first.qp;
        m->qpc[0] = m->qpc[1] = m->qp;
        memset(m->imode, 2, sizeof m->imode);
        for (int c = 0; c < 3; c++) {
            int n = c ? 8 : 16, stride = cur->stride[c];
            uint8_t *dst = cur->plane[c] + (size_t)(my * n) * (size_t)stride + (size_t)(mx * n);
            for (int y = 0; y < n; y++) {
                if (src) memcpy(dst + (size_t)y * (size_t)stride, src->plane[c] + (size_t)(my * n + y) * (size_t)stride + (size_t)(mx * n), (size_t)n);
                else memset(dst + (size_t)y * (size_t)stride, 128, (size_t)n);
            }
        }
        for (int l = 0; l < 2; l++) {
            for (int j = 0; j < 2; j++) {
                int i = (my * 2 + j) * cur->mb_w * 2 + mx * 2;
                cur->ref_idx[l][i] = cur->ref_idx[l][i + 1] = -1;
                cur->ref_slot[l][i] = cur->ref_slot[l][i + 1] = -1;
            }
            for (int j = 0; j < 4; j++)
                memset(cur->mv[l][(my * 4 + j) * cur->mb_w * 4 + mx * 4], 0, 4 * sizeof cur->mv[l][0]);
        }
    }
}

/* All slices of the current picture are in: conceal, deblock, mark, store. */
static int finish_picture(nxh264_t *d) {
    h264_pic_t *cur = d->cur;
    const h264_slice_hdr_t *sh = &d->first;
    if (!cur) return NXH264_OK;

    conceal(d);
    h264_deblock_picture(d);

    d->cur_had_mmco5 = 0;
    if (sh->nal_ref_idc != 0) {
        if (h264_ref_marking(d) != NXH264_OK) d->pic_error = 1;
    } else {
        cur->ref = 0;
    }
    if (d->cur_had_mmco5) {
        /* 8.2.1: after memory_management_control_operation 5 the picture
         * counts as the start of a new sequence: frame_num 0, and its
         * order count is taken relative to itself. */
        int32_t tmp = h264_min(d->cur_poc_top, d->cur_poc_bottom);
        h264_dpb_output_all(d);
        cur->poc = 0;
        cur->frame_num = cur->frame_num_wrap = 0;
        d->prev_poc_msb = 0;
        d->prev_poc_lsb = (int32_t)((uint32_t)d->cur_poc_top - (uint32_t)tmp);
        d->prev_frame_num_offset = 0;
        d->prev_frame_num = 0;
        d->prev_ref_frame_num = 0;
    } else {
        if (sh->nal_ref_idc != 0) {
            d->prev_poc_msb = d->cur_poc_msb;
            d->prev_poc_lsb = sh->poc_lsb;
            d->prev_ref_frame_num = sh->frame_num;
        }
        d->prev_frame_num_offset = d->frame_num_offset;
        d->prev_frame_num = sh->frame_num;
    }
    cur->corrupt = (uint8_t)(d->pic_error != 0);
    d->last_decoded = cur;
    h264_dpb_store_current(d);
    d->cur = NULL;
    return cur->corrupt ? NXH264_ERR_DATA : NXH264_OK;
}

/* ---------------------------------------------------------------- NAL units */

static int rbsp_reserve(nxh264_t *d, size_t size) {
    uint8_t *nb;
    if (size + H264_RBSP_PAD <= d->rbsp_cap) return NXH264_OK;
    if (size > (size_t)1 << 30) return NXH264_ERR_LIMIT;
    nb = (uint8_t *)realloc(d->rbsp, size + H264_RBSP_PAD + 1024);
    if (!nb) return NXH264_ERR_NOMEM;
    d->rbsp = nb;
    d->rbsp_cap = size + H264_RBSP_PAD + 1024;
    return NXH264_OK;
}

static int decode_slice_nal(nxh264_t *d, h264_br_t *br, int ref_idc, int type) {
    h264_slice_hdr_t *sh = &d->sh;
    h264_slice_hdr_t hdr;
    int rc;

    rc = h264_parse_slice_header(d, br, ref_idc, type, &hdr);
    if (rc != NXH264_OK) {
        if (rc == NXH264_ERR_DATA && d->cur) d->pic_error = 1;
        return rc;
    }
    if (hdr.redundant_pic_cnt > 0) return NXH264_OK;    /* redundant coded picture: not needed */
    if (hdr.type != H264_SLICE_I && hdr.cabac_init_idc == 1 && d->pps[hdr.pps_id].cabac &&
        d->pps[hdr.pps_id].transform_8x8_mode) {
        /* The context initialisation values of Table 9-24 for 8x8 blocks
         * (ctxIdx 402..435) with cabac_init_idc 1 in h264_tables.c have
         * not been confirmed against a reference decode. Refusing the
         * stream is better than showing wrong pictures. */
        d->unsupported = "cabac_init_idc 1 together with the 8x8 transform";
        return NXH264_ERR_UNSUPPORTED;
    }

    if (d->cur && is_new_picture(d, &d->first, &hdr)) finish_picture(d);
    if (!d->cur) {
        rc = start_picture(d, &hdr);
        if (rc == 1) return NXH264_OK;
        if (rc != NXH264_OK) return rc;
    }

    *sh = hdr;
    d->apps = d->pps[hdr.pps_id];
    h264_build_dequant(d);
    if (d->slice_num >= CONCEALED_SLICE - 1) return NXH264_ERR_DATA;
    d->slice_num++;
    if (sh->type != H264_SLICE_I) {
        rc = h264_ref_list_build(d);
        if (rc != NXH264_OK) {
            d->pic_error = 1;
            return rc;
        }
        h264_inter_slice_setup(d);
    }
    d->br = *br;
    rc = h264_decode_slice_data(d);
    if (rc != NXH264_OK) d->pic_error = 1;
    return rc;
}

/* Decode one NAL unit (header byte included). */
static int decode_nal(nxh264_t *d, const uint8_t *nal, size_t size) {
    h264_br_t br;
    size_t n;
    int type, ref_idc, rc;

    if (size < 2) return NXH264_OK;             /* empty unit: nothing to do */
    if (nal[0] & 0x80) return NXH264_ERR_DATA;  /* forbidden_zero_bit */
    ref_idc = nal[0] >> 5 & 3;
    type = nal[0] & 31;

    switch (type) {
    case 1: case 5: case 7: case 8:
        break;
    case 2: case 3: case 4:
        d->unsupported = "data partitioning";
        return NXH264_ERR_UNSUPPORTED;
    default:
        /* SEI, access unit delimiter, end of sequence / stream, filler,
         * and the scalable / multiview extension units (14, 15, 20) */
        return NXH264_OK;
    }
    rc = rbsp_reserve(d, size);
    if (rc != NXH264_OK) return rc;
    n = h264_unescape(d->rbsp, nal + 1, size - 1);
    br.buf = d->rbsp;
    br.pos = 0;
    br.end = h264_rbsp_data_bits(d->rbsp, n);
    br.err = 0;

    if (type == 7) return h264_parse_sps(d, &br);
    if (type == 8) return h264_parse_pps(d, &br);
    return decode_slice_nal(d, &br, ref_idc, type);
}

int nxh264_set_avcc(nxh264_t *d, const uint8_t *data, size_t size) {
    size_t pos = 6;
    int nsps, npps, first_err = NXH264_OK, got = 0;

    if (!d || !data) return NXH264_ERR_INVALID;
    if (size < 7 || data[0] != 1) return NXH264_ERR_DATA;
    nsps = data[5] & 31;
    for (int pass = 0; pass < 2; pass++) {
        int count;
        if (pass == 1) {
            if (pos >= size) return NXH264_ERR_DATA;
            npps = data[pos++];
            count = npps;
        } else {
            count = nsps;
        }
        for (int i = 0; i < count; i++) {
            size_t len;
            int rc;
            if (size - pos < 2) return NXH264_ERR_DATA;
            len = (size_t)data[pos] << 8 | data[pos + 1];
            pos += 2;
            if (len > size - pos) return NXH264_ERR_DATA;
            /* only parameter sets belong here */
            if (len > 0 && ((data[pos] & 31) == 7 || (data[pos] & 31) == 8)) {
                rc = decode_nal(d, data + pos, len);
                if (rc == NXH264_OK) got++;
                else if (first_err == NXH264_OK) first_err = rc;
            }
            pos += len;
        }
    }
    d->nal_length_size = (data[4] & 3) + 1;
    if (first_err != NXH264_OK) return first_err;
    return got ? NXH264_OK : NXH264_ERR_DATA;
}

/* Result of an access unit: the first serious error wins over DATA. */
static void note_error(int *acc, int rc) {
    if (rc == NXH264_OK) return;
    if (*acc == NXH264_OK || (*acc == NXH264_ERR_DATA && rc != NXH264_ERR_DATA)) *acc = rc;
}

static int fatal(int rc) {
    return rc == NXH264_ERR_NOMEM || rc == NXH264_ERR_UNSUPPORTED || rc == NXH264_ERR_LIMIT || rc == NXH264_ERR_AGAIN;
}

int nxh264_decode(nxh264_t *d, const uint8_t *data, size_t size, int64_t pts) {
    int result = NXH264_OK, rc;
    size_t pos = 0;

    if (!d || (!data && size)) return NXH264_ERR_INVALID;
    d->unsupported = NULL;
    release_returned(d);
    d->cur_pts = pts;

    if (d->nal_length_size) {
        size_t ls = (size_t)d->nal_length_size;
        while (size - pos >= ls) {
            size_t len = 0;
            for (size_t i = 0; i < ls; i++) len = len << 8 | data[pos + i];
            pos += ls;
            if (len > size - pos) {
                note_error(&result, NXH264_ERR_DATA);
                len = size - pos;               /* use what is there */
            }
            rc = decode_nal(d, data + pos, len);
            note_error(&result, rc);
            if (fatal(rc)) break;
            pos += len;
        }
    } else {
        /* Annex B: NAL units between 00 00 01 start codes */
        while (pos + 3 <= size && !(data[pos] == 0 && data[pos + 1] == 0 && data[pos + 2] == 1)) pos++;
        while (pos + 3 <= size) {
            size_t start = pos + 3, end = start;
            while (end + 3 <= size && !(data[end] == 0 && data[end + 1] == 0 && data[end + 2] <= 1)) end++;
            if (end + 3 > size) end = size;
            pos = end;
            /* step to the next start code proper (00 00 00 01 has one more zero) */
            while (pos + 3 <= size && !(data[pos] == 0 && data[pos + 1] == 0 && data[pos + 2] == 1)) pos++;
            while (end > start && data[end - 1] == 0) end--;    /* trailing_zero_8bits */
            rc = decode_nal(d, data + start, end - start);
            note_error(&result, rc);
            if (fatal(rc)) break;
        }
    }

    if (fatal(result)) {
        /* the picture in progress cannot be completed: give its buffer back */
        if (d->cur) {
            d->cur->busy = 0;
            d->cur = NULL;
        }
        return result;
    }
    rc = finish_picture(d);
    note_error(&result, rc);
    return result;
}

int nxh264_flush(nxh264_t *d) {
    if (!d) return NXH264_ERR_INVALID;
    release_returned(d);
    if (d->cur) finish_picture(d);
    h264_dpb_output_all(d);
    return NXH264_OK;
}

void nxh264_reset(nxh264_t *d) {
    if (!d) return;
    h264_dpb_clear(d);
    d->wait_intra = 1;
    d->prev_poc_msb = d->prev_poc_lsb = 0;
    d->prev_frame_num = d->prev_frame_num_offset = d->prev_ref_frame_num = 0;
    d->unsupported = NULL;
}
