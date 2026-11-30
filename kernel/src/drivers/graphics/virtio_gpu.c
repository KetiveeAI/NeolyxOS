/*
 * NeolyxOS virtio-gpu driver (NXGPU phases G3.1 probe, G3.2 2D display)
 *
 * See include/drivers/virtio_gpu.h and
 * docs/desktop/proposals/virtio-gpu-display.md. Off unless the loader found
 * \EFI\BOOT\virtiogpu.flg. Every step is logged with [VIRTIO-GPU]; every
 * failure resets the device, so no path leaves it half set up, and the GOP
 * framebuffer is the screen again.
 *
 * Test-only build switches (never set in a normal build; each one logs a
 * WARNING at boot when compiled in):
 *   VIRTIO_GPU_TEST_FORCE_ON      enable without the loader flag, for a
 *                                 kernel booted by a loader that cannot set
 *                                 it (ops #30)
 *   VIRTIO_GPU_TEST_FAIL_AFTER=N  flush N is queued but never notified, so
 *                                 the device really never answers and the
 *                                 timeout and fallback path runs
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include <stdint.h>
#include "drivers/virtio_gpu.h"
#include "drivers/virtio_pci.h"
#include "mm/pmm.h"

extern void serial_puts(const char *s);

extern uint64_t g_framebuffer_addr;
extern uint32_t g_framebuffer_width;
extern uint32_t g_framebuffer_height;
extern uint32_t g_framebuffer_pitch;

#define TAG "[VIRTIO-GPU] "

/* Proposal section 5: bounded poll, 100 ms */
#define VGPU_CMD_TIMEOUT_MS   100u
#define VGPU_QUEUE_WANTED     16u

/* Request at the start of the buffer page, response at RESP_OFF */
#define VGPU_REQ_OFF          0u
#define VGPU_RESP_OFF         1024u

#define VGPU_RESOURCE_ID      1u
#define VGPU_SCANOUT          0u
#define VGPU_IDENTITY_LIMIT   0x100000000ull

#ifdef VIRTIO_GPU_TEST_FORCE_ON
static int g_virtio_gpu_enabled = 1;
#else
static int g_virtio_gpu_enabled = 0;
#endif

void virtio_gpu_set_enabled(int on) {
#ifdef VIRTIO_GPU_TEST_FORCE_ON
    (void)on;
    g_virtio_gpu_enabled = 1;
#else
    g_virtio_gpu_enabled = on ? 1 : 0;
#endif
}

typedef struct {
    virtio_pci_dev_t   vd;
    virtio_pci_queue_t ctrl;
    virtio_pci_queue_t cursor;
    uint64_t           buf_page;
    /* G3.2 display state */
    uint64_t           backing;         /* physical = virtual (identity map) */
    uint64_t           backing_pages;
    uint32_t           width, height;   /* resource = GOP framebuffer size */
    int                ready;           /* probe done, device at DRIVER_OK */
    int                active;          /* scanout set up, frames go here */
    int                dead;            /* failed once: GOP for the rest of the boot */
    /* flush statistics */
    uint64_t           flushes;
    uint64_t           flush_us_total;
    uint64_t           flush_us_max;
} vgpu_t;

static vgpu_t g;    /* one device; probe runs once at boot */

/*
 * Reset the device and release everything. If the reset does not complete
 * the device may still DMA into our pages, so they are deliberately leaked
 * (logged) and bus mastering is turned off. Either way the virtio display
 * is inactive afterwards.
 */
static void vgpu_teardown(vgpu_t *p) {
    p->active = 0;
    p->ready = 0;
    p->dead = 1;
    if (!p->vd.opened) return;
    if (virtio_pci_reset(&p->vd) == VIRTIO_OK) {
        if (p->ctrl.page)   pmm_free_pages(p->ctrl.page, 1);
        if (p->cursor.page) pmm_free_pages(p->cursor.page, 1);
        if (p->buf_page)    pmm_free_pages(p->buf_page, 1);
        if (p->backing)     pmm_free_pages(p->backing, (size_t)p->backing_pages);
        p->ctrl.page = p->cursor.page = p->buf_page = p->backing = 0;
        p->backing_pages = 0;
        virtio_pci_close(&p->vd);
        serial_puts(TAG "device reset, pages freed\n");
        return;
    }
    pci_device_t *d = p->vd.pci;
    uint16_t cmd = pci_read_config16(d->bus, d->device, d->function, PCI_COMMAND);
    pci_write_config16(d->bus, d->device, d->function, PCI_COMMAND,
                       (uint16_t)(cmd & ~PCI_CMD_BUS_MASTER));
    p->vd.opened = 0;
    serial_puts(TAG "ERROR: reset failed; bus mastering disabled and its pages left "
                "allocated so the device cannot write into reused memory\n");
}

