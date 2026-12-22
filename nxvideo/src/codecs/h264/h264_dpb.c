/*
 * NXH264 - decoded picture buffer: picture memory, reference lists (8.2.4),
 * reference marking (8.2.5) and output order (C.4.5)
 *
 * A picture slot is in use while it is a reference, waits for output,
 * sits in the output queue or is being decoded; otherwise it is free.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "h264_internal.h"

static void pic_free(h264_pic_t *p) {
    free(p->mem);
    memset(p, 0, sizeof *p);
}

void h264_dpb_free_all(nxh264_t *d) {
    for (int i = 0; i < H264_MAX_SLOTS; i++) pic_free(&d->pics[i]);
    d->outq_len = 0;
    d->outq_rd = 0;
    d->cur = NULL;
    d->last_out = NULL;
    d->last_decoded = NULL;
}

void h264_dpb_clear(nxh264_t *d) {
    for (int i = 0; i < H264_MAX_SLOTS; i++) {
        h264_pic_t *p = &d->pics[i];
        p->ref = 0;
        p->needed_for_output = 0;
        p->queued = 0;
        p->busy = 0;
    }
    d->outq_len = 0;
    d->outq_rd = 0;
    d->cur = NULL;
    d->last_out = NULL;
    d->last_decoded = NULL;
    d->max_long_term_idx = -1;
}

/* Bytes of one picture: three planes plus the motion data kept for
 * direct prediction and deblocking. */
static int64_t pic_size(int mb_w, int mb_h) {
    int64_t mbs = (int64_t)mb_w * mb_h;
    return mbs * 384 + mbs * 16 * 2 * (int64_t)sizeof(int16_t[2]) + mbs * 4 * 4;
}

static int pic_alloc(h264_pic_t *p, int mb_w, int mb_h) {
    size_t mbs = (size_t)mb_w * (size_t)mb_h;
    size_t mv_bytes = mbs * 16 * sizeof(int16_t[2]);
    size_t total = (size_t)pic_size(mb_w, mb_h);
    uint8_t *q;
    int slot = p->slot;

    free(p->mem);
    memset(p, 0, sizeof *p);
    p->slot = slot;
    p->mem = (uint8_t *)malloc(total);
    if (!p->mem) return NXH264_ERR_NOMEM;
    memset(p->mem, 0, total);
    q = p->mem;                     /* malloc alignment suits the int16_t vectors */
    p->mv[0] = (int16_t (*)[2])(void *)q;
    q += mv_bytes;
    p->mv[1] = (int16_t (*)[2])(void *)q;
    q += mv_bytes;
    for (int l = 0; l < 2; l++) {
        p->ref_idx[l] = (int8_t *)q;
        q += mbs * 4;
        p->ref_slot[l] = (int8_t *)q;
        q += mbs * 4;
    }
    memset(p->ref_idx[0], -1, mbs * 16);
    p->plane[0] = q;
    q += mbs * 256;
    p->plane[1] = q;
    q += mbs * 64;
    p->plane[2] = q;
    memset(p->plane[0], 128, mbs * 384);
    p->stride[0] = mb_w * 16;
    p->stride[1] = p->stride[2] = mb_w * 8;
    p->mb_w = mb_w;
    p->mb_h = mb_h;
    return NXH264_OK;
}

static int pic_in_use(const h264_pic_t *p) {
    return p->ref || p->needed_for_output || p->queued || p->busy;
}

/* A free picture buffer of the current size, allocating one when needed.
 * NXH264_ERR_AGAIN when every slot is taken (the caller has to fetch
 * frames first). */
