/*
 * NXH264 - sequence and picture parameter sets (7.3.2.1, 7.3.2.2, Annex E)
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "h264_internal.h"

/* 7.3.2.1.1.1 scaling_list(): n entries in zig-zag order. A first delta
 * that makes nextScale zero selects the default list (use_default). */
static int parse_scaling_list(h264_br_t *br, uint8_t *list, int n, int *use_default) {
    int last = 8, next = 8;
    *use_default = 0;
    for (int j = 0; j < n; j++) {
        if (next != 0) {
            int32_t delta = h264_se(br);
            if (br->err || delta < -128 || delta > 127) return NXH264_ERR_DATA;
            next = (last + delta + 256) % 256;
            if (j == 0 && next == 0) *use_default = 1;
        }
        list[j] = (uint8_t)(next == 0 ? last : next);
        last = list[j];
    }
    return NXH264_OK;
}

/* E.1.2 hrd_parameters(): nothing in it is used; it is only stepped over. */
static void skip_hrd(h264_br_t *br) {
    uint32_t cnt = h264_ue(br);
    if (cnt > 31) { br->err = 1; return; }
    h264_br_skip(br, 8);
    for (uint32_t i = 0; i <= cnt && !br->err; i++) {
        h264_ue(br);
        h264_ue(br);
        h264_br_skip(br, 1);
    }
    h264_br_skip(br, 20);
}

/* E.1.1 vui_parameters(). Only the colour description, the sample aspect
 * ratio and the bitstream restriction are kept. */
static void parse_vui(h264_br_t *br, h264_sps_t *s) {
    static const uint8_t sar_tab[17][2] = {
        { 0, 0 }, { 1, 1 }, { 12, 11 }, { 10, 11 }, { 16, 11 }, { 40, 33 }, { 24, 11 }, { 20, 11 }, { 32, 11 },
        { 80, 33 }, { 18, 11 }, { 15, 11 }, { 64, 33 }, { 160, 99 }, { 4, 3 }, { 3, 2 }, { 2, 1 },
    };
    int nal_hrd, vcl_hrd;
    if (h264_br_bit(br)) {                      /* aspect_ratio_info_present_flag */
        uint32_t idc = h264_br_read(br, 8);
        if (idc == 255) {
            s->sar_num = h264_br_read(br, 16);
            s->sar_den = h264_br_read(br, 16);
        } else if (idc < 17) {
            s->sar_num = sar_tab[idc][0];
            s->sar_den = sar_tab[idc][1];
        }
    }
    if (h264_br_bit(br)) h264_br_skip(br, 1);   /* overscan */
    if (h264_br_bit(br)) {                      /* video_signal_type_present_flag */
        h264_br_skip(br, 3);
        s->full_range = (uint8_t)h264_br_bit(br);
        if (h264_br_bit(br)) {                  /* colour_description_present_flag */
            h264_br_skip(br, 16);
            s->matrix = (uint8_t)h264_br_read(br, 8);
        }
    }
    if (h264_br_bit(br)) {                      /* chroma_loc_info_present_flag */
        h264_ue(br);
        h264_ue(br);
    }
    if (h264_br_bit(br)) h264_br_skip(br, 65);  /* timing_info: 32 + 32 + 1 bits */
    nal_hrd = (int)h264_br_bit(br);
    if (nal_hrd) skip_hrd(br);
    vcl_hrd = (int)h264_br_bit(br);
    if (vcl_hrd) skip_hrd(br);
    if (nal_hrd || vcl_hrd) h264_br_skip(br, 1);
    h264_br_skip(br, 1);                        /* pic_struct_present_flag */
    if (h264_br_bit(br)) {                      /* bitstream_restriction_flag */
        uint32_t reorder, buffering;
        h264_br_skip(br, 1);
        h264_ue(br);
        h264_ue(br);
        h264_ue(br);
        h264_ue(br);
        reorder = h264_ue(br);
        buffering = h264_ue(br);
        if (!br->err && reorder <= 16 && buffering <= 16 && reorder <= buffering) {
            s->bitstream_restriction = 1;
            s->num_reorder_frames = (uint8_t)reorder;
            s->max_dec_frame_buffering = (uint8_t)buffering;
        }
    }
}

