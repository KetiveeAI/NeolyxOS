/*
 * NXH264 - slice header (7.3.3) and slice data (7.3.4)
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "h264_internal.h"

/* ref_pic_list_modification() for one list (7.3.3.1). The commands are
 * only stored here; h264_ref_list_build applies them. */
static int parse_list_mod(h264_br_t *br, h264_slice_hdr_t *sh, int l) {
    int cap = (int)(sizeof sh->mod_op[0] / sizeof sh->mod_op[0][0]);
    sh->nmod[l] = 0;
    if (!h264_br_bit(br)) return NXH264_OK;     /* ref_pic_list_modification_flag_lX */
    for (;;) {
        uint32_t op = h264_ue(br), val;
        if (br->err || op > 3) return NXH264_ERR_DATA;
        if (op == 3) break;
        val = h264_ue(br);
        /* 7.4.3.1: at most num_ref_idx_active + 1 commands */
        if (br->err || sh->nmod[l] >= cap || sh->nmod[l] > sh->num_ref[l]) return NXH264_ERR_DATA;
        sh->mod_op[l][sh->nmod[l]] = (uint8_t)op;
        sh->mod_val[l][sh->nmod[l]] = val;
        sh->nmod[l]++;
    }
    return NXH264_OK;
}

/* pred_weight_table() (7.3.3.2) for 4:2:0 */
static int parse_pred_weights(h264_br_t *br, h264_slice_hdr_t *sh) {
    uint32_t ld = h264_ue(br), cd = h264_ue(br);
    if (br->err || ld > 7 || cd > 7) return NXH264_ERR_DATA;
    sh->luma_log2_denom = (int)ld;
    sh->chroma_log2_denom = (int)cd;
    for (int l = 0; l < (sh->type == H264_SLICE_B ? 2 : 1); l++)
        for (int i = 0; i < sh->num_ref[l]; i++) {
            sh->lw[l][i] = (int16_t)(1 << ld);
            sh->lo[l][i] = 0;
            if (h264_br_bit(br)) {
                int32_t w = h264_se(br), o = h264_se(br);
                if (w < -128 || w > 127 || o < -128 || o > 127) return NXH264_ERR_DATA;
                sh->lw[l][i] = (int16_t)w;
                sh->lo[l][i] = (int16_t)o;
            }
            sh->cw[l][i][0] = sh->cw[l][i][1] = (int16_t)(1 << cd);
            sh->co[l][i][0] = sh->co[l][i][1] = 0;
            if (h264_br_bit(br)) {
                for (int c = 0; c < 2; c++) {
                    int32_t w = h264_se(br), o = h264_se(br);
                    if (w < -128 || w > 127 || o < -128 || o > 127) return NXH264_ERR_DATA;
                    sh->cw[l][i][c] = (int16_t)w;
                    sh->co[l][i][c] = (int16_t)o;
                }
            }
        }
    return br->err ? NXH264_ERR_DATA : NXH264_OK;
}

/* dec_ref_pic_marking() (7.3.3.3) */
static int parse_marking(h264_br_t *br, h264_slice_hdr_t *sh) {
    sh->nmmco = 0;
    if (sh->idr) {
        sh->no_output_of_prior_pics = (int)h264_br_bit(br);
        sh->long_term_reference = (int)h264_br_bit(br);
        return NXH264_OK;
    }
    sh->adaptive_marking = (int)h264_br_bit(br);
    if (!sh->adaptive_marking) return NXH264_OK;
    for (;;) {
        uint32_t op = h264_ue(br);
        h264_mmco_t *c;
        if (br->err || op > 6) return NXH264_ERR_DATA;
        if (op == 0) break;
        if (sh->nmmco >= H264_MAX_MMCO) return NXH264_ERR_DATA;
        c = &sh->mmco[sh->nmmco++];
        c->op = (uint8_t)op;
        c->a = c->b = 0;
        if (op != 5) c->a = h264_ue(br);
        if (op == 3) c->b = h264_ue(br);
        if (br->err) return NXH264_ERR_DATA;
    }
    return NXH264_OK;
}

