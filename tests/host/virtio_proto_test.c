/*
 * Host unit test for the virtio protocol logic used by the virtio-gpu driver
 * (kernel/src/drivers/graphics/virtio_proto.c), NXGPU phase G3.1, see
 * docs/desktop/proposals/virtio-gpu-display.md section 6.
 *
 * A fake device reads the descriptors the driver published and writes the
 * used ring and the response, honestly or in hostile ways: wrong length,
 * wrong descriptor id, stale or jumping used index, error responses, short
 * responses, out-of-range display sizes, and a device that never completes.
 * Also covers capability parsing and bounds, feature negotiation, queue
 * sizing and layout.
 *
 * Build and run from the repository root:
 *   gcc -std=c11 -O1 -Wall -Wextra -Ikernel/include \
 *       -o /tmp/virtio_proto_test tests/host/virtio_proto_test.c \
 *       kernel/src/drivers/graphics/virtio_proto.c
 *   /tmp/virtio_proto_test
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "drivers/virtio_proto.h"

static int g_fail = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { g_fail++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

/* ============ Fake device ============ */

static _Alignas(4096) uint8_t g_qmem[4096];
static _Alignas(16) uint8_t g_req[512];
static _Alignas(16) uint8_t g_resp[512];

typedef struct {
    uint16_t used_idx;      /* device's used index */
    uint16_t seen_avail;    /* avail entries consumed */
} fake_dev_t;

/* Consume one available chain and check it is what the driver should send. */
static int fake_take(virtq_t *vq, fake_dev_t *d, uint16_t *head,
                     uint8_t **req, uint32_t *req_len, uint8_t **resp, uint32_t *resp_len) {
    uint16_t aidx = vq->avail[1];
    if (aidx == d->seen_avail) return 0;
    *head = vq->avail[2 + (d->seen_avail & (vq->size - 1))];
    d->seen_avail++;
    volatile virtq_desc_t *d0 = &vq->desc[*head];
    if (!(d0->flags & VIRTQ_DESC_F_NEXT) || (d0->flags & VIRTQ_DESC_F_WRITE)) return -1;
    volatile virtq_desc_t *d1 = &vq->desc[d0->next];
    if (!(d1->flags & VIRTQ_DESC_F_WRITE) || (d1->flags & VIRTQ_DESC_F_NEXT)) return -1;
    *req = (uint8_t *)(uintptr_t)d0->addr;
    *req_len = d0->len;
    *resp = (uint8_t *)(uintptr_t)d1->addr;
    *resp_len = d1->len;
    return 1;
}

static void fake_complete(virtq_t *vq, fake_dev_t *d, uint32_t id, uint32_t len, uint16_t advance) {
    vq->used_ring[d->used_idx & (vq->size - 1)].id = id;
    vq->used_ring[d->used_idx & (vq->size - 1)].len = len;
    d->used_idx = (uint16_t)(d->used_idx + advance);
    vq->used_hdr[1] = d->used_idx;
}

static void fill_display_info(uint8_t *resp, uint32_t w, uint32_t h) {
    memset(resp, 0, sizeof(virtio_gpu_resp_display_info_t));
    virtio_gpu_resp_display_info_t *r = (virtio_gpu_resp_display_info_t *)resp;
    r->hdr.type = VIRTIO_GPU_RESP_OK_DISPLAY_INFO;
    r->pmodes[0].r.width = w;
    r->pmodes[0].r.height = h;
    r->pmodes[0].enabled = 1;
}

static int setup(virtq_t *vq, fake_dev_t *d, uint16_t qsize) {
    memset(d, 0, sizeof(*d));
    memset(g_qmem, 0xA5, sizeof(g_qmem));          /* pmm pages are not zeroed */
    return virtq_init(vq, g_qmem, qsize);
}

static int submit_gdi(virtq_t *vq) {
    uint32_t n = virtio_gpu_encode_get_display_info(g_req, sizeof(g_req));
    if (n != sizeof(virtio_gpu_ctrl_hdr_t)) return -100;
    memset(g_resp, 0, sizeof(g_resp));
    return virtq_submit(vq, (uint64_t)(uintptr_t)g_req, n,
                        (uint64_t)(uintptr_t)g_resp, (uint32_t)sizeof(virtio_gpu_resp_display_info_t));
}

/* ============ Tests ============ */

