/*
 * NeolyxOS virtio protocol logic (no hardware access)
 *
 * See include/drivers/virtio_proto.h. This file is built into the kernel
 * and into tests/host/virtio_proto_test.c, so it uses no kernel or libc
 * functions (not even memset) and keeps all device-written values in
 * locals, read once, before checking them.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include "drivers/virtio_proto.h"

/* Full barrier: orders the ring writes before the index the device reads,
 * and the used index before the used entry. A compiler builtin, so it works
 * freestanding (mfence on x86_64). */
#define VQ_MB() __sync_synchronize()

_Static_assert(sizeof(virtq_desc_t) == 16, "virtq_desc_t layout");
_Static_assert(sizeof(virtq_used_elem_t) == 8, "virtq_used_elem_t layout");
_Static_assert(sizeof(virtio_gpu_ctrl_hdr_t) == 24, "virtio_gpu_ctrl_hdr_t layout");
_Static_assert(sizeof(virtio_gpu_resp_display_info_t) == 24 + 16 * 24,
               "virtio_gpu_resp_display_info_t layout");

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ============ PCI capabilities ============ */

int virtio_parse_cap(const uint8_t *raw, size_t raw_len, virtio_cap_t *out) {
    if (!raw || !out || raw_len < VIRTIO_PCI_CAP_LEN) return VIRTIO_E_INVAL;
    out->cfg_type = 0;
    out->bar = 0;
    out->offset = 0;
    out->length = 0;
    out->notify_mult = 0;

    if (raw[0] != 0x09) return VIRTIO_E_CAP;            /* not a vendor capability */
    uint8_t cap_len = raw[2];
    uint8_t cfg_type = raw[3];
    uint8_t bar = raw[4];
    if (cap_len < VIRTIO_PCI_CAP_LEN) return VIRTIO_E_CAP;
    if (bar > 5) return VIRTIO_E_CAP;

    out->cfg_type = cfg_type;
    out->bar = bar;
    out->offset = rd32(raw + 8);
    out->length = rd32(raw + 12);

    if (cfg_type == VIRTIO_PCI_CAP_NOTIFY_CFG) {
        if (cap_len < VIRTIO_PCI_NOTIFY_CAP_LEN || raw_len < VIRTIO_PCI_NOTIFY_CAP_LEN) {
            return VIRTIO_E_CAP;
        }
        out->notify_mult = rd32(raw + 16);
    }
    return VIRTIO_OK;
}

int virtio_cap_fits_bar(const virtio_cap_t *cap, uint64_t bar_size, uint32_t min_len) {
    if (!cap) return VIRTIO_E_INVAL;
    if (bar_size == 0) return VIRTIO_E_CAP;
    if (cap->length < min_len || cap->length == 0) return VIRTIO_E_CAP;
    uint64_t end = (uint64_t)cap->offset + (uint64_t)cap->length;   /* cannot wrap in 64 bits */
    if (end > bar_size) return VIRTIO_E_CAP;
    return VIRTIO_OK;
}

int virtio_notify_offset(const virtio_cap_t *notify, uint16_t queue_notify_off,
                         uint32_t *off_out) {
    if (!notify || !off_out) return VIRTIO_E_INVAL;
    *off_out = 0;
    if (notify->cfg_type != VIRTIO_PCI_CAP_NOTIFY_CFG) return VIRTIO_E_INVAL;
    uint64_t off = (uint64_t)queue_notify_off * (uint64_t)notify->notify_mult;
    if (off + 2 > (uint64_t)notify->length) return VIRTIO_E_CAP;
    *off_out = (uint32_t)off;
    return VIRTIO_OK;
}

int virtio_negotiate(uint64_t device_features, uint64_t *driver_out) {
    if (!driver_out) return VIRTIO_E_INVAL;
    *driver_out = 0;
    uint64_t v1 = 1ULL << VIRTIO_F_VERSION_1;
    if (!(device_features & v1)) return VIRTIO_E_FEATURES;
    *driver_out = v1;
    return VIRTIO_OK;
}

/* ============ Split virtqueue ============ */