int h264_parse_slice_header(nxh264_t *d, h264_br_t *br, int nal_ref_idc, int nal_type, h264_slice_hdr_t *sh) {
    const h264_pps_t *pps;
    const h264_sps_t *sps;
    uint32_t v;
    int32_t sv;
    int rc;

    memset(sh, 0, sizeof *sh);
    sh->nal_ref_idc = nal_ref_idc;
    sh->idr = nal_type == 5;

    v = h264_ue(br);                            /* first_mb_in_slice */
    if (br->err || v > 0x7FFFFFFFu) return NXH264_ERR_DATA;
    sh->first_mb = (int)v;
    v = h264_ue(br);                            /* slice_type, Table 7-6 */
    if (br->err || v > 9) return NXH264_ERR_DATA;
    v %= 5;
    if (v > 2) {
        d->unsupported = "SP / SI slices";
        return NXH264_ERR_UNSUPPORTED;
    }
    sh->type = (int)v;
    if (sh->idr && sh->type != H264_SLICE_I) return NXH264_ERR_DATA;
    v = h264_ue(br);
    if (br->err || v >= H264_MAX_PPS) return NXH264_ERR_DATA;
    sh->pps_id = (int)v;
    pps = &d->pps[v];
    if (!pps->valid) return NXH264_ERR_DATA;
    sps = &d->sps[pps->sps_id];
    if (!sps->valid) return NXH264_ERR_DATA;
    if (sps->unsupported || pps->unsupported) {
        d->unsupported = sps->unsupported ? sps->unsupported : pps->unsupported;
        return NXH264_ERR_UNSUPPORTED;
    }
    if (sps->over_limit) return NXH264_ERR_LIMIT;
    if (sh->first_mb >= sps->mb_width * sps->mb_height) return NXH264_ERR_DATA;

    sh->frame_num = (int)h264_br_read(br, sps->log2_max_frame_num);
    /* frame_mbs_only_flag is 1 here: no field_pic_flag */
    if (sh->idr) {
        v = h264_ue(br);
        if (br->err || v > 65535) return NXH264_ERR_DATA;
        sh->idr_pic_id = (int)v;
    }
    if (sps->poc_type == 0) {
        sh->poc_lsb = (int)h264_br_read(br, sps->log2_max_poc_lsb);
        if (pps->bottom_field_pic_order_present) sh->delta_poc_bottom = h264_se(br);
    } else if (sps->poc_type == 1 && !sps->delta_pic_order_always_zero) {
        sh->delta_poc[0] = h264_se(br);
        if (pps->bottom_field_pic_order_present) sh->delta_poc[1] = h264_se(br);
    }
    if (pps->redundant_pic_cnt_present) {
        v = h264_ue(br);
        if (br->err || v > 127) return NXH264_ERR_DATA;
        sh->redundant_pic_cnt = (int)v;
    }
    if (sh->type == H264_SLICE_B) sh->direct_spatial = (int)h264_br_bit(br);
    if (sh->type != H264_SLICE_I) {
        sh->num_ref[0] = pps->num_ref_default[0];
        sh->num_ref[1] = sh->type == H264_SLICE_B ? pps->num_ref_default[1] : 0;
        if (h264_br_bit(br)) {                  /* num_ref_idx_active_override_flag */
            v = h264_ue(br);
            if (br->err || v > 31) return NXH264_ERR_DATA;
            sh->num_ref[0] = (int)v + 1;
            if (sh->type == H264_SLICE_B) {
                v = h264_ue(br);
                if (br->err || v > 31) return NXH264_ERR_DATA;
                sh->num_ref[1] = (int)v + 1;
            }
        }
        /* 7.4.3: at most 16 entries for frames */
        if (sh->num_ref[0] > H264_MAX_REFS || sh->num_ref[1] > H264_MAX_REFS) return NXH264_ERR_DATA;
        for (int l = 0; l < (sh->type == H264_SLICE_B ? 2 : 1); l++) {
            rc = parse_list_mod(br, sh, l);
            if (rc != NXH264_OK) return rc;
        }
        if ((pps->weighted_pred && sh->type == H264_SLICE_P) ||
            (pps->weighted_bipred_idc == 1 && sh->type == H264_SLICE_B)) {
            rc = parse_pred_weights(br, sh);
            if (rc != NXH264_OK) return rc;
            sh->wp_mode = 1;
        } else if (pps->weighted_bipred_idc == 2 && sh->type == H264_SLICE_B) {
            sh->wp_mode = 2;
        }
    }
    if (nal_ref_idc != 0) {
        rc = parse_marking(br, sh);
        if (rc != NXH264_OK) return rc;
    }
    if (pps->cabac && sh->type != H264_SLICE_I) {
        v = h264_ue(br);
        if (br->err || v > 2) return NXH264_ERR_DATA;
        sh->cabac_init_idc = (int)v;
    }
    sv = h264_se(br);                           /* slice_qp_delta */
    if (br->err || sv < -51 - pps->init_qp || sv > 51 - pps->init_qp) return NXH264_ERR_DATA;
    sh->qp = pps->init_qp + sv;
    if (sh->qp < 0 || sh->qp > 51) return NXH264_ERR_DATA;
    if (pps->deblocking_control_present) {
        v = h264_ue(br);
        if (br->err || v > 2) return NXH264_ERR_DATA;
        sh->dbk_idc = (int)v;
        if (v != 1) {
            int32_t a = h264_se(br), b = h264_se(br);
            if (br->err || a < -6 || a > 6 || b < -6 || b > 6) return NXH264_ERR_DATA;
            sh->dbk_a = a * 2;                  /* FilterOffsetA */
            sh->dbk_b = b * 2;                  /* FilterOffsetB */
        }
    }
    return br->err ? NXH264_ERR_DATA : NXH264_OK;
}

