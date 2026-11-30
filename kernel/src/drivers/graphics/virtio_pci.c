/*
 * NeolyxOS virtio 1.x PCI transport (modern devices only)
 *
 * See include/drivers/virtio_pci.h. Register access only; every value the
 * device reports is checked by virtio_proto.c before use.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include <stdint.h>
#include "drivers/virtio_pci.h"
#include "drivers/pit.h"
#include "mm/pmm.h"

extern void serial_puts(const char *s);
extern void serial_putc(char c);

/* Identity map limit: the kernel maps physical 0-4 GB, so queue pages must
 * lie below it (pmm only hands out RAM there, checked anyway). */
#define VIO_IDENTITY_LIMIT   0x100000000ull

/* Absolute spin bound for waits, in case the PIT is not ticking yet. */
#define VIO_SPIN_CAP         20000000ull
#define VIO_RESET_TIMEOUT_MS 100u

/* ============ Logging ============ */

void virtio_log_hex(uint64_t v, int digits) {
    static const char hex[] = "0123456789ABCDEF";
    if (digits < 1) digits = 1;
    if (digits > 16) digits = 16;
    for (int i = (digits - 1) * 4; i >= 0; i -= 4) serial_putc(hex[(v >> i) & 0xF]);
}

void virtio_log_dec(uint64_t v) {
    char buf[21];
    int n = 0;
    do { buf[n++] = (char)('0' + (v % 10)); v /= 10; } while (v && n < 20);
    while (n > 0) serial_putc(buf[--n]);
}

static void vlog(const virtio_pci_dev_t *vd, const char *msg) {
    serial_puts(vd && vd->tag ? vd->tag : "[VIRTIO] ");
    serial_puts(msg);
}

/* ============ MMIO ============ */

static inline uint8_t  mr8 (volatile uint8_t *b, uint32_t o) { return *(volatile uint8_t  *)(b + o); }
static inline uint16_t mr16(volatile uint8_t *b, uint32_t o) { return *(volatile uint16_t *)(b + o); }
static inline uint32_t mr32(volatile uint8_t *b, uint32_t o) { return *(volatile uint32_t *)(b + o); }
static inline void mw8 (volatile uint8_t *b, uint32_t o, uint8_t v)  { *(volatile uint8_t  *)(b + o) = v; }
static inline void mw16(volatile uint8_t *b, uint32_t o, uint16_t v) { *(volatile uint16_t *)(b + o) = v; }
static inline void mw32(volatile uint8_t *b, uint32_t o, uint32_t v) { *(volatile uint32_t *)(b + o) = v; }
static inline void mw64(volatile uint8_t *b, uint32_t o, uint64_t v) {
    mw32(b, o, (uint32_t)v);
    mw32(b, o + 4, (uint32_t)(v >> 32));
}

uint8_t virtio_pci_status(virtio_pci_dev_t *vd) {
    if (!vd || !vd->opened) return 0;
    return mr8(vd->common, VIRTIO_COMMON_STATUS);
}

/* ============ Open / close ============ */

/* Resolve one parsed capability to a pointer; checks BAR, bounds, mapping. */
static int vio_map_cap(virtio_pci_dev_t *vd, const virtio_cap_t *cap, uint32_t min_len,
                       volatile uint8_t **out) {
    *out = 0;
    const pci_bar_t *bar = pci_get_bar(vd->pci, cap->bar);
    if (!bar || bar->type != PCI_BAR_MEM) {
        vlog(vd, "ERROR: capability names a missing or I/O BAR ");
        virtio_log_dec(cap->bar);
        serial_puts("\n");
        return VIRTIO_E_CAP;
    }
    if (virtio_cap_fits_bar(cap, bar->size, min_len) != VIRTIO_OK) {
        vlog(vd, "ERROR: capability structure outside BAR");
        virtio_log_dec(cap->bar);
        serial_puts(" (offset 0x");
        virtio_log_hex(cap->offset, 8);
        serial_puts(" length 0x");
        virtio_log_hex(cap->length, 8);
        serial_puts(" BAR size 0x");
        virtio_log_hex(bar->size, 16);
        serial_puts(")\n");
        return VIRTIO_E_CAP;
    }
    volatile void *base = 0;
    if (pci_bar_map(vd->pci, cap->bar, &base) != 0 || !base) {
        vlog(vd, "ERROR: BAR");
        virtio_log_dec(cap->bar);
        serial_puts(" is not mapped\n");
        return VIRTIO_E_CAP;
    }
    *out = (volatile uint8_t *)base + cap->offset;
    return VIRTIO_OK;
}