static void test_caps(void) {
    uint8_t raw[20] = {0};
    virtio_cap_t c;

    raw[0] = 0x09; raw[2] = 16; raw[3] = VIRTIO_PCI_CAP_COMMON_CFG; raw[4] = 4;
    raw[8] = 0x00; raw[9] = 0x10;                   /* offset 0x1000 */
    raw[12] = 0x38;                                 /* length 0x38 */
    CHECK(virtio_parse_cap(raw, 16, &c) == VIRTIO_OK);
    CHECK(c.cfg_type == VIRTIO_PCI_CAP_COMMON_CFG && c.bar == 4);
    CHECK(c.offset == 0x1000 && c.length == 0x38 && c.notify_mult == 0);
    CHECK(virtio_cap_fits_bar(&c, 0x4000, VIRTIO_COMMON_CFG_MIN_LEN) == VIRTIO_OK);
    CHECK(virtio_cap_fits_bar(&c, 0x1030, VIRTIO_COMMON_CFG_MIN_LEN) == VIRTIO_E_CAP);  /* past BAR end */
    CHECK(virtio_cap_fits_bar(&c, 0, 1) == VIRTIO_E_CAP);                                /* BAR missing */
    CHECK(virtio_cap_fits_bar(&c, 0x4000, 0x40) == VIRTIO_E_CAP);                        /* too short */

    /* Hostile: offset + length wraps 32 bits; checked in 64 */
    virtio_cap_t w = c; w.offset = 0xFFFFFF00u; w.length = 0x200;
    CHECK(virtio_cap_fits_bar(&w, 0x100000000ull, 1) == VIRTIO_E_CAP);

    /* Hostile: wrong vendor byte, bad BAR, short cap_len */
    raw[0] = 0x05; CHECK(virtio_parse_cap(raw, 16, &c) == VIRTIO_E_CAP); raw[0] = 0x09;
    raw[4] = 6;    CHECK(virtio_parse_cap(raw, 16, &c) == VIRTIO_E_CAP); raw[4] = 4;
    raw[2] = 12;   CHECK(virtio_parse_cap(raw, 16, &c) == VIRTIO_E_CAP); raw[2] = 16;
    CHECK(virtio_parse_cap(raw, 15, &c) == VIRTIO_E_INVAL);
    CHECK(virtio_parse_cap(NULL, 16, &c) == VIRTIO_E_INVAL);

    /* Notify cap needs 20 bytes */
    raw[3] = VIRTIO_PCI_CAP_NOTIFY_CFG;
    CHECK(virtio_parse_cap(raw, 20, &c) == VIRTIO_E_CAP);           /* cap_len still 16 */
    raw[2] = 20; raw[12] = 0x00; raw[13] = 0x10;                     /* length 0x1000 */
    raw[16] = 4;                                                     /* multiplier 4 */
    CHECK(virtio_parse_cap(raw, 16, &c) == VIRTIO_E_CAP);           /* caller gave 16 bytes */
    CHECK(virtio_parse_cap(raw, 20, &c) == VIRTIO_OK && c.notify_mult == 4);

    uint32_t off = 99;
    CHECK(virtio_notify_offset(&c, 1, &off) == VIRTIO_OK && off == 4);
    CHECK(virtio_notify_offset(&c, 0x3FF, &off) == VIRTIO_OK && off == 0xFFC);
    CHECK(virtio_notify_offset(&c, 0x400, &off) == VIRTIO_E_CAP && off == 0);   /* 0x1000 + 2 > len */
    c.notify_mult = 0xFFFFFFFFu;                                   /* hostile multiplier */
    CHECK(virtio_notify_offset(&c, 0xFFFF, &off) == VIRTIO_E_CAP);
    c.notify_mult = 0;                                             /* all queues share one register */
    CHECK(virtio_notify_offset(&c, 0xFFFF, &off) == VIRTIO_OK && off == 0);
    virtio_cap_t notnotify = c; notnotify.cfg_type = VIRTIO_PCI_CAP_COMMON_CFG;
    CHECK(virtio_notify_offset(&notnotify, 0, &off) == VIRTIO_E_INVAL);
}

static void test_features(void) {
    uint64_t drv = 123;
    CHECK(virtio_negotiate(0, &drv) == VIRTIO_E_FEATURES && drv == 0);
    CHECK(virtio_negotiate(0xFFFFFFFFull, &drv) == VIRTIO_E_FEATURES);       /* legacy only */
    CHECK(virtio_negotiate(1ull << 32, &drv) == VIRTIO_OK && drv == (1ull << 32));
    /* Everything else the device offers (EDID, VIRGL, ...) is declined */
    CHECK(virtio_negotiate(~0ull, &drv) == VIRTIO_OK && drv == (1ull << 32));
    CHECK(virtio_negotiate(1ull << 32, NULL) == VIRTIO_E_INVAL);
}

static void test_layout(void) {
    CHECK(virtq_pick_size(256, 16) == 16);
    CHECK(virtq_pick_size(16, 64) == 16);
    CHECK(virtq_pick_size(1024, 1024) == VIRTQ_MAX_SIZE);
    CHECK(virtq_pick_size(12, 64) == 8);              /* not a power of two from the device */
    CHECK(virtq_pick_size(0, 16) == 0);
    CHECK(virtq_pick_size(16, 0) == 0);
    CHECK(virtq_pick_size(1, 16) == 1);

    virtq_layout_t l;
    for (uint16_t q = 1; q <= VIRTQ_MAX_SIZE; q *= 2) {
        CHECK(virtq_layout(q, &l) == VIRTIO_OK);
        CHECK(l.desc_off % 16 == 0 && l.avail_off % 2 == 0 && l.used_off % 4 == 0);
        CHECK(l.avail_off >= l.desc_off + 16u * q);
        CHECK(l.used_off >= l.avail_off + 6u + 2u * q);
        CHECK(l.total == l.used_off + 6u + 8u * q && l.total <= VIRTQ_PAGE_SIZE);
    }
    CHECK(virtq_layout(0, &l) == VIRTIO_E_QSIZE);
    CHECK(virtq_layout(3, &l) == VIRTIO_E_QSIZE);
    CHECK(virtq_layout(128, &l) == VIRTIO_E_QSIZE);
    CHECK(virtq_layout(16, NULL) == VIRTIO_E_INVAL);
}

static void test_ring_honest(void) {
    virtq_t vq;
    fake_dev_t d;
    CHECK(setup(&vq, &d, 16) == VIRTIO_OK);
    CHECK(vq.avail[0] == VIRTQ_AVAIL_F_NO_INTERRUPT);
    CHECK(vq.avail[1] == 0 && vq.used_hdr[1] == 0);     /* cleared over 0xA5 garbage */

    /* Many rounds, so the 16-bit indices wrap and the ring slot wraps */
    for (int round = 0; round < 70000; round++) {
        CHECK(submit_gdi(&vq) == VIRTIO_OK);
        CHECK(submit_gdi(&vq) == VIRTIO_E_BUSY);        /* one in flight */
        uint32_t len = 77;
        CHECK(virtq_poll(&vq, &len) == 0 && len == 0);  /* not done yet */

        uint16_t head; uint8_t *req, *resp; uint32_t rl, sl;
        int t = fake_take(&vq, &d, &head, &req, &rl, &resp, &sl);
        CHECK(t == 1);
        if (t != 1) return;
        CHECK(req == g_req && resp == g_resp && rl == 24 && sl == sizeof(virtio_gpu_resp_display_info_t));
        CHECK(((virtio_gpu_ctrl_hdr_t *)req)->type == VIRTIO_GPU_CMD_GET_DISPLAY_INFO);
        fill_display_info(resp, 1280, 800);
        fake_complete(&vq, &d, head, sizeof(virtio_gpu_resp_display_info_t), 1);

        CHECK(virtq_poll(&vq, &len) == 1 && len == sizeof(virtio_gpu_resp_display_info_t));
        CHECK(virtq_poll(&vq, &len) == VIRTIO_E_INVAL);   /* nothing in flight any more */
        if (g_fail) return;                               /* keep the log short */
    }
    CHECK(vq.avail_idx == (uint16_t)70000);
}

