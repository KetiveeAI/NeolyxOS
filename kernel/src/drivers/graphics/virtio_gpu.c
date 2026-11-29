/*
 * NeolyxOS virtio-gpu driver (NXGPU phase G3.1: probe only)
 *
 * See include/drivers/virtio_gpu.h and
 * docs/desktop/proposals/virtio-gpu-display.md. Off unless the loader found
 * \EFI\BOOT\virtiogpu.flg. Every step is logged with [VIRTIO-GPU]; every
 * failure resets the device, so no path leaves it half set up.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include <stdint.h>
#include "drivers/virtio_gpu.h"
#include "drivers/virtio_pci.h"
#include "mm/pmm.h"

extern void serial_puts(const char *s);

#define TAG "[VIRTIO-GPU] "

/* Proposal section 5: bounded poll, 100 ms */
#define VGPU_CMD_TIMEOUT_MS   100u
#define VGPU_QUEUE_WANTED     16u

/* Request at the start of the buffer page, response at RESP_OFF */
#define VGPU_REQ_OFF          0u
#define VGPU_RESP_OFF         1024u

static int g_virtio_gpu_enabled = 0;

void virtio_gpu_set_enabled(int on) {
    g_virtio_gpu_enabled = on ? 1 : 0;
}

typedef struct {
    virtio_pci_dev_t   vd;
    virtio_pci_queue_t ctrl;
    virtio_pci_queue_t cursor;
    uint64_t           buf_page;
} vgpu_probe_t;

/*
 * Reset the device and release everything. If the reset does not complete
 * the device may still DMA into our pages, so they are deliberately leaked
 * (logged) and bus mastering is turned off.
 */