int virtio_pci_open(pci_device_t *pci, virtio_pci_dev_t *vd) {
    if (!pci || !vd) return VIRTIO_E_INVAL;
    const char *tag = vd->tag;
    uint8_t *raw = (uint8_t *)vd;
    for (uint32_t i = 0; i < sizeof(*vd); i++) raw[i] = 0;
    vd->tag = tag;
    vd->pci = pci;

    virtio_cap_t common = {0}, notify = {0}, isr = {0}, devcfg = {0};
    int have_common = 0, have_notify = 0, have_isr = 0, have_devcfg = 0;

    /* The spec lets a device list several structures of one type, in order
     * of preference; the driver uses the first it can use. */
    uint8_t off = 0;
    for (int n = 0; n < 48; n++) {
        off = pci_find_next_cap(pci, off, PCI_CAP_ID_VNDR);
        if (!off) break;
        uint8_t bytes[VIRTIO_PCI_NOTIFY_CAP_LEN];
        size_t avail = (off <= 256 - VIRTIO_PCI_NOTIFY_CAP_LEN) ? VIRTIO_PCI_NOTIFY_CAP_LEN
                                                               : (size_t)(256 - off);
        for (size_t i = 0; i < avail; i++) {
            bytes[i] = pci_read_config8(pci->bus, pci->device, pci->function, (uint8_t)(off + i));
        }
        virtio_cap_t c;
        if (virtio_parse_cap(bytes, avail, &c) != VIRTIO_OK) {
            vlog(vd, "WARNING: skipping malformed vendor capability at 0x");
            virtio_log_hex(off, 2);
            serial_puts("\n");
            continue;
        }
        switch (c.cfg_type) {
            case VIRTIO_PCI_CAP_COMMON_CFG: if (!have_common) { common = c; have_common = 1; } break;
            case VIRTIO_PCI_CAP_NOTIFY_CFG: if (!have_notify) { notify = c; have_notify = 1; } break;
            case VIRTIO_PCI_CAP_ISR_CFG:    if (!have_isr)    { isr = c;    have_isr = 1; }    break;
            case VIRTIO_PCI_CAP_DEVICE_CFG: if (!have_devcfg) { devcfg = c; have_devcfg = 1; } break;
            default: break;   /* PCI_CFG, shared memory: not used */
        }
    }
    if (!have_common || !have_notify || !have_isr || !have_devcfg) {
        vlog(vd, "ERROR: missing virtio capabilities (common/notify/isr/device = ");
        virtio_log_dec(have_common); serial_puts("/");
        virtio_log_dec(have_notify); serial_puts("/");
        virtio_log_dec(have_isr);    serial_puts("/");
        virtio_log_dec(have_devcfg); serial_puts("); not a modern virtio device\n");
        return VIRTIO_E_CAP;
    }

    int rc;
    if ((rc = vio_map_cap(vd, &common, VIRTIO_COMMON_CFG_MIN_LEN, &vd->common)) != VIRTIO_OK) return rc;
    if ((rc = vio_map_cap(vd, &notify, 2, &vd->notify)) != VIRTIO_OK) return rc;
    if ((rc = vio_map_cap(vd, &isr, 1, &vd->isr)) != VIRTIO_OK) return rc;
    if ((rc = vio_map_cap(vd, &devcfg, 1, &vd->device_cfg)) != VIRTIO_OK) return rc;
    vd->notify_cap = notify;
    vd->device_cfg_len = devcfg.length;

    vlog(vd, "common BAR");
    virtio_log_dec(common.bar);
    serial_puts("+0x");
    virtio_log_hex(common.offset, 4);
    serial_puts(", notify BAR");
    virtio_log_dec(notify.bar);
    serial_puts("+0x");
    virtio_log_hex(notify.offset, 4);
    serial_puts(" (multiplier ");
    virtio_log_dec(notify.notify_mult);
    serial_puts("), device config ");
    virtio_log_dec(devcfg.length);
    serial_puts(" bytes\n");

    /* Memory decode and DMA on; INTx off (polled driver, no handler) */
    vd->saved_command = pci_read_config16(pci->bus, pci->device, pci->function, PCI_COMMAND);
    uint16_t cmd = (uint16_t)(vd->saved_command | PCI_CMD_MEM_SPACE | PCI_CMD_BUS_MASTER |
                              PCI_CMD_INT_DISABLE);
    pci_write_config16(pci->bus, pci->device, pci->function, PCI_COMMAND, cmd);
    vd->opened = 1;
    return VIRTIO_OK;
}