static void test_ring_hostile(void) {
    virtq_t vq;
    fake_dev_t d;
    uint16_t head; uint8_t *req, *resp; uint32_t rl, sl, len;

    /* Wrong descriptor id */
    setup(&vq, &d, 16); submit_gdi(&vq);
    fake_take(&vq, &d, &head, &req, &rl, &resp, &sl);
    fake_complete(&vq, &d, 1, 24, 1);
    CHECK(virtq_poll(&vq, &len) == VIRTIO_E_USED_ID);
    fake_complete(&vq, &d, 0xFFFFFFFFu, 24, 0);          /* rewrite the entry in place */
    vq.used_hdr[1] = 1;
    CHECK(virtq_poll(&vq, &len) == VIRTIO_E_USED_ID);

    /* Length larger than the response buffer */
    setup(&vq, &d, 16); submit_gdi(&vq);
    fake_take(&vq, &d, &head, &req, &rl, &resp, &sl);
    fake_complete(&vq, &d, head, sl + 1, 1);
    CHECK(virtq_poll(&vq, &len) == VIRTIO_E_USED_LEN && len == 0);

    /* Used index jumps by more than one */
    setup(&vq, &d, 16); submit_gdi(&vq);
    fake_take(&vq, &d, &head, &req, &rl, &resp, &sl);
    fake_complete(&vq, &d, head, 24, 2);
    CHECK(virtq_poll(&vq, &len) == VIRTIO_E_USED_IDX);

    /* Used index moves backwards (0xFFFF = -1) */
    setup(&vq, &d, 16); submit_gdi(&vq);
    vq.used_hdr[1] = 0xFFFF;
    CHECK(virtq_poll(&vq, &len) == VIRTIO_E_USED_IDX);

    /* Stale index: device completes, then a second poll sees no new entry */
    setup(&vq, &d, 16); submit_gdi(&vq);
    fake_take(&vq, &d, &head, &req, &rl, &resp, &sl);
    fill_display_info(resp, 640, 480);
    fake_complete(&vq, &d, head, sizeof(virtio_gpu_resp_display_info_t), 1);
    CHECK(virtq_poll(&vq, &len) == 1);
    submit_gdi(&vq);
    CHECK(virtq_poll(&vq, &len) == 0);                   /* old completion is not reused */

    /* Device that never completes: poll stays 0, never succeeds */
    setup(&vq, &d, 16); submit_gdi(&vq);
    int ok = 1;
    for (int i = 0; i < 100000; i++) if (virtq_poll(&vq, &len) != 0) ok = 0;
    CHECK(ok);

    /* Bad submit arguments */
    setup(&vq, &d, 16);
    CHECK(virtq_submit(&vq, 0, 24, 0x1000, 8) == VIRTIO_E_INVAL);
    CHECK(virtq_submit(&vq, 0x1000, 0, 0x2000, 8) == VIRTIO_E_INVAL);
    CHECK(virtq_submit(&vq, 0xFFFFFFFFFFFFFFF0ull, 0x20, 0x2000, 8) == VIRTIO_E_INVAL);
    CHECK(virtq_submit(NULL, 0x1000, 8, 0x2000, 8) == VIRTIO_E_INVAL);
    CHECK(virtq_init(&vq, g_qmem, 3) == VIRTIO_E_QSIZE);
    CHECK(virtq_init(&vq, NULL, 16) == VIRTIO_E_INVAL);
    virtq_t one; CHECK(virtq_init(&one, g_qmem, 1) == VIRTIO_OK);
    CHECK(virtq_submit(&one, 0x1000, 8, 0x2000, 8) == VIRTIO_E_INVAL);   /* needs two descriptors */
}