static void vgpu_log_bdf(const pci_device_t *d) {
    virtio_log_hex(d->bus, 2);
    serial_puts(":");
    virtio_log_hex(d->device, 2);
    serial_puts(".");
    virtio_log_hex(d->function, 1);
}

static const char *vgpu_errstr(int rc) {
    switch (rc) {
        case VIRTIO_E_TIMEOUT: return "timed out";
        case VIRTIO_E_NOMEM:   return "out of memory";
        case VIRTIO_E_DEVICE:  return "device refused";
        default:               return virtio_strerror(rc);
    }
}

static int vgpu_fail(vgpu_t *p, const char *what, int rc) {
    serial_puts(TAG "ERROR: ");
    serial_puts(what);
    serial_puts(": ");
    serial_puts(vgpu_errstr(rc));
    serial_puts("; virtio display off, GOP framebuffer is the screen\n");
    vgpu_teardown(p);
    return rc < 0 ? rc : VIRTIO_E_DEVICE;
}

/*
 * Send the request already encoded at VGPU_REQ_OFF (@req_len bytes) on the
 * control queue and wait for an OK_NODATA answer. @us_out (may be NULL)
 * receives the round trip in microseconds. Does not tear down on failure.
 */
static int vgpu_cmd_nodata(vgpu_t *p, uint32_t req_len, int notify, uint64_t *us_out) {
    if (req_len == 0) return VIRTIO_E_INVAL;
    uint8_t *buf = (uint8_t *)(uintptr_t)p->buf_page;
    for (uint32_t i = 0; i < sizeof(virtio_gpu_ctrl_hdr_t); i++) buf[VGPU_RESP_OFF + i] = 0;

    int rc = virtq_submit(&p->ctrl.vq, p->buf_page + VGPU_REQ_OFF, req_len,
                          p->buf_page + VGPU_RESP_OFF, (uint32_t)sizeof(virtio_gpu_ctrl_hdr_t));
    if (rc != VIRTIO_OK) return rc;
    if (notify) virtio_pci_notify(&p->vd, &p->ctrl);

    uint32_t got = 0;
    rc = virtio_pci_wait(&p->vd, &p->ctrl, VGPU_CMD_TIMEOUT_MS, &got, us_out);
    if (rc != VIRTIO_OK) return rc;
    rc = virtio_gpu_check_nodata(buf + VGPU_RESP_OFF, got);
    if (rc == VIRTIO_E_RESP_ERR || rc == VIRTIO_E_RESP_TYPE) {
        serial_puts(TAG "device answered ");
        serial_puts(virtio_gpu_resp_name(virtio_gpu_resp_type(buf + VGPU_RESP_OFF, got)));
        serial_puts("\n");
    }
    return rc;
}

/* TRANSFER_TO_HOST_2D + RESOURCE_FLUSH of @r; adds both round trips to @us */
static int vgpu_push(vgpu_t *p, const virtio_gpu_rect_t *r, int notify, uint64_t *us) {
    uint8_t *req = (uint8_t *)(uintptr_t)p->buf_page + VGPU_REQ_OFF;
    const uint32_t cap = VGPU_RESP_OFF - VGPU_REQ_OFF;
    uint64_t t1 = 0, t2 = 0;
    int rc = vgpu_cmd_nodata(p, virtio_gpu_encode_transfer_to_host_2d(req, cap, VGPU_RESOURCE_ID, r,
                                                                     p->width, p->height),
                             notify, &t1);
    if (rc == VIRTIO_OK) {
        rc = vgpu_cmd_nodata(p, virtio_gpu_encode_resource_flush(req, cap, VGPU_RESOURCE_ID, r,
                                                                p->width, p->height),
                             1, &t2);
    }
    if (us) *us = t1 + t2;
    return rc;
}

/*
 * G3.2 setup, after GET_DISPLAY_INFO: resource, backing, screen copy,
 * scanout, first flush. On failure the caller tears down.
 */