uint16_t virtq_pick_size(uint16_t device_max, uint16_t wanted) {
    uint32_t limit = device_max;
    if (wanted < limit) limit = wanted;
    if (VIRTQ_MAX_SIZE < limit) limit = VIRTQ_MAX_SIZE;
    if (limit == 0) return 0;
    uint32_t size = 1;
    while (size * 2 <= limit) size *= 2;
    return (uint16_t)size;
}

int virtq_layout(uint16_t qsize, virtq_layout_t *out) {
    if (!out) return VIRTIO_E_INVAL;
    out->desc_off = out->avail_off = out->used_off = out->total = 0;
    if (qsize == 0 || qsize > VIRTQ_MAX_SIZE || (qsize & (qsize - 1)) != 0) return VIRTIO_E_QSIZE;

    uint32_t desc_bytes  = 16u * qsize;
    uint32_t avail_bytes = 6u + 2u * qsize;     /* flags, idx, ring[], used_event */
    uint32_t used_bytes  = 6u + 8u * qsize;     /* flags, idx, ring[], avail_event */

    uint32_t avail_off = desc_bytes;                            /* 16-aligned base, so 2-aligned */
    uint32_t used_off  = (avail_off + avail_bytes + 3u) & ~3u;  /* 4-aligned */
    uint32_t total     = used_off + used_bytes;
    if (total > VIRTQ_PAGE_SIZE) return VIRTIO_E_QSIZE;

    out->desc_off = 0;
    out->avail_off = avail_off;
    out->used_off = used_off;
    out->total = total;
    return VIRTIO_OK;
}

int virtq_init(virtq_t *vq, void *mem, uint16_t qsize) {
    if (!vq || !mem) return VIRTIO_E_INVAL;
    virtq_layout_t lay;
    int rc = virtq_layout(qsize, &lay);
    if (rc != VIRTIO_OK) return rc;

    volatile uint8_t *base = (volatile uint8_t *)mem;
    for (uint32_t i = 0; i < VIRTQ_PAGE_SIZE; i++) base[i] = 0;

    vq->size = qsize;
    vq->desc = (volatile virtq_desc_t *)(base + lay.desc_off);
    vq->avail = (volatile uint16_t *)(base + lay.avail_off);
    vq->used_hdr = (volatile uint16_t *)(base + lay.used_off);
    vq->used_ring = (volatile virtq_used_elem_t *)(base + lay.used_off + 4);
    vq->avail_idx = 0;
    vq->last_used = 0;
    vq->in_flight = 0;
    vq->head = 0;
    vq->resp_cap = 0;

    vq->avail[0] = VIRTQ_AVAIL_F_NO_INTERRUPT;  /* polled: no used-buffer interrupts */
    VQ_MB();
    return VIRTIO_OK;
}

int virtq_submit(virtq_t *vq, uint64_t req_addr, uint32_t req_len,
                 uint64_t resp_addr, uint32_t resp_len) {
    if (!vq || !vq->desc || vq->size < 2) return VIRTIO_E_INVAL;
    if (req_addr == 0 || resp_addr == 0 || req_len == 0 || resp_len == 0) return VIRTIO_E_INVAL;
    if (req_addr + req_len < req_addr || resp_addr + resp_len < resp_addr) return VIRTIO_E_INVAL;
    if (vq->in_flight) return VIRTIO_E_BUSY;

    vq->desc[0].addr = req_addr;
    vq->desc[0].len = req_len;
    vq->desc[0].flags = VIRTQ_DESC_F_NEXT;
    vq->desc[0].next = 1;

    vq->desc[1].addr = resp_addr;
    vq->desc[1].len = resp_len;
    vq->desc[1].flags = VIRTQ_DESC_F_WRITE;
    vq->desc[1].next = 0;

    vq->avail[2 + (vq->avail_idx & (uint16_t)(vq->size - 1))] = 0;    /* chain head */
    VQ_MB();                                    /* descriptors and ring entry before idx */
    vq->avail_idx++;
    vq->avail[1] = vq->avail_idx;
    VQ_MB();                                    /* idx before the caller's notify */

    vq->head = 0;
    vq->resp_cap = resp_len;
    vq->in_flight = 1;
    return VIRTIO_OK;
}