static void test_display_info(void) {
    _Alignas(8) uint8_t buf[sizeof(virtio_gpu_resp_display_info_t) + 8];
    virtio_gpu_resp_display_info_t *r = (virtio_gpu_resp_display_info_t *)buf;
    virtio_gpu_display_t out;
    const uint32_t full = sizeof(virtio_gpu_resp_display_info_t);

    fill_display_info(buf, 1280, 800);
    CHECK(virtio_gpu_check_display_info(buf, full, 1, &out) == VIRTIO_OK);
    CHECK(out.enabled_count == 1 && out.enabled_mask == 1);
    CHECK(out.rect[0].width == 1280 && out.rect[0].height == 800);

    /* Two heads */
    r->pmodes[1].enabled = 1; r->pmodes[1].r.x = 1280; r->pmodes[1].r.width = 1024; r->pmodes[1].r.height = 768;
    CHECK(virtio_gpu_check_display_info(buf, full, 2, &out) == VIRTIO_OK && out.enabled_mask == 3);
    /* ... but the device config said only one scanout exists */
    CHECK(virtio_gpu_check_display_info(buf, full, 1, &out) == VIRTIO_E_RESP_DATA);
    CHECK(out.enabled_count == 0 && out.enabled_mask == 0 && out.rect[0].width == 0);   /* nothing committed */

    /* No enabled scanout is valid (headless) */
    fill_display_info(buf, 1280, 800); r->pmodes[0].enabled = 0;
    CHECK(virtio_gpu_check_display_info(buf, full, 1, &out) == VIRTIO_OK && out.enabled_count == 0);

    /* Short responses */
    fill_display_info(buf, 1280, 800);
    CHECK(virtio_gpu_check_display_info(buf, full - 1, 1, &out) == VIRTIO_E_RESP_SHORT);
    CHECK(virtio_gpu_check_display_info(buf, 23, 1, &out) == VIRTIO_E_RESP_SHORT);
    CHECK(virtio_gpu_check_display_info(buf, 0, 1, &out) == VIRTIO_E_RESP_SHORT);

    /* Error and wrong-type responses */
    r->hdr.type = VIRTIO_GPU_RESP_ERR_UNSPEC;
    CHECK(virtio_gpu_check_display_info(buf, 24, 1, &out) == VIRTIO_E_RESP_ERR);
    r->hdr.type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
    CHECK(virtio_gpu_check_display_info(buf, full, 1, &out) == VIRTIO_E_RESP_ERR);
    r->hdr.type = VIRTIO_GPU_RESP_OK_NODATA;
    CHECK(virtio_gpu_check_display_info(buf, full, 1, &out) == VIRTIO_E_RESP_TYPE);
    r->hdr.type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO;    /* device echoed the request */
    CHECK(virtio_gpu_check_display_info(buf, full, 1, &out) == VIRTIO_E_RESP_TYPE);

    /* Out-of-range sizes */
    fill_display_info(buf, 0, 800);
    CHECK(virtio_gpu_check_display_info(buf, full, 1, &out) == VIRTIO_E_RESP_DATA);
    fill_display_info(buf, 1280, 0);
    CHECK(virtio_gpu_check_display_info(buf, full, 1, &out) == VIRTIO_E_RESP_DATA);
    fill_display_info(buf, VIRTIO_GPU_MAX_DIM + 1, 800);
    CHECK(virtio_gpu_check_display_info(buf, full, 1, &out) == VIRTIO_E_RESP_DATA);
    fill_display_info(buf, VIRTIO_GPU_MAX_DIM, VIRTIO_GPU_MAX_DIM);
    CHECK(virtio_gpu_check_display_info(buf, full, 1, &out) == VIRTIO_OK);
    fill_display_info(buf, 0xFFFFFFFFu, 0xFFFFFFFFu);
    CHECK(virtio_gpu_check_display_info(buf, full, 1, &out) == VIRTIO_E_RESP_DATA);
    fill_display_info(buf, 1280, 800); r->pmodes[0].r.x = 0xFFFFFF00u;    /* x + w wraps */
    CHECK(virtio_gpu_check_display_info(buf, full, 1, &out) == VIRTIO_E_RESP_DATA);
    fill_display_info(buf, 1280, 800); r->pmodes[0].r.y = 0xFFFFFFFFu;
    CHECK(virtio_gpu_check_display_info(buf, full, 1, &out) == VIRTIO_E_RESP_DATA);

    /* Enabled field other than 1 still counts as enabled and is checked */
    fill_display_info(buf, 0, 0); r->pmodes[15].enabled = 0xDEADBEEFu;
    r->pmodes[0].enabled = 0;
    CHECK(virtio_gpu_check_display_info(buf, full, 16, &out) == VIRTIO_E_RESP_DATA);

    /* Bad num_scanouts from the device config */
    fill_display_info(buf, 1280, 800);
    CHECK(virtio_gpu_check_display_info(buf, full, 0, &out) == VIRTIO_E_INVAL);
    CHECK(virtio_gpu_check_display_info(buf, full, 17, &out) == VIRTIO_E_INVAL);
    CHECK(virtio_gpu_check_display_info(NULL, full, 1, &out) == VIRTIO_E_INVAL);

    /* Encoding */
    uint8_t req[24];
    memset(req, 0xFF, sizeof(req));
    CHECK(virtio_gpu_encode_get_display_info(req, 23) == 0);
    CHECK(virtio_gpu_encode_get_display_info(NULL, 24) == 0);
    CHECK(virtio_gpu_encode_get_display_info(req, 24) == 24);
    CHECK(req[0] == 0x00 && req[1] == 0x01 && req[2] == 0 && req[3] == 0);   /* 0x0100 little-endian */
    int zero = 1;
    for (int i = 4; i < 24; i++) if (req[i]) zero = 0;
    CHECK(zero);

    CHECK(strcmp(virtio_gpu_resp_name(VIRTIO_GPU_RESP_OK_DISPLAY_INFO), "OK_DISPLAY_INFO") == 0);
    CHECK(strcmp(virtio_gpu_resp_name(0x9999), "unknown") == 0);
    CHECK(virtio_strerror(-999) != NULL && virtio_strerror(VIRTIO_E_USED_ID) != NULL);
    CHECK(virtio_gpu_resp_type(buf, 23) == 0);
}

/* ============ G3.2: 2D commands ============ */

static void set_hdr_type(uint8_t *b, uint32_t type) {
    memset(b, 0, sizeof(virtio_gpu_ctrl_hdr_t));
    ((virtio_gpu_ctrl_hdr_t *)b)->type = type;
}