static int vgpu_display_start(vgpu_t *p, const char **what) {
    uint32_t w = g_framebuffer_width, h = g_framebuffer_height;
    *what = "GOP framebuffer";
    if (!g_framebuffer_addr || g_framebuffer_pitch < (uint64_t)w * 4u) return VIRTIO_E_INVAL;
    uint64_t bytes = virtio_gpu_resource_bytes(w, h);
    *what = "resource size (limit 64 MiB)";
    if (bytes == 0) return VIRTIO_E_INVAL;
    p->width = w;
    p->height = h;

    uint8_t *req = (uint8_t *)(uintptr_t)p->buf_page + VGPU_REQ_OFF;
    const uint32_t cap = VGPU_RESP_OFF - VGPU_REQ_OFF;
    int rc;

    *what = "RESOURCE_CREATE_2D";
    rc = vgpu_cmd_nodata(p, virtio_gpu_encode_resource_create_2d(req, cap, VGPU_RESOURCE_ID, w, h), 1, 0);
    if (rc != VIRTIO_OK) return rc;

    /* One contiguous run; a scatter list for fragmented memory is later work */
    *what = "backing store";
    uint64_t pages = (bytes + VIRTQ_PAGE_SIZE - 1) / VIRTQ_PAGE_SIZE;
    p->backing = pmm_alloc_pages((size_t)pages);
    if (p->backing == 0) return VIRTIO_E_NOMEM;
    p->backing_pages = pages;
    if (p->backing + pages * VIRTQ_PAGE_SIZE > VGPU_IDENTITY_LIMIT) {
        *what = "backing store outside the identity map";
        return VIRTIO_E_NOMEM;
    }

    /* Start from what is on screen now, so the switch is invisible */
    const uint8_t *gop = (const uint8_t *)(uintptr_t)g_framebuffer_addr;
    uint8_t *dst = (uint8_t *)(uintptr_t)p->backing;
    const uint64_t row = (uint64_t)w * 4u;
    for (uint32_t y = 0; y < h; y++) {
        const uint64_t *s = (const uint64_t *)(gop + (uint64_t)y * g_framebuffer_pitch);
        uint64_t *d = (uint64_t *)(dst + (uint64_t)y * row);
        for (uint64_t i = 0; i < row / 8u; i++) d[i] = s[i];
        if (row & 4u) ((uint32_t *)d)[row / 4u - 1u] = ((const uint32_t *)s)[row / 4u - 1u];
    }
    /* The device gets whole pages: clear the unused tail of the last one */
    for (uint64_t i = bytes; i < pages * VIRTQ_PAGE_SIZE; i++) dst[i] = 0;

    *what = "RESOURCE_ATTACH_BACKING";
    rc = vgpu_cmd_nodata(p, virtio_gpu_encode_attach_backing(req, cap, VGPU_RESOURCE_ID, p->backing,
                                                             (uint32_t)(pages * VIRTQ_PAGE_SIZE), w, h),
                         1, 0);
    if (rc != VIRTIO_OK) return rc;

    virtio_gpu_rect_t full = {0, 0, w, h};
    *what = "first TRANSFER_TO_HOST_2D / RESOURCE_FLUSH";
    uint64_t us = 0;
    /* Contents first, then the scanout, so the head never shows an empty resource */
    rc = vgpu_cmd_nodata(p, virtio_gpu_encode_transfer_to_host_2d(req, cap, VGPU_RESOURCE_ID, &full, w, h),
                         1, &us);
    if (rc != VIRTIO_OK) return rc;

    *what = "SET_SCANOUT";
    rc = vgpu_cmd_nodata(p, virtio_gpu_encode_set_scanout(req, cap, VGPU_SCANOUT, VGPU_RESOURCE_ID,
                                                          &full, w, h),
                         1, 0);
    if (rc != VIRTIO_OK) return rc;

    *what = "first RESOURCE_FLUSH";
    rc = vgpu_cmd_nodata(p, virtio_gpu_encode_resource_flush(req, cap, VGPU_RESOURCE_ID, &full, w, h),
                         1, 0);
    if (rc != VIRTIO_OK) return rc;

    serial_puts(TAG "resource ");
    virtio_log_dec(VGPU_RESOURCE_ID);
    serial_puts(": ");
    virtio_log_dec(w);
    serial_puts("x");
    virtio_log_dec(h);
    serial_puts(" B8G8R8X8, backing ");
    virtio_log_dec(pages);
    serial_puts(" pages at ");
    virtio_log_hex(p->backing, 16);
    serial_puts(", full-screen transfer ");
    virtio_log_dec(us);
    serial_puts(" us\n");
    p->active = 1;
    return VIRTIO_OK;
}