/* slice_data(): macroblocks in raster order from first_mb_in_slice. A
 * macroblock that fails to decode is left to concealment. */
int h264_decode_slice_data(nxh264_t *d) {
    const int type = d->sh.type;
    int addr = d->sh.first_mb, rc = NXH264_OK;

    d->qp = d->sh.qp;
    d->last_dqp = 0;

    if (d->apps.cabac) {
        rc = h264_cabac_start(d, &d->br);
        if (rc != NXH264_OK) return rc;
        h264_cabac_init_contexts(d, type == H264_SLICE_I ? 0 : 1 + d->sh.cabac_init_idc, d->sh.qp);
        for (;;) {
            int skip = 0;
            if (addr >= d->mb_count || d->mbs[addr].slice_num != 0) return NXH264_ERR_DATA;
            h264_mb_begin(d, addr);
            if (type != H264_SLICE_I) skip = h264_cabac_mb_skip(d);
            rc = skip ? h264_decode_skip_mb(d) : h264_decode_mb(d);
            if (rc == NXH264_OK && d->cabac.br.err) rc = NXH264_ERR_DATA;
            if (rc != NXH264_OK) {
                d->mbs[addr].slice_num = 0;
                return rc;
            }
            if (h264_cabac_terminate(&d->cabac)) break;     /* end_of_slice_flag */
            addr++;
        }
        return NXH264_OK;
    }

    while (h264_br_left(&d->br) > 0) {          /* more_rbsp_data() */
        if (type != H264_SLICE_I) {
            uint32_t run = h264_ue(&d->br);     /* mb_skip_run */
            if (d->br.err || run > (uint32_t)(d->mb_count - addr)) return NXH264_ERR_DATA;
            while (run--) {
                if (d->mbs[addr].slice_num != 0) return NXH264_ERR_DATA;
                h264_mb_begin(d, addr);
                rc = h264_decode_skip_mb(d);
                if (rc != NXH264_OK) {
                    d->mbs[addr].slice_num = 0;
                    return rc;
                }
                addr++;
            }
            if (h264_br_left(&d->br) == 0) break;
        }
        if (addr >= d->mb_count || d->mbs[addr].slice_num != 0) return NXH264_ERR_DATA;
        h264_mb_begin(d, addr);
        rc = h264_decode_mb(d);
        if (rc == NXH264_OK && d->br.err) rc = NXH264_ERR_DATA;
        if (rc != NXH264_OK) {
            d->mbs[addr].slice_num = 0;
            return rc;
        }
        addr++;
    }
    return NXH264_OK;
}