static void test_2d_sizes(void) {
    CHECK(virtio_gpu_resource_bytes(1280, 800) == 1280ull * 800 * 4);
    CHECK(virtio_gpu_resource_bytes(0, 800) == 0);
    CHECK(virtio_gpu_resource_bytes(800, 0) == 0);
    CHECK(virtio_gpu_resource_bytes(VIRTIO_GPU_MAX_DIM + 1, 1) == 0);
    CHECK(virtio_gpu_resource_bytes(1, VIRTIO_GPU_MAX_DIM + 1) == 0);
    CHECK(virtio_gpu_resource_bytes(4096, 4096) == 64ull * 1024 * 1024);   /* exactly the cap */
    CHECK(virtio_gpu_resource_bytes(4096, 4097) == 0);                      /* one row over */
    CHECK(virtio_gpu_resource_bytes(16384, 16384) == 0);                    /* 1 GiB */

    virtio_gpu_rect_t r = {0, 0, 1280, 800};
    CHECK(virtio_gpu_rect_in_resource(&r, 1280, 800));
    r.x = 1; CHECK(!virtio_gpu_rect_in_resource(&r, 1280, 800));
    r = (virtio_gpu_rect_t){1279, 799, 1, 1}; CHECK(virtio_gpu_rect_in_resource(&r, 1280, 800));
    r = (virtio_gpu_rect_t){0, 0, 0, 5};      CHECK(!virtio_gpu_rect_in_resource(&r, 1280, 800));
    r = (virtio_gpu_rect_t){0xFFFFFFFFu, 0, 2, 1}; CHECK(!virtio_gpu_rect_in_resource(&r, 1280, 800));
    r = (virtio_gpu_rect_t){0, 0xFFFFFFF0u, 1, 0x20}; CHECK(!virtio_gpu_rect_in_resource(&r, 1280, 800));
    CHECK(!virtio_gpu_rect_in_resource(NULL, 1280, 800));
}

static void test_2d_encode(void) {
    uint8_t b[128];
    memset(b, 0xAA, sizeof(b));
    uint32_t n = virtio_gpu_encode_resource_create_2d(b, sizeof(b), 1, 1280, 800);
    CHECK(n == 40);
    virtio_gpu_resource_create_2d_t *c = (virtio_gpu_resource_create_2d_t *)b;
    CHECK(c->hdr.type == VIRTIO_GPU_CMD_RESOURCE_CREATE_2D && c->hdr.flags == 0 &&
          c->hdr.fence_id == 0 && c->hdr.ctx_id == 0);
    CHECK(c->resource_id == 1 && c->format == VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM &&
          c->width == 1280 && c->height == 800);
    CHECK(b[40] == 0xAA);                                           /* nothing written past it */
    CHECK(virtio_gpu_encode_resource_create_2d(b, 39, 1, 1280, 800) == 0);
    CHECK(virtio_gpu_encode_resource_create_2d(NULL, 128, 1, 1280, 800) == 0);
    CHECK(virtio_gpu_encode_resource_create_2d(b, sizeof(b), 0, 1280, 800) == 0);
    CHECK(virtio_gpu_encode_resource_create_2d(b, sizeof(b), 1, 0, 800) == 0);
    CHECK(virtio_gpu_encode_resource_create_2d(b, sizeof(b), 1, 8192, 8192) == 0);   /* 256 MiB */

    const uint32_t bytes = 1280u * 800u * 4u;
    n = virtio_gpu_encode_attach_backing(b, sizeof(b), 1, 0x1000000, bytes, 1280, 800);
    CHECK(n == 48);
    virtio_gpu_attach_backing_1_t *a = (virtio_gpu_attach_backing_1_t *)b;
    CHECK(a->hdr.type == VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING && a->resource_id == 1 &&
          a->nr_entries == 1 && a->entry.addr == 0x1000000 && a->entry.length == bytes &&
          a->entry.padding == 0);
    CHECK(virtio_gpu_encode_attach_backing(b, sizeof(b), 1, 0x1000000, bytes - 1, 1280, 800) == 0);
    CHECK(virtio_gpu_encode_attach_backing(b, sizeof(b), 1, 0x1000010, bytes, 1280, 800) == 0);
    CHECK(virtio_gpu_encode_attach_backing(b, sizeof(b), 1, 0, bytes, 1280, 800) == 0);
    CHECK(virtio_gpu_encode_attach_backing(b, sizeof(b), 1, 0xFFFFFFFFFFFFF000ull, bytes, 1280, 800) == 0);
    CHECK(virtio_gpu_encode_attach_backing(b, 47, 1, 0x1000000, bytes, 1280, 800) == 0);
    CHECK(virtio_gpu_encode_attach_backing(b, sizeof(b), 0, 0x1000000, bytes, 1280, 800) == 0);

    virtio_gpu_rect_t full = {0, 0, 1280, 800};
    n = virtio_gpu_encode_set_scanout(b, sizeof(b), 0, 1, &full, 1280, 800);
    CHECK(n == 48);
    virtio_gpu_set_scanout_t *ss = (virtio_gpu_set_scanout_t *)b;
    CHECK(ss->hdr.type == VIRTIO_GPU_CMD_SET_SCANOUT && ss->scanout_id == 0 && ss->resource_id == 1 &&
          ss->r.width == 1280 && ss->r.height == 800);
    CHECK(virtio_gpu_encode_set_scanout(b, sizeof(b), VIRTIO_GPU_MAX_SCANOUTS, 1, &full, 1280, 800) == 0);
    virtio_gpu_rect_t big = {0, 0, 1281, 800};
    CHECK(virtio_gpu_encode_set_scanout(b, sizeof(b), 0, 1, &big, 1280, 800) == 0);
    CHECK(virtio_gpu_encode_set_scanout(b, sizeof(b), 0, 1, NULL, 1280, 800) == 0);

    virtio_gpu_rect_t part = {100, 50, 200, 30};
    n = virtio_gpu_encode_transfer_to_host_2d(b, sizeof(b), 1, &part, 1280, 800);
    CHECK(n == 56);
    virtio_gpu_transfer_to_host_2d_t *t = (virtio_gpu_transfer_to_host_2d_t *)b;
    CHECK(t->hdr.type == VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D && t->resource_id == 1 &&
          t->r.x == 100 && t->r.y == 50 && t->r.width == 200 && t->r.height == 30 && t->padding == 0);
    CHECK(t->offset == (50ull * 1280 + 100) * 4);
    CHECK(virtio_gpu_encode_transfer_to_host_2d(b, 55, 1, &part, 1280, 800) == 0);
    virtio_gpu_rect_t off = {1200, 0, 81, 1};
    CHECK(virtio_gpu_encode_transfer_to_host_2d(b, sizeof(b), 1, &off, 1280, 800) == 0);
    virtio_gpu_rect_t empty = {10, 10, 0, 0};
    CHECK(virtio_gpu_encode_transfer_to_host_2d(b, sizeof(b), 1, &empty, 1280, 800) == 0);

    n = virtio_gpu_encode_resource_flush(b, sizeof(b), 1, &part, 1280, 800);
    CHECK(n == 48);
    virtio_gpu_resource_flush_t *f = (virtio_gpu_resource_flush_t *)b;
    CHECK(f->hdr.type == VIRTIO_GPU_CMD_RESOURCE_FLUSH && f->resource_id == 1 &&
          f->r.x == 100 && f->r.height == 30 && f->padding == 0);
    CHECK(virtio_gpu_encode_resource_flush(b, sizeof(b), 1, &off, 1280, 800) == 0);
    CHECK(virtio_gpu_encode_resource_flush(b, sizeof(b), 0, &part, 1280, 800) == 0);
}