int virtio_gpu_display_active(void) {
    return g.active;
}

/*
 * The scanout is set up on the first frame rather than at probe time: the
 * GOP framebuffer globals and the kernel's own page tables only exist once
 * the kernel is about to start the desktop, and doing it here needs no
 * change to the boot sequence. Runs in syscall context, interrupts off;
 * waits are bounded by the clock calibrated at probe time.
 */
static void vgpu_start_if_ready(void) {
    if (!g.ready || g.active || g.dead) return;
    serial_puts(TAG "first frame: setting up the scanout\n");
    const char *what = "display setup";
    int rc = vgpu_display_start(&g, &what);
    if (rc != VIRTIO_OK) {
        (void)vgpu_fail(&g, what, rc);
        return;
    }
    serial_puts(TAG "display active: scanout 0 shows the resource; fb.flip and "
                "fb.flip_rects present through virtio, GOP is the fallback\n");
}

uint8_t *virtio_gpu_display_target(uint32_t *pitch_out) {
    if (!pitch_out) return 0;
    vgpu_start_if_ready();
    if (!g.active) return 0;
    *pitch_out = g.width * 4u;
    return (uint8_t *)(uintptr_t)g.backing;
}

/*
 * Copy the backing store (the last complete frame, cursor included) to the
 * GOP framebuffer, so the screen is right the moment virtio is switched
 * off, whatever the caller passed. Only reads the backing store, which the
 * device also only reads, so it is safe before the reset.
 */
static void vgpu_repaint_gop(const vgpu_t *p) {
    if (!p->backing || !g_framebuffer_addr || p->width != g_framebuffer_width ||
        p->height != g_framebuffer_height || g_framebuffer_pitch < (uint64_t)p->width * 4u) {
        serial_puts(TAG "ERROR: cannot repaint the GOP framebuffer (size changed or no backing)\n");
        return;
    }
    const uint8_t *src = (const uint8_t *)(uintptr_t)p->backing;
    uint8_t *gop = (uint8_t *)(uintptr_t)g_framebuffer_addr;
    const uint64_t row = (uint64_t)p->width * 4u;
    for (uint32_t y = 0; y < p->height; y++) {
        const uint32_t *s = (const uint32_t *)(src + (uint64_t)y * row);
        volatile uint32_t *d = (volatile uint32_t *)(gop + (uint64_t)y * g_framebuffer_pitch);
        for (uint32_t x = 0; x < p->width; x++) d[x] = s[x];
    }
}

/* Switch to the GOP framebuffer for the rest of the boot (logged by caller) */
static void vgpu_fall_back(vgpu_t *p) {
    vgpu_repaint_gop(p);
    vgpu_teardown(p);
    serial_puts(TAG "GOP framebuffer repainted from the last frame; it is the display now\n");
}

static void vgpu_log_stats(void) {
    serial_puts(TAG "flush ");
    virtio_log_dec(g.flushes);
    serial_puts(": average ");
    virtio_log_dec(g.flush_us_total / g.flushes);
    serial_puts(" us, max ");
    virtio_log_dec(g.flush_us_max);
    serial_puts(" us (transfer + flush round trips)\n");
}

int virtio_gpu_display_flush(const virtio_gpu_bbox_t *damage) {
    if (!g.active || !damage) return VIRTIO_E_INVAL;
    virtio_gpu_rect_t r;
    if (!virtio_gpu_bbox_rect(damage, &r)) return VIRTIO_OK;
    if (!virtio_gpu_rect_in_resource(&r, g.width, g.height)) {
        /* Callers clip, so this means the screen size changed under us */
        serial_puts(TAG "ERROR: damage outside the resource; falling back to the GOP framebuffer\n");
        vgpu_fall_back(&g);
        return VIRTIO_E_INVAL;
    }

    int notify = 1;
#ifdef VIRTIO_GPU_TEST_FAIL_AFTER
    if (g.flushes + 1 == (uint64_t)(VIRTIO_GPU_TEST_FAIL_AFTER)) {
        serial_puts(TAG "TEST: flush not notified, forcing a timeout\n");
        notify = 0;
    }
#endif
    uint64_t us = 0;
    int rc = vgpu_push(&g, &r, notify, &us);
    if (rc != VIRTIO_OK) {
        serial_puts(TAG "ERROR: flush ");
        virtio_log_dec(g.flushes + 1);
        serial_puts(" failed: ");
        serial_puts(vgpu_errstr(rc));
        serial_puts(" after ");
        virtio_log_dec(us);
        serial_puts(" us; falling back to the GOP framebuffer for the rest of this boot\n");
        if (g.flushes) vgpu_log_stats();
        vgpu_fall_back(&g);
        return rc;
    }

    g.flushes++;
    g.flush_us_total += us;
    if (us > g.flush_us_max) g.flush_us_max = us;
    if (g.flushes == 1 || g.flushes == 10 || g.flushes == 100 || g.flushes == 1000 ||
        g.flushes % 10000 == 0) {
        vgpu_log_stats();
    }
    return VIRTIO_OK;
}