int virtq_poll(virtq_t *vq, uint32_t *len_out) {
    if (!vq || !len_out || !vq->used_hdr) return VIRTIO_E_INVAL;
    *len_out = 0;
    if (!vq->in_flight) return VIRTIO_E_INVAL;

    uint16_t used_idx = vq->used_hdr[1];
    uint16_t moved = (uint16_t)(used_idx - vq->last_used);
    if (moved == 0) return 0;
    if (moved != 1) return VIRTIO_E_USED_IDX;   /* only one request was ever in flight */
    VQ_MB();                                    /* idx before the entry it covers */

    volatile virtq_used_elem_t *e = &vq->used_ring[vq->last_used & (uint16_t)(vq->size - 1)];
    uint32_t id = e->id;
    uint32_t len = e->len;
    if (id != vq->head) return VIRTIO_E_USED_ID;
    if (len > vq->resp_cap) return VIRTIO_E_USED_LEN;

    vq->last_used = used_idx;
    vq->in_flight = 0;
    *len_out = len;
    return 1;
}

/* ============ virtio-gpu ============ */

uint32_t virtio_gpu_encode_get_display_info(void *buf, uint32_t cap) {
    if (!buf || cap < sizeof(virtio_gpu_ctrl_hdr_t)) return 0;
    uint8_t *p = (uint8_t *)buf;
    for (uint32_t i = 0; i < sizeof(virtio_gpu_ctrl_hdr_t); i++) p[i] = 0;
    virtio_gpu_ctrl_hdr_t *h = (virtio_gpu_ctrl_hdr_t *)buf;
    h->type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO;
    return (uint32_t)sizeof(virtio_gpu_ctrl_hdr_t);
}

uint32_t virtio_gpu_resp_type(const void *resp, uint32_t len) {
    if (!resp || len < sizeof(virtio_gpu_ctrl_hdr_t)) return 0;
    return ((const volatile virtio_gpu_ctrl_hdr_t *)resp)->type;
}

int virtio_gpu_check_display_info(const void *resp, uint32_t len, uint32_t num_scanouts,
                                  virtio_gpu_display_t *out) {
    if (!resp || !out) return VIRTIO_E_INVAL;
    out->enabled_count = 0;
    out->enabled_mask = 0;
    for (int i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; i++) {
        out->rect[i].x = out->rect[i].y = out->rect[i].width = out->rect[i].height = 0;
    }
    if (num_scanouts == 0 || num_scanouts > VIRTIO_GPU_MAX_SCANOUTS) return VIRTIO_E_INVAL;

    if (len < sizeof(virtio_gpu_ctrl_hdr_t)) return VIRTIO_E_RESP_SHORT;
    uint32_t type = virtio_gpu_resp_type(resp, len);
    if (type >= VIRTIO_GPU_RESP_ERR_UNSPEC && type <= 0x12FF) return VIRTIO_E_RESP_ERR;
    if (type != VIRTIO_GPU_RESP_OK_DISPLAY_INFO) return VIRTIO_E_RESP_TYPE;
    if (len < sizeof(virtio_gpu_resp_display_info_t)) return VIRTIO_E_RESP_SHORT;

    const volatile virtio_gpu_resp_display_info_t *r =
        (const volatile virtio_gpu_resp_display_info_t *)resp;
    uint32_t count = 0, mask = 0;
    virtio_gpu_rect_t rect[VIRTIO_GPU_MAX_SCANOUTS];

    for (uint32_t i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; i++) {
        uint32_t enabled = r->pmodes[i].enabled;
        rect[i].x = r->pmodes[i].r.x;
        rect[i].y = r->pmodes[i].r.y;
        rect[i].width = r->pmodes[i].r.width;
        rect[i].height = r->pmodes[i].r.height;
        if (!enabled) continue;

        if (i >= num_scanouts) return VIRTIO_E_RESP_DATA;
        if (rect[i].width == 0 || rect[i].height == 0) return VIRTIO_E_RESP_DATA;
        if (rect[i].width > VIRTIO_GPU_MAX_DIM || rect[i].height > VIRTIO_GPU_MAX_DIM) {
            return VIRTIO_E_RESP_DATA;
        }
        if ((uint64_t)rect[i].x + rect[i].width > 0xFFFFFFFFull ||
            (uint64_t)rect[i].y + rect[i].height > 0xFFFFFFFFull) {
            return VIRTIO_E_RESP_DATA;
        }
        count++;
        mask |= 1u << i;
    }

    /* Commit only after every entry checked out */
    for (uint32_t i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; i++) {
        if (mask & (1u << i)) out->rect[i] = rect[i];
    }
    out->enabled_count = count;
    out->enabled_mask = mask;
    return VIRTIO_OK;
}