static void test_2d_nodata(void) {
    uint8_t r[64];
    set_hdr_type(r, VIRTIO_GPU_RESP_OK_NODATA);
    CHECK(virtio_gpu_check_nodata(r, 24) == VIRTIO_OK);
    CHECK(virtio_gpu_check_nodata(r, 23) == VIRTIO_E_RESP_SHORT);
    CHECK(virtio_gpu_check_nodata(r, 0) == VIRTIO_E_RESP_SHORT);
    CHECK(virtio_gpu_check_nodata(NULL, 24) == VIRTIO_E_INVAL);
    set_hdr_type(r, VIRTIO_GPU_RESP_OK_DISPLAY_INFO);
    CHECK(virtio_gpu_check_nodata(r, 24) == VIRTIO_E_RESP_TYPE);
    set_hdr_type(r, 0);
    CHECK(virtio_gpu_check_nodata(r, 24) == VIRTIO_E_RESP_TYPE);
    uint32_t errs[] = {VIRTIO_GPU_RESP_ERR_UNSPEC, VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY,
                       VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID, VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER,
                       0x12FF};
    for (unsigned i = 0; i < sizeof(errs) / sizeof(errs[0]); i++) {
        set_hdr_type(r, errs[i]);
        CHECK(virtio_gpu_check_nodata(r, 24) == VIRTIO_E_RESP_ERR);
    }
    set_hdr_type(r, 0x1300);
    CHECK(virtio_gpu_check_nodata(r, 24) == VIRTIO_E_RESP_TYPE);
}

static void test_2d_bbox(void) {
    virtio_gpu_bbox_t b;
    virtio_gpu_rect_t r;
    virtio_gpu_bbox_reset(&b);
    CHECK(!virtio_gpu_bbox_rect(&b, &r));
    virtio_gpu_bbox_add(&b, 5, 5, 5, 9);        /* empty: ignored */
    virtio_gpu_bbox_add(&b, 9, 5, 3, 9);        /* inverted: ignored */
    CHECK(!virtio_gpu_bbox_rect(&b, &r));
    virtio_gpu_bbox_add(&b, 10, 20, 30, 40);
    CHECK(virtio_gpu_bbox_rect(&b, &r) && r.x == 10 && r.y == 20 && r.width == 20 && r.height == 20);
    virtio_gpu_bbox_add(&b, 0, 30, 15, 100);
    CHECK(virtio_gpu_bbox_rect(&b, &r) && r.x == 0 && r.y == 20 && r.width == 30 && r.height == 80);
    CHECK(!virtio_gpu_bbox_rect(NULL, &r));
}

/* Full 2D sequence through the ring against the fake device, with hostile answers */
static void test_2d_ring(void) {
    virtq_t vq;
    fake_dev_t d = {0, 0};
    CHECK(virtq_init(&vq, g_qmem, 16) == VIRTIO_OK);
    virtio_gpu_rect_t part = {0, 0, 64, 64};
    const uint32_t answers[] = {VIRTIO_GPU_RESP_OK_NODATA, VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID,
                                VIRTIO_GPU_RESP_OK_DISPLAY_INFO, VIRTIO_GPU_RESP_OK_NODATA};
    const int expect[] = {VIRTIO_OK, VIRTIO_E_RESP_ERR, VIRTIO_E_RESP_TYPE, VIRTIO_E_RESP_SHORT};
    const uint32_t lens[] = {24, 24, 24, 12};
    for (int i = 0; i < 4; i++) {
        uint32_t n = virtio_gpu_encode_transfer_to_host_2d(g_req, sizeof(g_req), 1, &part, 1280, 800);
        CHECK(n == 56);
        memset(g_resp, 0, sizeof(g_resp));
        CHECK(virtq_submit(&vq, (uint64_t)(uintptr_t)g_req, n, (uint64_t)(uintptr_t)g_resp, 24) == VIRTIO_OK);
        uint16_t head; uint8_t *rq, *rs; uint32_t rql, rsl;
        CHECK(fake_take(&vq, &d, &head, &rq, &rql, &rs, &rsl) == 1);
        CHECK(rql == 56 && rsl == 24 && ((virtio_gpu_ctrl_hdr_t *)rq)->type == VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);
        set_hdr_type(rs, answers[i]);
        fake_complete(&vq, &d, head, lens[i], 1);
        uint32_t got = 0;
        CHECK(virtq_poll(&vq, &got) == 1);
        CHECK(got == lens[i]);
        CHECK(virtio_gpu_check_nodata(g_resp, got) == expect[i]);
    }
}

/* Edge cases found by mutation testing: each line kills a mutation that
 * survived the tests above (limits at exactly the boundary, NULL guards,
 * the y axis of the damage box). */