int h264_dpb_get_free(nxh264_t *d, h264_pic_t **out) {
    h264_pic_t *fit = NULL, *empty = NULL, *other = NULL;
    int64_t used = 0;
    *out = NULL;
    for (int i = 0; i < H264_MAX_SLOTS; i++) {
        h264_pic_t *p = &d->pics[i];
        p->slot = i;
        if (p->mem) used += pic_size(p->mb_w, p->mb_h);
        if (pic_in_use(p)) continue;
        if (!p->mem) { if (!empty) empty = p; }
        else if (p->mb_w == d->mb_w && p->mb_h == d->mb_h) { if (!fit) fit = p; }
        else if (!other) other = p;
    }
    if (!fit) {
        h264_pic_t *p = other ? other : empty;
        int rc;
        if (!p) return NXH264_ERR_AGAIN;
        if (p->mem) used -= pic_size(p->mb_w, p->mb_h);
        if (used + d->pic_bytes > d->max_dpb_bytes) return NXH264_ERR_LIMIT;
        rc = pic_alloc(p, d->mb_w, d->mb_h);
        if (rc != NXH264_OK) return rc;
        fit = p;
    }
    *out = fit;
    return NXH264_OK;
}

/* Table A-1: MaxDpbMbs per level */
static int max_dpb_mbs(const h264_sps_t *s) {
    switch (s->level_idc) {
    case 9: case 10: return 396;
    case 11: return (s->constraint_flags & 0x10) ? 396 : 900;   /* level 1b */
    case 12: case 13: case 20: return 2376;
    case 21: return 4752;
    case 22: case 30: return 8100;
    case 31: return 18000;
    case 32: return 20480;
    case 40: case 41: return 32768;
    case 42: return 34816;
    case 50: return 110400;
    case 51: case 52: return 184320;
    default: return 696320;         /* level 6 and unknown values */
    }
}

/* Size the DPB for d->asps (A.3.1, E.2.1) and allocate the macroblock
 * array of the picture in progress. */
int h264_dpb_configure(nxh264_t *d) {
    const h264_sps_t *s = &d->asps;
    int mbs = s->mb_width * s->mb_height;
    int dpb = max_dpb_mbs(s) / mbs;
    h264_mb_t *nm;

    if (dpb > H264_MAX_DPB) dpb = H264_MAX_DPB;
    if (s->bitstream_restriction) dpb = s->max_dec_frame_buffering;
    if (dpb < s->max_num_ref_frames) dpb = s->max_num_ref_frames;
    if (dpb < 1) dpb = 1;
    /* Without a bitstream restriction any DPB picture may still precede
     * the current one in output order, unless POC type 2 forbids reordering. */
    d->num_reorder = s->bitstream_restriction ? s->num_reorder_frames : (s->poc_type == 2 ? 0 : dpb);
    d->pic_bytes = pic_size(s->mb_width, s->mb_height);
    /* current picture + one picture of output slack on top of the DPB;
     * a smaller DPB is tried before the stream is refused */
    while (dpb > h264_max(1, s->max_num_ref_frames) && (dpb + 2) * d->pic_bytes > d->max_dpb_bytes) dpb--;
    if ((dpb + 2) * d->pic_bytes > d->max_dpb_bytes) return NXH264_ERR_LIMIT;
    if (d->num_reorder > dpb) d->num_reorder = dpb;
    d->dpb_size = dpb;

    nm = (h264_mb_t *)realloc(d->mbs, (size_t)mbs * sizeof *nm);
    if (!nm) return NXH264_ERR_NOMEM;
    d->mbs = nm;
    memset(nm, 0, (size_t)mbs * sizeof *nm);
    d->mb_w = s->mb_width;
    d->mb_h = s->mb_height;
    d->mb_count = mbs;
    return NXH264_OK;
}

void h264_dpb_output(nxh264_t *d, h264_pic_t *p) {
    p->needed_for_output = 0;
    if (p->non_existing || p->queued || d->outq_len >= H264_MAX_SLOTS) return;
    p->queued = 1;
    d->outq[d->outq_len++] = p;
}