void virtio_pci_close(virtio_pci_dev_t *vd) {
    if (!vd || !vd->opened || !vd->pci) return;
    pci_write_config16(vd->pci->bus, vd->pci->device, vd->pci->function, PCI_COMMAND,
                       vd->saved_command);
    vd->opened = 0;
}

/* ============ Status, reset, features ============ */

/* ============ Clock ============
 *
 * Waits are bounded in time. The PIT only advances while interrupts are
 * enabled, and syscalls (fb.flip) run with them disabled, so a wait there
 * would only end by the spin cap. The TSC is calibrated once against the
 * PIT (virtio_pci_clock_init, called at boot with interrupts on) and used
 * for every deadline, invariant or not (see there). If calibration fails
 * the PIT plus the spin cap bound the wait, as in G3.1, and the virtio-gpu
 * driver does not use the device from syscall context at all.
 */

static uint64_t g_tsc_per_ms = 0;       /* 0 = TSC not usable */

static inline uint64_t vio_rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

static int vio_tsc_invariant(void) {
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000000u), "c"(0));
    if (a < 0x80000007u) return 0;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000007u), "c"(0));
    return (d >> 8) & 1;
}

uint64_t virtio_pci_clock_init(void) {
    if (g_tsc_per_ms) return g_tsc_per_ms;
    /* A TSC that is not reported invariant (KVM hides the bit unless asked)
     * can change rate with the CPU clock on old parts, which makes a bound
     * looser or tighter by that ratio but still a bound; the spin cap stays
     * behind it. A TSC that stops in deep C-states does not matter here:
     * the CPU is busy polling while a wait runs. */
    const int invariant = vio_tsc_invariant();
    /* Align to a tick edge, then count TSC cycles over 20 PIT ticks */
    uint64_t t0 = pit_get_ticks(), spin = 0;
    while (pit_get_ticks() == t0) {
        if (++spin >= VIO_SPIN_CAP) {
            serial_puts("[VIRTIO] PIT not advancing; TSC not calibrated, waits use the spin cap\n");
            return 0;
        }
        __asm__ volatile("pause");
    }
    uint64_t p0 = pit_get_ticks(), c0 = vio_rdtsc();
    spin = 0;
    while (pit_get_ticks() - p0 < 20) {
        if (++spin >= VIO_SPIN_CAP) {
            serial_puts("[VIRTIO] PIT stalled during calibration; TSC not used\n");
            return 0;
        }
        __asm__ volatile("pause");
    }
    uint64_t per_ms = (vio_rdtsc() - c0) / 20;
    if (per_ms < 100000ull || per_ms > 10000000ull) {   /* outside 100 MHz..10 GHz */
        serial_puts("[VIRTIO] TSC calibration implausible; TSC not used\n");
        return 0;
    }
    g_tsc_per_ms = per_ms;
    serial_puts("[VIRTIO] TSC ");
    virtio_log_dec(per_ms / 1000);
    serial_puts(invariant ? " MHz (invariant), used for wait deadlines\n"
                          : " MHz (not reported invariant), used to bound waits; spin cap kept\n");
    return per_ms;
}