static void test_2d_mutations(void) {
    uint8_t b[128];
    CHECK(virtio_gpu_resource_bytes(16384, 1) == 65536);
    CHECK(virtio_gpu_resource_bytes(1, 16384) == 65536);
    virtio_gpu_rect_t r0h = {0, 0, 5, 0};
    CHECK(!virtio_gpu_rect_in_resource(&r0h, 1280, 800));
    virtio_gpu_rect_t ypast = {0, 0, 1280, 801};
    CHECK(!virtio_gpu_rect_in_resource(&ypast, 1280, 800));

    virtio_gpu_rect_t one = {0, 0, 1, 1};
    /* NULL buffer, short cap, resource id 0 and an oversized resource,
     * with an otherwise valid rectangle */
    CHECK(virtio_gpu_encode_attach_backing(NULL, sizeof(b), 1, 0x1000000, 1280u * 800u * 4u, 1280, 800) == 0);
    CHECK(virtio_gpu_encode_set_scanout(NULL, sizeof(b), 0, 1, &one, 1280, 800) == 0);
    CHECK(virtio_gpu_encode_set_scanout(b, 47, 0, 1, &one, 1280, 800) == 0);
    CHECK(virtio_gpu_encode_set_scanout(b, sizeof(b), 0, 0, &one, 1280, 800) == 0);
    CHECK(virtio_gpu_encode_set_scanout(b, sizeof(b), 0, 1, &one, 8192, 8192) == 0);
    CHECK(virtio_gpu_encode_transfer_to_host_2d(NULL, sizeof(b), 1, &one, 1280, 800) == 0);
    CHECK(virtio_gpu_encode_transfer_to_host_2d(b, sizeof(b), 0, &one, 1280, 800) == 0);
    CHECK(virtio_gpu_encode_transfer_to_host_2d(b, sizeof(b), 1, &one, 8192, 8192) == 0);
    CHECK(virtio_gpu_encode_resource_flush(NULL, sizeof(b), 1, &one, 1280, 800) == 0);
    CHECK(virtio_gpu_encode_resource_flush(b, 47, 1, &one, 1280, 800) == 0);
    CHECK(virtio_gpu_encode_resource_flush(b, sizeof(b), 1, &one, 8192, 8192) == 0);
    virtio_gpu_rect_t yover = {0, 0xFFFFFFF0u, 1, 0x20};
    CHECK(virtio_gpu_encode_transfer_to_host_2d(b, sizeof(b), 1, &yover, 1280, 800) == 0);

    /* Stride term alone: x = 0, y = 3 */
    virtio_gpu_rect_t row3 = {0, 3, 10, 1};
    CHECK(virtio_gpu_encode_transfer_to_host_2d(b, sizeof(b), 1, &row3, 1280, 800) == 56);
    CHECK(((virtio_gpu_transfer_to_host_2d_t *)b)->offset == 3ull * 1280 * 4);

    uint8_t resp[24];
    set_hdr_type(resp, 0x11FF);                 /* just below the error range */
    CHECK(virtio_gpu_check_nodata(resp, 24) == VIRTIO_E_RESP_TYPE);

    virtio_gpu_bbox_t bb;
    virtio_gpu_rect_t r;
    virtio_gpu_bbox_reset(&bb);
    virtio_gpu_bbox_add(&bb, 5, 5, 9, 5);       /* empty in y */
    virtio_gpu_bbox_add(&bb, 5, 9, 9, 3);       /* inverted in y */
    CHECK(!virtio_gpu_bbox_rect(&bb, &r));
    virtio_gpu_bbox_add(&bb, 10, 20, 30, 40);
    virtio_gpu_bbox_add(&bb, 15, 10, 50, 25);   /* grows y0 and x1 only */
    CHECK(virtio_gpu_bbox_rect(&bb, &r) && r.x == 10 && r.y == 10 && r.width == 40 && r.height == 30);
    CHECK(!virtio_gpu_bbox_rect(&bb, NULL));
    virtio_gpu_bbox_reset(NULL);                /* must not crash */
    virtio_gpu_bbox_add(NULL, 0, 0, 1, 1);      /* must not crash */
}

/* ============ G3.3 cursor ============ */