static h264_pic_t *smallest_poc_waiting(nxh264_t *d) {
    h264_pic_t *best = NULL;
    for (int i = 0; i < H264_MAX_SLOTS; i++) {
        h264_pic_t *p = &d->pics[i];
        if (p->needed_for_output && !p->busy && (!best || p->poc < best->poc)) best = p;
    }
    return best;
}

/* Output every waiting picture in picture order count order. */
void h264_dpb_output_all(nxh264_t *d) {
    h264_pic_t *p;
    while ((p = smallest_poc_waiting(d)) != NULL) h264_dpb_output(d, p);
}

/* C.4.5.3 "bumping": the finished picture enters the DPB; pictures leave
 * in output order while more wait than the stream allows to be reordered
 * or the DPB is over its size. */
void h264_dpb_store_current(nxh264_t *d) {
    h264_pic_t *cur = d->cur;
    cur->busy = 0;
    cur->needed_for_output = !cur->non_existing;
    for (;;) {
        int waiting = 0, used = 0;
        for (int i = 0; i < H264_MAX_SLOTS; i++) {
            const h264_pic_t *p = &d->pics[i];
            if (p->needed_for_output) waiting++;
            if (p->needed_for_output || p->ref) used++;
        }
        if (waiting == 0 || (waiting <= d->num_reorder && used <= d->dpb_size)) break;
        h264_dpb_output(d, smallest_poc_waiting(d));
    }
}

/* ------------------------------------------------------------ reference lists */

/* 8.2.4.1: FrameNumWrap (= PicNum for frames) of every short-term reference */
static void update_frame_num_wrap(nxh264_t *d, int frame_num) {
    int max_fn = 1 << d->asps.log2_max_frame_num;
    for (int i = 0; i < H264_MAX_SLOTS; i++) {
        h264_pic_t *p = &d->pics[i];
        if (p->ref == 1) p->frame_num_wrap = p->frame_num > frame_num ? p->frame_num - max_fn : p->frame_num;
    }
}

/* Insertion sort by key, descending when desc is set. */
static void sort_pics(h264_pic_t **v, int n, int by_poc, int desc) {
    for (int i = 1; i < n; i++) {
        h264_pic_t *p = v[i];
        int key = by_poc ? p->poc : (p->ref == 2 ? p->long_term_idx : p->frame_num_wrap), j = i - 1;
        while (j >= 0) {
            int k = by_poc ? v[j]->poc : (v[j]->ref == 2 ? v[j]->long_term_idx : v[j]->frame_num_wrap);
            if (desc ? k >= key : k <= key) break;
            v[j + 1] = v[j];
            j--;
        }
        v[j + 1] = p;
    }
}