int virtio_gpu_probe(void) {
#ifdef VIRTIO_GPU_TEST_FORCE_ON
    serial_puts(TAG "WARNING: test build, enabled without the loader flag\n");
#endif
#ifdef VIRTIO_GPU_TEST_FAIL_AFTER
    serial_puts(TAG "WARNING: test build, flush ");
    virtio_log_dec((uint64_t)(VIRTIO_GPU_TEST_FAIL_AFTER));
    serial_puts(" will be forced to time out\n");
#endif
    if (!g_virtio_gpu_enabled) {
        serial_puts(TAG "off (no \\EFI\\BOOT\\virtiogpu.flg); not probing\n");
        return VIRTIO_GPU_PROBE_DISABLED;
    }

    pci_device_t *pci = pci_find_device(VIRTIO_PCI_VENDOR_ID, VIRTIO_PCI_DEVICE_GPU);
    if (!pci) {
        serial_puts(TAG "enabled, but no virtio-gpu device (1AF4:1050) found\n");
        return VIRTIO_GPU_PROBE_NO_DEVICE;
    }

    serial_puts(TAG "found 1AF4:1050 at ");
    vgpu_log_bdf(pci);
    serial_puts(" rev ");
    virtio_log_dec(pci->revision);
    serial_puts(", subsystem ");
    virtio_log_hex(pci->subsystem_vendor, 4);
    serial_puts(":");
    virtio_log_hex(pci->subsystem_id, 4);
    serial_puts("\n");

    /* Interrupts are on here: calibrate the clock that bounds every wait,
     * including the ones inside fb.flip, which runs with them off. Without
     * it a wait there would end only by the spin cap, which for the reset
     * loop (an MMIO read per spin) can take tens of seconds: refuse. */
    if (virtio_pci_clock_init() == 0) {
        serial_puts(TAG "ERROR: no calibrated clock to bound waits inside syscalls; "
                    "not using the device, GOP framebuffer stays the display\n");
        return VIRTIO_E_DEVICE;
    }

    vgpu_t *p = &g;
    uint8_t *raw = (uint8_t *)p;
    for (uint32_t i = 0; i < sizeof(*p); i++) raw[i] = 0;
    p->vd.tag = TAG;

    int rc = virtio_pci_open(pci, &p->vd);
    if (rc != VIRTIO_OK) return vgpu_fail(p, "transport", rc);

    if ((rc = virtio_pci_reset(&p->vd)) != VIRTIO_OK) return vgpu_fail(p, "initial reset", rc);

    uint64_t dev_features = 0;
    if ((rc = virtio_pci_negotiate(&p->vd, &dev_features)) != VIRTIO_OK) {
        return vgpu_fail(p, "feature negotiation", rc);
    }

    uint32_t num_scanouts = 0, num_capsets = 0;
    if ((rc = virtio_pci_read_cfg32(&p->vd, VIRTIO_GPU_CFG_NUM_SCANOUTS, &num_scanouts)) != VIRTIO_OK) {
        return vgpu_fail(p, "device config (num_scanouts)", rc);
    }
    if (virtio_pci_read_cfg32(&p->vd, VIRTIO_GPU_CFG_NUM_CAPSETS, &num_capsets) != VIRTIO_OK) {
        num_capsets = 0;    /* informational only */
    }
    serial_puts(TAG "scanouts ");
    virtio_log_dec(num_scanouts);
    serial_puts(", capsets ");
    virtio_log_dec(num_capsets);
    serial_puts("\n");
    if (num_scanouts == 0 || num_scanouts > VIRTIO_GPU_MAX_SCANOUTS) {
        return vgpu_fail(p, "device config", VIRTIO_E_RESP_DATA);
    }

    if ((rc = virtio_pci_setup_queue(&p->vd, VIRTIO_GPU_QUEUE_CONTROL, VGPU_QUEUE_WANTED, &p->ctrl)) != VIRTIO_OK) {
        return vgpu_fail(p, "control queue", rc);
    }
    if ((rc = virtio_pci_setup_queue(&p->vd, VIRTIO_GPU_QUEUE_CURSOR, VGPU_QUEUE_WANTED, &p->cursor)) != VIRTIO_OK) {
        return vgpu_fail(p, "cursor queue", rc);
    }

    p->buf_page = pmm_alloc_pages(1);
    if (p->buf_page == 0) return vgpu_fail(p, "command buffer", VIRTIO_E_NOMEM);
    if (p->buf_page + VIRTQ_PAGE_SIZE > VGPU_IDENTITY_LIMIT) {
        return vgpu_fail(p, "command buffer outside the identity map", VIRTIO_E_NOMEM);
    }
    uint8_t *buf = (uint8_t *)(uintptr_t)p->buf_page;
    for (uint32_t i = 0; i < VIRTQ_PAGE_SIZE; i++) buf[i] = 0;

    if ((rc = virtio_pci_driver_ok(&p->vd)) != VIRTIO_OK) return vgpu_fail(p, "DRIVER_OK", rc);
    serial_puts(TAG "DRIVER_OK\n");

    uint32_t req_len = virtio_gpu_encode_get_display_info(buf + VGPU_REQ_OFF,
                                                          VGPU_RESP_OFF - VGPU_REQ_OFF);
    const uint32_t resp_len = (uint32_t)sizeof(virtio_gpu_resp_display_info_t);
    if (req_len == 0) return vgpu_fail(p, "encode GET_DISPLAY_INFO", VIRTIO_E_INVAL);

    rc = virtq_submit(&p->ctrl.vq, p->buf_page + VGPU_REQ_OFF, req_len,
                      p->buf_page + VGPU_RESP_OFF, resp_len);
    if (rc != VIRTIO_OK) return vgpu_fail(p, "submit GET_DISPLAY_INFO", rc);
    virtio_pci_notify(&p->vd, &p->ctrl);

    uint32_t got = 0;
    uint64_t waited_us = 0;
    rc = virtio_pci_wait(&p->vd, &p->ctrl, VGPU_CMD_TIMEOUT_MS, &got, &waited_us);
    if (rc != VIRTIO_OK) return vgpu_fail(p, "GET_DISPLAY_INFO", rc);

    serial_puts(TAG "GET_DISPLAY_INFO answered in ");
    virtio_log_dec(waited_us);
    serial_puts(" us, ");
    virtio_log_dec(got);
    serial_puts(" bytes, ");
    serial_puts(virtio_gpu_resp_name(virtio_gpu_resp_type(buf + VGPU_RESP_OFF, got)));
    serial_puts("\n");

    virtio_gpu_display_t disp;
    rc = virtio_gpu_check_display_info(buf + VGPU_RESP_OFF, got, num_scanouts, &disp);
    if (rc != VIRTIO_OK) return vgpu_fail(p, "display info", rc);

    if (disp.enabled_count == 0) {
        serial_puts(TAG "no scanout enabled (no display attached)\n");
    }
    for (uint32_t i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; i++) {
        if (!(disp.enabled_mask & (1u << i))) continue;
        serial_puts(TAG "scanout ");
        virtio_log_dec(i);
        serial_puts(": ");
        virtio_log_dec(disp.rect[i].width);
        serial_puts("x");
        virtio_log_dec(disp.rect[i].height);
        serial_puts(" at ");
        virtio_log_dec(disp.rect[i].x);
        serial_puts(",");
        virtio_log_dec(disp.rect[i].y);
        serial_puts("\n");
    }
    if (!(disp.enabled_mask & (1u << VGPU_SCANOUT))) {
        return vgpu_fail(p, "scanout 0 not enabled", VIRTIO_E_RESP_DATA);
    }

    p->ready = 1;
    serial_puts(TAG "ready; the scanout is set up on the first fb.flip / fb.flip_rects\n");
    return VIRTIO_GPU_PROBE_OK;
}