typedef struct {
    uint64_t tsc0, pit0, spin;
    uint32_t ms;
} vio_deadline_t;

static void dl_start(vio_deadline_t *d, uint32_t ms) {
    d->tsc0 = vio_rdtsc();
    d->pit0 = pit_get_ticks();
    d->spin = 0;
    d->ms = ms;
}

static uint64_t dl_elapsed_us(const vio_deadline_t *d) {
    if (g_tsc_per_ms) return (vio_rdtsc() - d->tsc0) * 1000ull / g_tsc_per_ms;
    return (pit_get_ticks() - d->pit0) * 1000ull;
}

/* 1 when the deadline passed; 2 when only the spin cap ended it */
static int dl_expired(vio_deadline_t *d) {
    if (dl_elapsed_us(d) >= (uint64_t)d->ms * 1000ull) return 1;
    if (++d->spin >= VIO_SPIN_CAP) return 2;
    return 0;
}

int virtio_pci_reset(virtio_pci_dev_t *vd) {
    if (!vd || !vd->opened) return VIRTIO_E_INVAL;
    mw8(vd->common, VIRTIO_COMMON_STATUS, 0);
    vio_deadline_t dl;
    dl_start(&dl, VIO_RESET_TIMEOUT_MS);
    for (;;) {
        if (mr8(vd->common, VIRTIO_COMMON_STATUS) == 0) {
            (void)mr8(vd->isr, 0);          /* clear any latched interrupt cause */
            return VIRTIO_OK;
        }
        if (dl_expired(&dl)) break;
        __asm__ volatile("pause");
    }
    vlog(vd, "ERROR: device did not complete reset\n");
    return VIRTIO_E_TIMEOUT;
}

static void vio_set_status(virtio_pci_dev_t *vd, uint8_t bits) {
    uint8_t s = mr8(vd->common, VIRTIO_COMMON_STATUS);
    mw8(vd->common, VIRTIO_COMMON_STATUS, (uint8_t)(s | bits));
}

int virtio_pci_negotiate(virtio_pci_dev_t *vd, uint64_t *device_features_out) {
    if (!vd || !vd->opened) return VIRTIO_E_INVAL;
    if (device_features_out) *device_features_out = 0;

    vio_set_status(vd, VIRTIO_STATUS_ACKNOWLEDGE);
    vio_set_status(vd, VIRTIO_STATUS_DRIVER);

    mw32(vd->common, VIRTIO_COMMON_DFSELECT, 0);
    uint32_t lo = mr32(vd->common, VIRTIO_COMMON_DF);
    mw32(vd->common, VIRTIO_COMMON_DFSELECT, 1);
    uint32_t hi = mr32(vd->common, VIRTIO_COMMON_DF);
    uint64_t dev = ((uint64_t)hi << 32) | lo;
    if (device_features_out) *device_features_out = dev;

    vlog(vd, "device features 0x");
    virtio_log_hex(dev, 16);
    serial_puts("\n");

    uint64_t drv = 0;
    int rc = virtio_negotiate(dev, &drv);
    if (rc != VIRTIO_OK) {
        vlog(vd, "ERROR: ");
        serial_puts(virtio_strerror(rc));
        serial_puts("\n");
        vio_set_status(vd, VIRTIO_STATUS_FAILED);
        return rc;
    }

    mw32(vd->common, VIRTIO_COMMON_GFSELECT, 0);
    mw32(vd->common, VIRTIO_COMMON_GF, (uint32_t)drv);
    mw32(vd->common, VIRTIO_COMMON_GFSELECT, 1);
    mw32(vd->common, VIRTIO_COMMON_GF, (uint32_t)(drv >> 32));

    vio_set_status(vd, VIRTIO_STATUS_FEATURES_OK);
    uint8_t s = mr8(vd->common, VIRTIO_COMMON_STATUS);
    if (!(s & VIRTIO_STATUS_FEATURES_OK)) {
        vlog(vd, "ERROR: device rejected the feature set (FEATURES_OK cleared)\n");
        vio_set_status(vd, VIRTIO_STATUS_FAILED);
        return VIRTIO_E_DEVICE;
    }
    vlog(vd, "driver features 0x");
    virtio_log_hex(drv, 16);
    serial_puts(" (VERSION_1 only), FEATURES_OK\n");
    return VIRTIO_OK;
}