int h264_parse_sps(nxh264_t *d, h264_br_t *br) {
    h264_sps_t s;
    uint32_t v, wmb, hmb;
    int frame_mbs_only;

    memset(&s, 0, sizeof s);
    s.profile_idc = (uint8_t)h264_br_read(br, 8);
    s.constraint_flags = (uint8_t)h264_br_read(br, 8);
    s.level_idc = (uint8_t)h264_br_read(br, 8);
    v = h264_ue(br);
    if (br->err || v >= H264_MAX_SPS) return NXH264_ERR_DATA;
    s.id = (uint8_t)v;
    s.chroma_format_idc = 1;
    s.matrix = 2;                               /* unspecified */

    if (s.profile_idc == 100 || s.profile_idc == 110 || s.profile_idc == 122 || s.profile_idc == 244 ||
        s.profile_idc == 44 || s.profile_idc == 83 || s.profile_idc == 86 || s.profile_idc == 118 ||
        s.profile_idc == 128 || s.profile_idc == 138 || s.profile_idc == 139 || s.profile_idc == 134 ||
        s.profile_idc == 135) {
        uint32_t bdl, bdc;
        v = h264_ue(br);
        if (br->err || v > 3) return NXH264_ERR_DATA;
        s.chroma_format_idc = (uint8_t)v;
        if (v == 3 && h264_br_bit(br)) s.unsupported = "separate colour planes";
        bdl = h264_ue(br);
        bdc = h264_ue(br);
        if (br->err || bdl > 6 || bdc > 6) return NXH264_ERR_DATA;
        if (bdl || bdc) s.unsupported = "bit depth above 8";
        if (h264_br_bit(br)) s.unsupported = "lossless transform bypass";
        if (s.chroma_format_idc != 1)
            s.unsupported = s.chroma_format_idc == 0 ? "monochrome (4:0:0) video"
                          : s.chroma_format_idc == 2 ? "4:2:2 chroma format" : "4:4:4 chroma format";
        s.scaling_present = (uint8_t)h264_br_bit(br);
        if (s.scaling_present) {
            int nlists = s.chroma_format_idc != 3 ? 8 : 12;
            for (int i = 0; i < nlists; i++) {
                uint8_t tmp[64];
                int def = 0, rc;
                if (!h264_br_bit(br)) continue;
                rc = parse_scaling_list(br, i < 6 ? s.sl4[i] : (i < 8 ? s.sl8[i - 6] : tmp), i < 6 ? 16 : 64, &def);
                if (rc != NXH264_OK) return rc;
                if (i < 8) {
                    s.sl_present |= (uint8_t)(1u << i);
                    if (def) s.sl_default |= (uint8_t)(1u << i);
                }
            }
        }
    }

    v = h264_ue(br);
    if (br->err || v > 12) return NXH264_ERR_DATA;
    s.log2_max_frame_num = (uint8_t)(v + 4);
    v = h264_ue(br);
    if (br->err || v > 2) return NXH264_ERR_DATA;
    s.poc_type = (uint8_t)v;
    if (s.poc_type == 0) {
        v = h264_ue(br);
        if (br->err || v > 12) return NXH264_ERR_DATA;
        s.log2_max_poc_lsb = (uint8_t)(v + 4);
    } else if (s.poc_type == 1) {
        s.delta_pic_order_always_zero = (uint8_t)h264_br_bit(br);
        s.offset_for_non_ref_pic = h264_se(br);
        s.offset_for_top_to_bottom = h264_se(br);
        v = h264_ue(br);
        if (br->err || v > 255) return NXH264_ERR_DATA;
        s.num_ref_frames_in_poc_cycle = (uint16_t)v;
        for (uint32_t i = 0; i < v; i++) s.offset_for_ref_frame[i] = h264_se(br);
    }
    v = h264_ue(br);
    if (br->err || v > H264_MAX_REFS) return NXH264_ERR_DATA;
    s.max_num_ref_frames = (uint8_t)v;
    s.gaps_allowed = (uint8_t)h264_br_bit(br);
    wmb = h264_ue(br);
    hmb = h264_ue(br);
    if (br->err || wmb >= 4096 || hmb >= 4096) return NXH264_ERR_DATA;
    wmb++;
    hmb++;
    frame_mbs_only = (int)h264_br_bit(br);
    if (!frame_mbs_only) {
        h264_br_skip(br, 1);                    /* mb_adaptive_frame_field_flag */
        s.unsupported = "interlaced video (field or MBAFF coding)";
        hmb *= 2;
    }
    s.direct_8x8_inference = (uint8_t)h264_br_bit(br);
    if (h264_br_bit(br)) {                      /* frame_cropping_flag */
        /* 7.4.2.1.1: for 4:2:0 frames the crop unit is 2 luma samples both ways */
        uint32_t l = h264_ue(br), r = h264_ue(br), t = h264_ue(br), b = h264_ue(br);
        uint32_t uy = frame_mbs_only ? 2 : 4;
        if (br->err || l > 0x10000 || r > 0x10000 || t > 0x10000 || b > 0x10000) return NXH264_ERR_DATA;
        if (2 * (l + r) >= wmb * 16 || uy * (t + b) >= hmb * 16) return NXH264_ERR_DATA;
        s.crop_left = 2 * l;
        s.crop_right = 2 * r;
        s.crop_top = uy * t;
        s.crop_bottom = uy * b;
    }
    if (br->err) return NXH264_ERR_DATA;
    s.mb_width = (uint16_t)wmb;
    s.mb_height = (uint16_t)hmb;
    if ((int64_t)wmb * 16 > d->max_width || (int64_t)hmb * 16 > d->max_height ||
        (int64_t)wmb * 16 * hmb * 16 > d->max_pixels)
        s.over_limit = 1;

    if (h264_br_bit(br)) {                      /* vui_parameters_present_flag */
        h264_sps_t keep = s;
        parse_vui(br, &s);
        if (br->err) {
            /* A cut-off VUI does not stop decoding: drop what it said. */
            s = keep;
            br->err = 0;
        }
    }
    if (br->err) return NXH264_ERR_DATA;
    s.valid = 1;
    d->sps[s.id] = s;
    return NXH264_OK;
}