static void test_cursor_encode(void) {
    uint8_t b[128];
    CHECK(sizeof(virtio_gpu_update_cursor_t) == 56);
    CHECK(sizeof(virtio_gpu_cursor_pos_t) == 16);

    /* RESOURCE_CREATE_2D with a format */
    memset(b, 0xCC, sizeof(b));
    CHECK(virtio_gpu_encode_resource_create_2d_format(b, sizeof(b), 2, VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM, 64, 64) == 40);
    virtio_gpu_resource_create_2d_t *c = (virtio_gpu_resource_create_2d_t *)b;
    CHECK(c->hdr.type == VIRTIO_GPU_CMD_RESOURCE_CREATE_2D && c->hdr.flags == 0 && c->hdr.fence_id == 0);
    CHECK(c->resource_id == 2 && c->format == 1 && c->width == 64 && c->height == 64);
    CHECK(virtio_gpu_encode_resource_create_2d_format(b, sizeof(b), 2, VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM, 64, 64) == 40);
    CHECK(c->format == 2);
    CHECK(virtio_gpu_encode_resource_create_2d_format(b, sizeof(b), 2, 0, 64, 64) == 0);
    CHECK(virtio_gpu_encode_resource_create_2d_format(b, sizeof(b), 2, 3, 64, 64) == 0);
    CHECK(virtio_gpu_encode_resource_create_2d_format(b, sizeof(b), 2, 67, 64, 64) == 0);
    CHECK(virtio_gpu_encode_resource_create_2d_format(b, sizeof(b), 0, 1, 64, 64) == 0);
    CHECK(virtio_gpu_encode_resource_create_2d_format(b, 39, 2, 1, 64, 64) == 0);
    CHECK(virtio_gpu_encode_resource_create_2d_format(NULL, sizeof(b), 2, 1, 64, 64) == 0);
    CHECK(virtio_gpu_encode_resource_create_2d_format(b, sizeof(b), 2, 1, 0, 64) == 0);
    /* The old encoder still says B8G8R8X8 */
    CHECK(virtio_gpu_encode_resource_create_2d(b, sizeof(b), 1, 1280, 800) == 40 && c->format == 2);

    /* UPDATE_CURSOR / MOVE_CURSOR */
    memset(b, 0xCC, sizeof(b));
    CHECK(virtio_gpu_encode_cursor(b, sizeof(b), VIRTIO_GPU_CMD_UPDATE_CURSOR, 0, 640, 400, 2, 4, 3) == 56);
    virtio_gpu_update_cursor_t *u = (virtio_gpu_update_cursor_t *)b;
    CHECK(u->hdr.type == 0x0300 && u->hdr.flags == 0 && u->hdr.fence_id == 0 && u->hdr.ctx_id == 0);
    CHECK(u->pos.scanout_id == 0 && u->pos.x == 640 && u->pos.y == 400 && u->pos.padding == 0);
    CHECK(u->resource_id == 2 && u->hot_x == 4 && u->hot_y == 3 && u->padding == 0);
    CHECK(b[56] == 0xCC);                       /* nothing written past the request */
    CHECK(virtio_gpu_encode_cursor(b, sizeof(b), VIRTIO_GPU_CMD_MOVE_CURSOR, 1, 0, 0, 2, 0, 0) == 56);
    CHECK(u->hdr.type == 0x0301 && u->pos.scanout_id == 1 && u->resource_id == 2);
    CHECK(virtio_gpu_encode_cursor(b, sizeof(b), VIRTIO_GPU_CMD_UPDATE_CURSOR, 0, 1, 1, 0, 0, 0) == 56);
    CHECK(u->resource_id == 0);                 /* hide */
    /* Limits, at the boundary */
    CHECK(virtio_gpu_encode_cursor(b, sizeof(b), VIRTIO_GPU_CMD_MOVE_CURSOR, 0, 16384, 16384, 2, 63, 63) == 56);
    CHECK(virtio_gpu_encode_cursor(b, sizeof(b), VIRTIO_GPU_CMD_MOVE_CURSOR, 0, 16385, 0, 2, 0, 0) == 0);
    CHECK(virtio_gpu_encode_cursor(b, sizeof(b), VIRTIO_GPU_CMD_MOVE_CURSOR, 0, 0, 16385, 2, 0, 0) == 0);
    CHECK(virtio_gpu_encode_cursor(b, sizeof(b), VIRTIO_GPU_CMD_UPDATE_CURSOR, 0, 0, 0, 2, 64, 0) == 0);
    CHECK(virtio_gpu_encode_cursor(b, sizeof(b), VIRTIO_GPU_CMD_UPDATE_CURSOR, 0, 0, 0, 2, 0, 64) == 0);
    CHECK(virtio_gpu_encode_cursor(b, sizeof(b), VIRTIO_GPU_CMD_UPDATE_CURSOR, 15, 0, 0, 2, 0, 0) == 56);
    CHECK(virtio_gpu_encode_cursor(b, sizeof(b), VIRTIO_GPU_CMD_UPDATE_CURSOR, 16, 0, 0, 2, 0, 0) == 0);
    CHECK(virtio_gpu_encode_cursor(b, sizeof(b), 0x0302, 0, 0, 0, 2, 0, 0) == 0);
    CHECK(virtio_gpu_encode_cursor(b, sizeof(b), VIRTIO_GPU_CMD_RESOURCE_FLUSH, 0, 0, 0, 2, 0, 0) == 0);
    CHECK(virtio_gpu_encode_cursor(b, 55, VIRTIO_GPU_CMD_MOVE_CURSOR, 0, 0, 0, 2, 0, 0) == 0);
    CHECK(virtio_gpu_encode_cursor(NULL, sizeof(b), VIRTIO_GPU_CMD_MOVE_CURSOR, 0, 0, 0, 2, 0, 0) == 0);
}

/* The cursor queue: the device returns the buffer with nothing written
 * (QEMU), or hostile lengths and ids */
static void test_cursor_ring(void) {
    virtq_t vq;
    fake_dev_t d = {0, 0};
    CHECK(virtq_init(&vq, g_qmem, 16) == VIRTIO_OK);
    uint32_t lens[] = {0, 64, 65};
    int expect[] = {1, 1, VIRTIO_E_USED_LEN};
    for (int i = 0; i < 3; i++) {
        uint32_t n = virtio_gpu_encode_cursor(g_req, sizeof(g_req), VIRTIO_GPU_CMD_MOVE_CURSOR, 0, 10, 20, 2, 0, 0);
        CHECK(n == 56);
        CHECK(virtq_submit(&vq, (uint64_t)(uintptr_t)g_req, n, (uint64_t)(uintptr_t)g_resp, 64) == VIRTIO_OK);
        uint16_t head; uint8_t *rq, *rs; uint32_t rql, rsl;
        CHECK(fake_take(&vq, &d, &head, &rq, &rql, &rs, &rsl) == 1);
        CHECK(rql == 56 && rsl == 64 && ((virtio_gpu_update_cursor_t *)rq)->pos.y == 20);
        fake_complete(&vq, &d, head, lens[i], 1);
        uint32_t got = 99;
        CHECK(virtq_poll(&vq, &got) == expect[i]);
        if (expect[i] == 1) CHECK(got == lens[i]);
    }
    /* After the refused completion the request is still in flight: the
     * driver treats that as a failure and falls back; a new submit is busy */
    CHECK(virtq_submit(&vq, (uint64_t)(uintptr_t)g_req, 56, (uint64_t)(uintptr_t)g_resp, 64) == VIRTIO_E_BUSY);
}

int main(void) {
    test_caps();
    test_features();
    test_layout();
    test_ring_honest();
    test_ring_hostile();
    test_display_info();
    test_2d_sizes();
    test_2d_encode();
    test_2d_nodata();
    test_2d_bbox();
    test_2d_ring();
    test_2d_mutations();
    test_cursor_encode();
    test_cursor_ring();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    printf("RESULT: %s\n", g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