int virtio_pci_driver_ok(virtio_pci_dev_t *vd) {
    if (!vd || !vd->opened) return VIRTIO_E_INVAL;
    vio_set_status(vd, VIRTIO_STATUS_DRIVER_OK);
    uint8_t s = mr8(vd->common, VIRTIO_COMMON_STATUS);
    if ((s & (VIRTIO_STATUS_FAILED | VIRTIO_STATUS_NEEDS_RESET)) || !(s & VIRTIO_STATUS_DRIVER_OK)) {
        vlog(vd, "ERROR: device status 0x");
        virtio_log_hex(s, 2);
        serial_puts(" after DRIVER_OK\n");
        return VIRTIO_E_DEVICE;
    }
    return VIRTIO_OK;
}

int virtio_pci_read_cfg32(virtio_pci_dev_t *vd, uint32_t offset, uint32_t *out) {
    if (!vd || !vd->opened || !out) return VIRTIO_E_INVAL;
    *out = 0;
    if ((offset & 3) || (uint64_t)offset + 4 > vd->device_cfg_len) return VIRTIO_E_INVAL;
    for (int tries = 0; tries < 8; tries++) {
        uint8_t g1 = mr8(vd->common, VIRTIO_COMMON_CFGGEN);
        uint32_t v = mr32(vd->device_cfg, offset);
        uint8_t g2 = mr8(vd->common, VIRTIO_COMMON_CFGGEN);
        if (g1 == g2) { *out = v; return VIRTIO_OK; }
    }
    vlog(vd, "ERROR: device configuration keeps changing\n");
    return VIRTIO_E_DEVICE;
}

/* ============ Queues ============ */