int h264_parse_pps(nxh264_t *d, h264_br_t *br) {
    h264_pps_t p;
    uint32_t v;
    int32_t sv;

    memset(&p, 0, sizeof p);
    v = h264_ue(br);
    if (br->err || v >= H264_MAX_PPS) return NXH264_ERR_DATA;
    p.id = (uint8_t)v;
    v = h264_ue(br);
    if (br->err || v >= H264_MAX_SPS) return NXH264_ERR_DATA;
    p.sps_id = (uint8_t)v;
    p.cabac = (uint8_t)h264_br_bit(br);
    p.bottom_field_pic_order_present = (uint8_t)h264_br_bit(br);
    v = h264_ue(br);                            /* num_slice_groups_minus1 */
    if (br->err || v > 7) return NXH264_ERR_DATA;
    if (v > 0) {
        /* The slice group map syntax is not parsed; nothing after it can
         * be read, so the set is only remembered as unusable. */
        p.unsupported = "slice groups (flexible macroblock ordering)";
        p.num_ref_default[0] = p.num_ref_default[1] = 1;
        p.init_qp = 26;
        p.valid = 1;
        d->pps[p.id] = p;
        return NXH264_OK;
    }
    v = h264_ue(br);
    if (br->err || v > 31) return NXH264_ERR_DATA;
    p.num_ref_default[0] = (uint8_t)(v + 1);
    v = h264_ue(br);
    if (br->err || v > 31) return NXH264_ERR_DATA;
    p.num_ref_default[1] = (uint8_t)(v + 1);
    p.weighted_pred = (uint8_t)h264_br_bit(br);
    p.weighted_bipred_idc = (uint8_t)h264_br_read(br, 2);
    if (p.weighted_bipred_idc > 2) return NXH264_ERR_DATA;
    sv = h264_se(br);
    if (br->err || sv < -26 || sv > 25) return NXH264_ERR_DATA;
    p.init_qp = (int8_t)(26 + sv);
    sv = h264_se(br);                           /* pic_init_qs_minus26: SP / SI only */
    if (br->err || sv < -26 || sv > 25) return NXH264_ERR_DATA;
    sv = h264_se(br);
    if (br->err || sv < -12 || sv > 12) return NXH264_ERR_DATA;
    p.chroma_qp_offset[0] = p.chroma_qp_offset[1] = (int8_t)sv;
    p.deblocking_control_present = (uint8_t)h264_br_bit(br);
    p.constrained_intra_pred = (uint8_t)h264_br_bit(br);
    p.redundant_pic_cnt_present = (uint8_t)h264_br_bit(br);
    if (br->err) return NXH264_ERR_DATA;

    if (br->pos < br->end) {                    /* more_rbsp_data() */
        p.transform_8x8_mode = (uint8_t)h264_br_bit(br);
        p.scaling_present = (uint8_t)h264_br_bit(br);
        if (p.scaling_present) {
            /* 4:2:0 only: six 4x4 lists and two 8x8 lists */
            int nlists = 6 + 2 * p.transform_8x8_mode;
            for (int i = 0; i < nlists; i++) {
                int def = 0, rc;
                if (!h264_br_bit(br)) continue;
                rc = parse_scaling_list(br, i < 6 ? p.sl4[i] : p.sl8[i - 6], i < 6 ? 16 : 64, &def);
                if (rc != NXH264_OK) return rc;
                p.sl_present |= (uint8_t)(1u << i);
                if (def) p.sl_default |= (uint8_t)(1u << i);
            }
        }
        sv = h264_se(br);
        if (br->err || sv < -12 || sv > 12) return NXH264_ERR_DATA;
        p.chroma_qp_offset[1] = (int8_t)sv;
    }
    if (br->err) return NXH264_ERR_DATA;
    p.valid = 1;
    d->pps[p.id] = p;
    return NXH264_OK;
}