int h264_ref_list_build(nxh264_t *d) {
    const h264_slice_hdr_t *sh = &d->sh;
    h264_pic_t *cur = d->cur;
    h264_pic_t *st[H264_MAX_SLOTS], *lt[H264_MAX_SLOTS], *init[2][2 * H264_MAX_SLOTS];
    int nst = 0, nlt = 0, ninit[2] = { 0, 0 };
    int max_fn = 1 << d->asps.log2_max_frame_num, isb = sh->type == H264_SLICE_B;
    int err = 0;

    update_frame_num_wrap(d, sh->frame_num);
    for (int i = 0; i < H264_MAX_SLOTS; i++) {
        h264_pic_t *p = &d->pics[i];
        if (p == cur || !p->mem) continue;
        if (p->ref == 1 && !(isb && p->non_existing)) st[nst++] = p;
        else if (p->ref == 2) lt[nlt++] = p;
    }
    sort_pics(lt, nlt, 0, 0);                   /* LongTermPicNum ascending */

    if (!isb) {
        /* 8.2.4.2.1: short-term by PicNum descending, then long-term */
        sort_pics(st, nst, 0, 1);
        for (int i = 0; i < nst; i++) init[0][ninit[0]++] = st[i];
    } else {
        /* 8.2.4.2.3: list 0 starts with the nearest earlier pictures, list 1
         * with the nearest later ones (by picture order count) */
        h264_pic_t *before[H264_MAX_SLOTS], *after[H264_MAX_SLOTS];
        int nb = 0, na = 0;
        for (int i = 0; i < nst; i++) {
            if (st[i]->poc < cur->poc) before[nb++] = st[i];
            else after[na++] = st[i];
        }
        sort_pics(before, nb, 1, 1);
        sort_pics(after, na, 1, 0);
        for (int i = 0; i < nb; i++) init[0][ninit[0]++] = before[i];
        for (int i = 0; i < na; i++) init[0][ninit[0]++] = after[i];
        for (int i = 0; i < na; i++) init[1][ninit[1]++] = after[i];
        for (int i = 0; i < nb; i++) init[1][ninit[1]++] = before[i];
    }
    for (int l = 0; l <= isb; l++)
        for (int i = 0; i < nlt; i++) init[l][ninit[l]++] = lt[i];
    if (isb && ninit[1] > 1 && ninit[0] == ninit[1] &&
        memcmp(init[0], init[1], (size_t)ninit[0] * sizeof init[0][0]) == 0) {
        h264_pic_t *t = init[1][0];
        init[1][0] = init[1][1];
        init[1][1] = t;
    }

    for (int l = 0; l <= isb; l++) {
        h264_pic_t **list = d->ref[l];
        int n = sh->num_ref[l], pred = sh->frame_num, idx = 0;
        for (int i = 0; i <= H264_MAX_REFS; i++) list[i] = i < n && i < ninit[l] ? init[l][i] : NULL;

        /* 8.2.4.3: modification commands move one picture at a time to the
         * front part of the list */
        for (int k = 0; k < sh->nmod[l]; k++) {
            h264_pic_t *target = NULL;
            int op = sh->mod_op[l][k], nidx;
            uint32_t val = sh->mod_val[l][k];
            if (op < 2) {
                int absd, pic_num;
                if (val >= (uint32_t)max_fn) { err = 1; continue; }
                absd = (int)val + 1;
                if (op == 0) {
                    pred -= absd;
                    if (pred < 0) pred += max_fn;
                } else {
                    pred += absd;
                    if (pred >= max_fn) pred -= max_fn;
                }
                pic_num = pred > sh->frame_num ? pred - max_fn : pred;
                for (int i = 0; i < nst; i++)
                    if (st[i]->frame_num_wrap == pic_num) target = st[i];
            } else {
                for (int i = 0; i < nlt; i++)
                    if ((uint32_t)lt[i]->long_term_idx == val) target = lt[i];
            }
            if (!target || idx >= n) { err = 1; continue; }
            for (int c = n; c > idx; c--) list[c] = list[c - 1];
            list[idx++] = target;
            nidx = idx;
            for (int c = idx; c <= n; c++)
                if (list[c] != target) list[nidx++] = list[c];
            while (nidx <= n) list[nidx++] = NULL;
        }
        list[n] = NULL;

        /* A missing entry (lost reference or damaged stream) is replaced so
         * that every index the slice may use points at a picture. */
        {
            h264_pic_t *fallback = NULL;
            for (int i = 0; i < n && !fallback; i++) fallback = list[i];
            if (!fallback && nst) fallback = st[0];
            if (!fallback && nlt) fallback = lt[0];
            if (!fallback && d->last_decoded && d->last_decoded != cur && d->last_decoded->mem &&
                d->last_decoded->mb_w == d->mb_w && d->last_decoded->mb_h == d->mb_h && pic_in_use(d->last_decoded))
                fallback = d->last_decoded;
            if (!fallback) return NXH264_ERR_DATA;
            for (int i = 0; i < n; i++)
                if (!list[i]) { list[i] = fallback; err = 1; }
        }
    }
    if (!isb)
        for (int i = 0; i <= H264_MAX_REFS; i++) d->ref[1][i] = NULL;
    if (err) d->pic_error = 1;
    return NXH264_OK;
}