int virtio_pci_setup_queue(virtio_pci_dev_t *vd, uint16_t index, uint16_t wanted,
                           virtio_pci_queue_t *q) {
    if (!vd || !vd->opened || !q) return VIRTIO_E_INVAL;
    q->page = 0;
    q->index = index;
    q->notify_off = 0;

    uint16_t numq = mr16(vd->common, VIRTIO_COMMON_NUMQ);
    if (index >= numq) {
        vlog(vd, "ERROR: queue ");
        virtio_log_dec(index);
        serial_puts(" missing (device has ");
        virtio_log_dec(numq);
        serial_puts(")\n");
        return VIRTIO_E_DEVICE;
    }

    mw16(vd->common, VIRTIO_COMMON_Q_SELECT, index);
    uint16_t dev_max = mr16(vd->common, VIRTIO_COMMON_Q_SIZE);
    if (mr16(vd->common, VIRTIO_COMMON_Q_ENABLE) != 0) {
        vlog(vd, "ERROR: queue already enabled after reset\n");
        return VIRTIO_E_DEVICE;
    }
    uint16_t size = virtq_pick_size(dev_max, wanted);
    virtq_layout_t lay;
    if (size < 2 || virtq_layout(size, &lay) != VIRTIO_OK) {
        vlog(vd, "ERROR: queue ");
        virtio_log_dec(index);
        serial_puts(" has unusable size ");
        virtio_log_dec(dev_max);
        serial_puts("\n");
        return VIRTIO_E_QSIZE;
    }

    uint32_t noff = 0;
    uint16_t qnoff = mr16(vd->common, VIRTIO_COMMON_Q_NOFF);
    if (virtio_notify_offset(&vd->notify_cap, qnoff, &noff) != VIRTIO_OK) {
        vlog(vd, "ERROR: queue notify offset outside the notify structure\n");
        return VIRTIO_E_CAP;
    }

    uint64_t page = pmm_alloc_pages(1);
    if (page == 0) {
        vlog(vd, "ERROR: no memory for a virtqueue page\n");
        return VIRTIO_E_NOMEM;
    }
    q->page = page;
    if (page + VIRTQ_PAGE_SIZE > VIO_IDENTITY_LIMIT || (page & (VIRTQ_PAGE_SIZE - 1))) {
        vlog(vd, "ERROR: virtqueue page outside the identity map\n");
        return VIRTIO_E_NOMEM;
    }
    int rc = virtq_init(&q->vq, (void *)(uintptr_t)page, size);
    if (rc != VIRTIO_OK) return rc;
    q->notify_off = noff;

    mw16(vd->common, VIRTIO_COMMON_Q_SIZE, size);
    mw16(vd->common, VIRTIO_COMMON_Q_MSIX, VIRTIO_MSI_NO_VECTOR);
    mw64(vd->common, VIRTIO_COMMON_Q_DESCLO, page + lay.desc_off);
    mw64(vd->common, VIRTIO_COMMON_Q_AVAILLO, page + lay.avail_off);
    mw64(vd->common, VIRTIO_COMMON_Q_USEDLO, page + lay.used_off);
    mw16(vd->common, VIRTIO_COMMON_Q_ENABLE, 1);
    if (mr16(vd->common, VIRTIO_COMMON_Q_ENABLE) != 1) {
        vlog(vd, "ERROR: queue did not enable\n");
        return VIRTIO_E_DEVICE;
    }

    vlog(vd, "queue ");
    virtio_log_dec(index);
    serial_puts(": size ");
    virtio_log_dec(size);
    serial_puts(" (device max ");
    virtio_log_dec(dev_max);
    serial_puts("), rings at 0x");
    virtio_log_hex(page, 16);
    serial_puts("\n");
    return VIRTIO_OK;
}

void virtio_pci_notify(virtio_pci_dev_t *vd, const virtio_pci_queue_t *q) {
    if (!vd || !vd->opened || !q) return;
    mw16(vd->notify, q->notify_off, q->index);
}

int virtio_pci_wait(virtio_pci_dev_t *vd, virtio_pci_queue_t *q, uint32_t timeout_ms,
                    uint32_t *len_out, uint64_t *elapsed_us) {
    if (!vd || !vd->opened || !q || !len_out) return VIRTIO_E_INVAL;
    *len_out = 0;
    if (elapsed_us) *elapsed_us = 0;

    vio_deadline_t dl;
    dl_start(&dl, timeout_ms);
    int rc;
    for (;;) {
        rc = virtq_poll(&q->vq, len_out);
        if (rc != 0) break;
        int ex = dl_expired(&dl);
        if (ex) {
            if (ex == 2) vlog(vd, "WARNING: wait ended by the spin cap (no working clock?)\n");
            rc = VIRTIO_E_TIMEOUT;
            break;
        }
        /* Status lives in MMIO (a VM exit per read): check it only now and then */
        if ((dl.spin & 0x3FF) == 0 &&
            (mr8(vd->common, VIRTIO_COMMON_STATUS) & VIRTIO_STATUS_NEEDS_RESET)) {
            vlog(vd, "ERROR: device signalled DEVICE_NEEDS_RESET\n");
            rc = VIRTIO_E_DEVICE;
            break;
        }
        __asm__ volatile("pause");
    }
    if (elapsed_us) *elapsed_us = dl_elapsed_us(&dl);
    return rc == 1 ? VIRTIO_OK : rc;
}