const char *virtio_gpu_resp_name(uint32_t type) {
    switch (type) {
        case VIRTIO_GPU_RESP_OK_NODATA:                return "OK_NODATA";
        case VIRTIO_GPU_RESP_OK_DISPLAY_INFO:          return "OK_DISPLAY_INFO";
        case VIRTIO_GPU_RESP_ERR_UNSPEC:               return "ERR_UNSPEC";
        case VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY:        return "ERR_OUT_OF_MEMORY";
        case VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID:   return "ERR_INVALID_SCANOUT_ID";
        case VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID:  return "ERR_INVALID_RESOURCE_ID";
        case VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID:   return "ERR_INVALID_CONTEXT_ID";
        case VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER:    return "ERR_INVALID_PARAMETER";
        default:                                       return "unknown";
    }
}

/* ============ virtio-gpu 2D ============ */

_Static_assert(sizeof(virtio_gpu_resource_create_2d_t) == 40, "resource_create_2d layout");
_Static_assert(sizeof(virtio_gpu_mem_entry_t) == 16, "mem_entry layout");
_Static_assert(sizeof(virtio_gpu_attach_backing_1_t) == 48, "attach_backing layout");
_Static_assert(sizeof(virtio_gpu_set_scanout_t) == 48, "set_scanout layout");
_Static_assert(sizeof(virtio_gpu_resource_flush_t) == 48, "resource_flush layout");
_Static_assert(sizeof(virtio_gpu_transfer_to_host_2d_t) == 56, "transfer_to_host_2d layout");

uint64_t virtio_gpu_resource_bytes(uint32_t w, uint32_t h) {
    if (w == 0 || h == 0 || w > VIRTIO_GPU_MAX_DIM || h > VIRTIO_GPU_MAX_DIM) return 0;
    uint64_t bytes = (uint64_t)w * (uint64_t)h * 4ull;
    return bytes > VIRTIO_GPU_MAX_RESOURCE_BYTES ? 0 : bytes;
}

int virtio_gpu_rect_in_resource(const virtio_gpu_rect_t *r, uint32_t w, uint32_t h) {
    if (!r || r->width == 0 || r->height == 0) return 0;
    if ((uint64_t)r->x + r->width > w) return 0;
    if ((uint64_t)r->y + r->height > h) return 0;
    return 1;
}

/* Zero @len bytes of @buf and set the header type; caller checked @cap */
static void *gpu_begin(void *buf, uint32_t len, uint32_t type) {
    uint8_t *p = (uint8_t *)buf;
    for (uint32_t i = 0; i < len; i++) p[i] = 0;
    ((virtio_gpu_ctrl_hdr_t *)buf)->type = type;
    return buf;
}

uint32_t virtio_gpu_encode_resource_create_2d_format(void *buf, uint32_t cap, uint32_t resource_id,
                                                     uint32_t format, uint32_t w, uint32_t h) {
    const uint32_t len = (uint32_t)sizeof(virtio_gpu_resource_create_2d_t);
    if (!buf || cap < len || resource_id == 0 || virtio_gpu_resource_bytes(w, h) == 0) return 0;
    if (format != VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM && format != VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM) return 0;
    virtio_gpu_resource_create_2d_t *c = gpu_begin(buf, len, VIRTIO_GPU_CMD_RESOURCE_CREATE_2D);
    c->resource_id = resource_id;
    c->format = format;
    c->width = w;
    c->height = h;
    return len;
}