/* ------------------------------------------------------------------- marking */

static int count_refs(const nxh264_t *d) {
    int n = 0;
    for (int i = 0; i < H264_MAX_SLOTS; i++)
        if (d->pics[i].ref && &d->pics[i] != d->cur) n++;
    return n;
}

static h264_pic_t *oldest_short_term(nxh264_t *d) {
    h264_pic_t *best = NULL;
    for (int i = 0; i < H264_MAX_SLOTS; i++) {
        h264_pic_t *p = &d->pics[i];
        if (p->ref == 1 && p != d->cur && (!best || p->frame_num_wrap < best->frame_num_wrap)) best = p;
    }
    return best;
}

/* 8.2.5.3: when the DPB holds max_num_ref_frames references, the
 * short-term picture with the smallest FrameNumWrap stops being one. */
void h264_sliding_window(nxh264_t *d) {
    int limit = h264_max(d->asps.max_num_ref_frames, 1);
    while (count_refs(d) >= limit) {
        h264_pic_t *p = oldest_short_term(d);
        if (!p) {
            /* only long-term pictures left: not allowed in a valid stream */
            for (int i = 0; i < H264_MAX_SLOTS && !p; i++)
                if (d->pics[i].ref && &d->pics[i] != d->cur) p = &d->pics[i];
            if (!p) break;
        }
        p->ref = 0;
    }
}

static void free_long_term_idx(nxh264_t *d, int idx, const h264_pic_t *keep) {
    for (int i = 0; i < H264_MAX_SLOTS; i++) {
        h264_pic_t *p = &d->pics[i];
        if (p->ref == 2 && p->long_term_idx == idx && p != keep) p->ref = 0;
    }
}

/* 8.2.5.1: marking of the current picture after it is decoded. */
int h264_ref_marking(nxh264_t *d) {
    const h264_slice_hdr_t *sh = &d->first;
    h264_pic_t *cur = d->cur;
    int max_fn = 1 << d->asps.log2_max_frame_num, err = 0;

    d->cur_had_mmco5 = 0;
    if (sh->idr) {
        /* all earlier references were dropped when the picture started */
        if (sh->long_term_reference) {
            cur->ref = 2;
            cur->long_term_idx = 0;
            d->max_long_term_idx = 0;
        } else {
            cur->ref = 1;
            d->max_long_term_idx = -1;
        }
        return NXH264_OK;
    }
    update_frame_num_wrap(d, sh->frame_num);
    if (!sh->adaptive_marking) {
        h264_sliding_window(d);
        cur->ref = 1;
    } else {
        /* 8.2.5.4: memory management control operations */
        for (int k = 0; k < sh->nmmco; k++) {
            const h264_mmco_t *c = &sh->mmco[k];
            h264_pic_t *target = NULL;
            if (c->op == 1 || c->op == 3) {
                /* picNumX = CurrPicNum - (difference_of_pic_nums_minus1 + 1) */
                int64_t pic_num = (int64_t)sh->frame_num - ((int64_t)c->a + 1);
                for (int i = 0; i < H264_MAX_SLOTS; i++) {
                    h264_pic_t *p = &d->pics[i];
                    if (p->ref == 1 && p != cur && p->frame_num_wrap == pic_num) target = p;
                }
                if (!target || c->a >= (uint32_t)max_fn) { err = 1; continue; }
            }
            switch (c->op) {
            case 1:
                target->ref = 0;
                break;
            case 2:
                for (int i = 0; i < H264_MAX_SLOTS; i++) {
                    h264_pic_t *p = &d->pics[i];
                    if (p->ref == 2 && p != cur && (uint32_t)p->long_term_idx == c->a) target = p;
                }
                if (target) target->ref = 0;
                else err = 1;
                break;
            case 3:
                if ((int64_t)c->b > d->max_long_term_idx) { err = 1; break; }
                free_long_term_idx(d, (int)c->b, target);
                target->ref = 2;
                target->long_term_idx = (int32_t)c->b;
                break;
            case 4:
                d->max_long_term_idx = c->a > H264_MAX_REFS ? H264_MAX_REFS - 1 : (int)c->a - 1;
                for (int i = 0; i < H264_MAX_SLOTS; i++) {
                    h264_pic_t *p = &d->pics[i];
                    if (p->ref == 2 && p != cur && p->long_term_idx > d->max_long_term_idx) p->ref = 0;
                }
                break;
            case 5:
                for (int i = 0; i < H264_MAX_SLOTS; i++)
                    if (&d->pics[i] != cur) d->pics[i].ref = 0;
                d->max_long_term_idx = -1;
                d->cur_had_mmco5 = 1;
                break;
            case 6:
                if ((int64_t)c->a > d->max_long_term_idx) { err = 1; break; }
                free_long_term_idx(d, (int)c->a, cur);
                cur->ref = 2;
                cur->long_term_idx = (int32_t)c->a;
                break;
            default:
                break;
            }
        }
        if (cur->ref != 2) cur->ref = 1;
    }
    /* Never keep more references than the sequence allows, whatever a
     * damaged stream asked for (the DPB size relies on it). */
    {
        int limit = h264_max(d->asps.max_num_ref_frames, 1);
        while (count_refs(d) + 1 > limit) {
            h264_pic_t *p = oldest_short_term(d);
            for (int i = 0; i < H264_MAX_SLOTS && !p; i++)
                if (d->pics[i].ref && &d->pics[i] != cur) p = &d->pics[i];
            if (!p) break;
            p->ref = 0;
            err = 1;
        }
    }
    return err ? NXH264_ERR_DATA : NXH264_OK;
}