static void vgpu_teardown(vgpu_probe_t *p) {
    if (!p->vd.opened) return;
    if (virtio_pci_reset(&p->vd) == VIRTIO_OK) {
        if (p->ctrl.page)   pmm_free_pages(p->ctrl.page, 1);
        if (p->cursor.page) pmm_free_pages(p->cursor.page, 1);
        if (p->buf_page)    pmm_free_pages(p->buf_page, 1);
        p->ctrl.page = p->cursor.page = p->buf_page = 0;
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

static int vgpu_fail(vgpu_probe_t *p, const char *what, int rc) {
    serial_puts(TAG "ERROR: ");
    serial_puts(what);
    serial_puts(": ");
    serial_puts(vgpu_errstr(rc));
    serial_puts("; probe abandoned, display unchanged\n");
    vgpu_teardown(p);
    return rc < 0 ? rc : VIRTIO_E_DEVICE;
}

int virtio_gpu_probe(void) {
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

    static vgpu_probe_t p;      /* static: keeps the stack small; probe runs once */
    uint8_t *raw = (uint8_t *)&p;
    for (uint32_t i = 0; i < sizeof(p); i++) raw[i] = 0;
    p.vd.tag = TAG;

    int rc = virtio_pci_open(pci, &p.vd);
    if (rc != VIRTIO_OK) return vgpu_fail(&p, "transport", rc);

    if ((rc = virtio_pci_reset(&p.vd)) != VIRTIO_OK) return vgpu_fail(&p, "initial reset", rc);

    uint64_t dev_features = 0;
    if ((rc = virtio_pci_negotiate(&p.vd, &dev_features)) != VIRTIO_OK) {
        return vgpu_fail(&p, "feature negotiation", rc);
    }

    uint32_t num_scanouts = 0, num_capsets = 0;
    if ((rc = virtio_pci_read_cfg32(&p.vd, VIRTIO_GPU_CFG_NUM_SCANOUTS, &num_scanouts)) != VIRTIO_OK) {
        return vgpu_fail(&p, "device config (num_scanouts)", rc);
    }
    if (virtio_pci_read_cfg32(&p.vd, VIRTIO_GPU_CFG_NUM_CAPSETS, &num_capsets) != VIRTIO_OK) {
        num_capsets = 0;    /* informational only */
    }
    serial_puts(TAG "scanouts ");
    virtio_log_dec(num_scanouts);
    serial_puts(", capsets ");
    virtio_log_dec(num_capsets);
    serial_puts("\n");
    if (num_scanouts == 0 || num_scanouts > VIRTIO_GPU_MAX_SCANOUTS) {
        return vgpu_fail(&p, "device config", VIRTIO_E_RESP_DATA);
    }

    if ((rc = virtio_pci_setup_queue(&p.vd, VIRTIO_GPU_QUEUE_CONTROL, VGPU_QUEUE_WANTED, &p.ctrl)) != VIRTIO_OK) {
        return vgpu_fail(&p, "control queue", rc);
    }
    if ((rc = virtio_pci_setup_queue(&p.vd, VIRTIO_GPU_QUEUE_CURSOR, VGPU_QUEUE_WANTED, &p.cursor)) != VIRTIO_OK) {
        return vgpu_fail(&p, "cursor queue", rc);
    }

    p.buf_page = pmm_alloc_pages(1);
    if (p.buf_page == 0) return vgpu_fail(&p, "command buffer", VIRTIO_E_NOMEM);
    if (p.buf_page + VIRTQ_PAGE_SIZE > 0x100000000ull) {
        return vgpu_fail(&p, "command buffer outside the identity map", VIRTIO_E_NOMEM);
    }
    uint8_t *buf = (uint8_t *)(uintptr_t)p.buf_page;
    for (uint32_t i = 0; i < VIRTQ_PAGE_SIZE; i++) buf[i] = 0;

    if ((rc = virtio_pci_driver_ok(&p.vd)) != VIRTIO_OK) return vgpu_fail(&p, "DRIVER_OK", rc);
    serial_puts(TAG "DRIVER_OK\n");

    uint32_t req_len = virtio_gpu_encode_get_display_info(buf + VGPU_REQ_OFF,
                                                          VGPU_RESP_OFF - VGPU_REQ_OFF);
    const uint32_t resp_len = (uint32_t)sizeof(virtio_gpu_resp_display_info_t);
    if (req_len == 0) return vgpu_fail(&p, "encode GET_DISPLAY_INFO", VIRTIO_E_INVAL);

    rc = virtq_submit(&p.ctrl.vq, p.buf_page + VGPU_REQ_OFF, req_len,
                      p.buf_page + VGPU_RESP_OFF, resp_len);
    if (rc != VIRTIO_OK) return vgpu_fail(&p, "submit GET_DISPLAY_INFO", rc);
    virtio_pci_notify(&p.vd, &p.ctrl);

    uint32_t got = 0;
    uint64_t waited = 0;
    rc = virtio_pci_wait(&p.vd, &p.ctrl, VGPU_CMD_TIMEOUT_MS, &got, &waited);
    if (rc != VIRTIO_OK) return vgpu_fail(&p, "GET_DISPLAY_INFO", rc);

    serial_puts(TAG "GET_DISPLAY_INFO answered in ");
    virtio_log_dec(waited);
    serial_puts(" ms, ");
    virtio_log_dec(got);
    serial_puts(" bytes, ");
    serial_puts(virtio_gpu_resp_name(virtio_gpu_resp_type(buf + VGPU_RESP_OFF, got)));
    serial_puts("\n");

    virtio_gpu_display_t disp;
    rc = virtio_gpu_check_display_info(buf + VGPU_RESP_OFF, got, num_scanouts, &disp);
    if (rc != VIRTIO_OK) return vgpu_fail(&p, "display info", rc);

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

    vgpu_teardown(&p);
    if (p.vd.opened || p.ctrl.page) return VIRTIO_E_DEVICE;    /* reset failed (logged) */
    serial_puts(TAG "probe complete; display unchanged (GOP framebuffer)\n");
    return VIRTIO_GPU_PROBE_OK;
}