uint32_t virtio_gpu_encode_resource_create_2d(void *buf, uint32_t cap, uint32_t resource_id,
                                              uint32_t w, uint32_t h) {
    return virtio_gpu_encode_resource_create_2d_format(buf, cap, resource_id,
                                                       VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM, w, h);
}

uint32_t virtio_gpu_encode_attach_backing(void *buf, uint32_t cap, uint32_t resource_id,
                                          uint64_t addr, uint32_t length,
                                          uint32_t res_w, uint32_t res_h) {
    const uint32_t len = (uint32_t)sizeof(virtio_gpu_attach_backing_1_t);
    uint64_t need = virtio_gpu_resource_bytes(res_w, res_h);
    if (!buf || cap < len || resource_id == 0 || need == 0) return 0;
    if (addr == 0 || (addr & (VIRTQ_PAGE_SIZE - 1)) != 0 || length < need) return 0;
    if (addr + (uint64_t)length < addr) return 0;
    virtio_gpu_attach_backing_1_t *c = gpu_begin(buf, len, VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING);
    c->resource_id = resource_id;
    c->nr_entries = 1;
    c->entry.addr = addr;
    c->entry.length = length;
    return len;
}

uint32_t virtio_gpu_encode_set_scanout(void *buf, uint32_t cap, uint32_t scanout_id,
                                       uint32_t resource_id, const virtio_gpu_rect_t *r,
                                       uint32_t res_w, uint32_t res_h) {
    const uint32_t len = (uint32_t)sizeof(virtio_gpu_set_scanout_t);
    if (!buf || cap < len || resource_id == 0 || scanout_id >= VIRTIO_GPU_MAX_SCANOUTS) return 0;
    if (virtio_gpu_resource_bytes(res_w, res_h) == 0 || !virtio_gpu_rect_in_resource(r, res_w, res_h)) return 0;
    virtio_gpu_set_scanout_t *c = gpu_begin(buf, len, VIRTIO_GPU_CMD_SET_SCANOUT);
    c->r = *r;
    c->scanout_id = scanout_id;
    c->resource_id = resource_id;
    return len;
}

uint32_t virtio_gpu_encode_transfer_to_host_2d(void *buf, uint32_t cap, uint32_t resource_id,
                                               const virtio_gpu_rect_t *r,
                                               uint32_t res_w, uint32_t res_h) {
    const uint32_t len = (uint32_t)sizeof(virtio_gpu_transfer_to_host_2d_t);
    if (!buf || cap < len || resource_id == 0) return 0;
    if (virtio_gpu_resource_bytes(res_w, res_h) == 0 || !virtio_gpu_rect_in_resource(r, res_w, res_h)) return 0;
    virtio_gpu_transfer_to_host_2d_t *c = gpu_begin(buf, len, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);
    c->r = *r;
    c->offset = ((uint64_t)r->y * res_w + r->x) * 4ull;
    c->resource_id = resource_id;
    return len;
}

uint32_t virtio_gpu_encode_resource_flush(void *buf, uint32_t cap, uint32_t resource_id,
                                          const virtio_gpu_rect_t *r,
                                          uint32_t res_w, uint32_t res_h) {
    const uint32_t len = (uint32_t)sizeof(virtio_gpu_resource_flush_t);
    if (!buf || cap < len || resource_id == 0) return 0;
    if (virtio_gpu_resource_bytes(res_w, res_h) == 0 || !virtio_gpu_rect_in_resource(r, res_w, res_h)) return 0;
    virtio_gpu_resource_flush_t *c = gpu_begin(buf, len, VIRTIO_GPU_CMD_RESOURCE_FLUSH);
    c->r = *r;
    c->resource_id = resource_id;
    return len;
}

/* ============ virtio-gpu cursor ============ */

_Static_assert(sizeof(virtio_gpu_cursor_pos_t) == 16, "cursor_pos layout");
_Static_assert(sizeof(virtio_gpu_update_cursor_t) == 56, "update_cursor layout");