/* 8.2.5.2: frames missing between the previous reference frame and
 * frame_num are inserted as "non-existing" short-term references so that
 * the sliding window behaves as the encoder expects. Their samples are a
 * copy of the newest reference (they should never be shown or referenced). */
void h264_frame_num_gap(nxh264_t *d, int frame_num) {
    int max_fn = 1 << d->asps.log2_max_frame_num;
    int unused = (d->prev_ref_frame_num + 1) % max_fn;
    int count = (frame_num - unused + max_fn) % max_fn;
    int limit = h264_max(d->asps.max_num_ref_frames, 1);

    if (count > limit) unused = (frame_num - limit + max_fn) % max_fn;
    while (unused != frame_num) {
        h264_pic_t *p, *src = NULL;
        if (h264_dpb_get_free(d, &p) != NXH264_OK) break;
        for (int i = 0; i < H264_MAX_SLOTS; i++) {
            h264_pic_t *q = &d->pics[i];
            if (q->ref == 1 && q->mem && q->mb_w == p->mb_w && q->mb_h == p->mb_h &&
                (!src || q->frame_num_wrap > src->frame_num_wrap))
                src = q;
        }
        if (src) memcpy(p->plane[0], src->plane[0], (size_t)p->mb_w * (size_t)p->mb_h * 384);
        else memset(p->plane[0], 128, (size_t)p->mb_w * (size_t)p->mb_h * 384);
        memset(p->ref_idx[0], -1, (size_t)p->mb_w * (size_t)p->mb_h * 16);
        p->frame_num = unused;
        p->poc = src ? src->poc : 0;
        p->non_existing = 1;
        p->corrupt = 1;
        p->needed_for_output = 0;
        p->queued = 0;
        update_frame_num_wrap(d, unused);
        h264_sliding_window(d);
        p->ref = 1;
        p->frame_num_wrap = unused;
        if (d->prev_frame_num > unused) d->prev_frame_num_offset += max_fn;
        d->prev_frame_num = unused;
        d->prev_ref_frame_num = unused;
        unused = (unused + 1) % max_fn;
    }
}