static const uint8_t *default_list(int i) {
    if (i < 3) return h264_default4_intra;
    if (i < 6) return h264_default4_inter;
    return i == 6 ? h264_default8_intra : h264_default8_inter;
}

/* The scaling lists in effect (7.4.2.1.1 and 7.4.2.2, Table 7-2), then
 * LevelScale4x4 / LevelScale8x8 = weightScale * normAdjust (8.5.9), and
 * the chroma QP mapping of the active picture parameter set. */
void h264_build_dequant(nxh264_t *d) {
    const h264_sps_t *s = &d->asps;
    const h264_pps_t *p = &d->apps;
    uint8_t seq[8][64], pic[8][64];

    /* Sequence level: flat when no matrix is sent; otherwise fall-back
     * rule set A for lists that are not coded. */
    for (int i = 0; i < 8; i++) {
        int n = i < 6 ? 16 : 64;
        if (!s->scaling_present) {
            memset(seq[i], 16, (size_t)n);
        } else if (!(s->sl_present & (1u << i))) {
            if (i == 0 || i == 3 || i >= 6) memcpy(seq[i], default_list(i), (size_t)n);
            else memcpy(seq[i], seq[i - 1], (size_t)n);
        } else if (s->sl_default & (1u << i)) {
            memcpy(seq[i], default_list(i), (size_t)n);
        } else {
            memcpy(seq[i], i < 6 ? s->sl4[i] : s->sl8[i - 6], (size_t)n);
        }
    }
    /* Picture level: the sequence lists when no matrix is sent; otherwise
     * rule set B (falls back to the sequence lists) when the sequence has
     * a matrix, rule set A when it has none. */
    for (int i = 0; i < 8; i++) {
        int n = i < 6 ? 16 : 64;
        if (!p->scaling_present || (i >= 6 && !p->transform_8x8_mode)) {
            memcpy(pic[i], seq[i], (size_t)n);
        } else if (!(p->sl_present & (1u << i))) {
            if (i == 0 || i == 3 || i >= 6)
                memcpy(pic[i], s->scaling_present ? seq[i] : default_list(i), (size_t)n);
            else
                memcpy(pic[i], pic[i - 1], (size_t)n);
        } else if (p->sl_default & (1u << i)) {
            memcpy(pic[i], default_list(i), (size_t)n);
        } else {
            memcpy(pic[i], i < 6 ? p->sl4[i] : p->sl8[i - 6], (size_t)n);
        }
    }

    for (int l = 0; l < 6; l++)
        for (int m = 0; m < 6; m++)
            for (int k = 0; k < 16; k++) {
                int pos = h264_zigzag4[k], x = pos & 3, y = pos >> 2;
                int cls = (!(x & 1) && !(y & 1)) ? 0 : ((x & 1) && (y & 1)) ? 1 : 2;
                d->ls4[l][m][pos] = (uint16_t)(pic[l][k] * h264_norm4[m][cls]);
            }
    for (int l = 0; l < 2; l++)
        for (int m = 0; m < 6; m++)
            for (int k = 0; k < 64; k++) {
                int pos = h264_zigzag8[k], x = pos & 7, y = pos >> 3, cls;
                if (!(x & 3) && !(y & 3)) cls = 0;
                else if ((x & 1) && (y & 1)) cls = 1;
                else if ((x & 3) == 2 && (y & 3) == 2) cls = 2;
                else if ((!(x & 3) && (y & 1)) || ((x & 1) && !(y & 3))) cls = 3;
                else if ((!(x & 3) && (y & 3) == 2) || ((x & 3) == 2 && !(y & 3))) cls = 4;
                else cls = 5;
                d->ls8[l][m][pos] = (uint16_t)(pic[6 + l][k] * h264_norm8[m][cls]);
            }
    /* 8.5.8: qPI = Clip3(0, 51, QPY + chroma offset), QPc from Table 8-15 */
    for (int c = 0; c < 2; c++)
        for (int q = 0; q < 52; q++)
            d->qpc_tab[c][q] = (int8_t)h264_qpc[h264_clip3(0, 51, q + p->chroma_qp_offset[c])];
}