uint32_t virtio_gpu_encode_cursor(void *buf, uint32_t cap, uint32_t type, uint32_t scanout_id,
                                  uint32_t x, uint32_t y, uint32_t resource_id,
                                  uint32_t hot_x, uint32_t hot_y) {
    const uint32_t len = (uint32_t)sizeof(virtio_gpu_update_cursor_t);
    if (!buf || cap < len) return 0;
    if (type != VIRTIO_GPU_CMD_UPDATE_CURSOR && type != VIRTIO_GPU_CMD_MOVE_CURSOR) return 0;
    if (scanout_id >= VIRTIO_GPU_MAX_SCANOUTS) return 0;
    if (x > VIRTIO_GPU_MAX_DIM || y > VIRTIO_GPU_MAX_DIM) return 0;
    if (hot_x >= VIRTIO_GPU_CURSOR_DIM || hot_y >= VIRTIO_GPU_CURSOR_DIM) return 0;
    virtio_gpu_update_cursor_t *c = gpu_begin(buf, len, type);
    c->pos.scanout_id = scanout_id;
    c->pos.x = x;
    c->pos.y = y;
    c->resource_id = resource_id;
    c->hot_x = hot_x;
    c->hot_y = hot_y;
    return len;
}

int virtio_gpu_check_nodata(const void *resp, uint32_t len) {
    if (!resp) return VIRTIO_E_INVAL;
    if (len < sizeof(virtio_gpu_ctrl_hdr_t)) return VIRTIO_E_RESP_SHORT;
    uint32_t type = virtio_gpu_resp_type(resp, len);
    if (type >= VIRTIO_GPU_RESP_ERR_UNSPEC && type <= 0x12FF) return VIRTIO_E_RESP_ERR;
    if (type != VIRTIO_GPU_RESP_OK_NODATA) return VIRTIO_E_RESP_TYPE;
    return VIRTIO_OK;
}

void virtio_gpu_bbox_reset(virtio_gpu_bbox_t *b) {
    if (!b) return;
    b->x0 = b->y0 = b->x1 = b->y1 = 0;
    b->empty = 1;
}

void virtio_gpu_bbox_add(virtio_gpu_bbox_t *b, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
    if (!b || x0 >= x1 || y0 >= y1) return;
    if (b->empty) {
        b->x0 = x0; b->y0 = y0; b->x1 = x1; b->y1 = y1;
        b->empty = 0;
        return;
    }
    if (x0 < b->x0) b->x0 = x0;
    if (y0 < b->y0) b->y0 = y0;
    if (x1 > b->x1) b->x1 = x1;
    if (y1 > b->y1) b->y1 = y1;
}

int virtio_gpu_bbox_rect(const virtio_gpu_bbox_t *b, virtio_gpu_rect_t *r) {
    if (!b || !r || b->empty) return 0;
    r->x = b->x0;
    r->y = b->y0;
    r->width = b->x1 - b->x0;
    r->height = b->y1 - b->y0;
    return 1;
}

const char *virtio_strerror(int err) {
    switch (err) {
        case VIRTIO_OK:            return "ok";
        case VIRTIO_E_INVAL:       return "invalid argument";
        case VIRTIO_E_CAP:         return "malformed or out-of-range capability";
        case VIRTIO_E_FEATURES:    return "device does not offer VIRTIO_F_VERSION_1";
        case VIRTIO_E_QSIZE:       return "unusable queue size";
        case VIRTIO_E_USED_IDX:    return "used index moved by an impossible amount";
        case VIRTIO_E_USED_ID:     return "used entry names a descriptor not in flight";
        case VIRTIO_E_USED_LEN:    return "used length exceeds the buffer";
        case VIRTIO_E_RESP_SHORT:  return "response too short";
        case VIRTIO_E_RESP_TYPE:   return "unexpected response type";
        case VIRTIO_E_RESP_ERR:    return "device returned an error response";
        case VIRTIO_E_RESP_DATA:   return "response values out of range";
        case VIRTIO_E_BUSY:        return "request already in flight";
        default:                   return "unknown error";
    }
}
