/*
 * NeolyxOS virtio 1.x PCI transport (modern devices only)
 *
 * Finds a device's virtio vendor capabilities, resets it, negotiates
 * VIRTIO_F_VERSION_1 only, sets up split virtqueues in kernel-allocated
 * pages and polls them with a bounded wait. No interrupts: INTx is disabled
 * in the PCI command register, MSI-X is left off and every queue asks the
 * device not to interrupt.
 *
 * The protocol checks live in virtio_proto.c (host tested); this file is
 * the part that touches registers.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#ifndef NEOLYX_VIRTIO_PCI_H
#define NEOLYX_VIRTIO_PCI_H

#include <stdint.h>
#include "drivers/virtio_proto.h"
#include "../../src/drivers/pci/pci.h"

#define VIRTIO_E_TIMEOUT    -20   /* device did not answer in time */
#define VIRTIO_E_NOMEM      -21   /* page allocation failed */
#define VIRTIO_E_DEVICE     -22   /* device refused (status, FEATURES_OK, queue) */

/**
 * virtio_pci_dev_t - One opened virtio PCI device.
 */
typedef struct {
    const char       *tag;              /* log prefix, e.g. "[VIRTIO-GPU] " (set before open) */
    pci_device_t     *pci;
    volatile uint8_t *common;           /* common configuration */
    volatile uint8_t *notify;           /* notify structure base */
    virtio_cap_t      notify_cap;
    volatile uint8_t *isr;              /* ISR status (read clears) */
    volatile uint8_t *device_cfg;       /* device-specific configuration */
    uint32_t          device_cfg_len;
    uint16_t          saved_command;    /* PCI command register before open */
    int               opened;
} virtio_pci_dev_t;

/**
 * virtio_pci_queue_t - One virtqueue and the page that holds it.
 */
typedef struct {
    virtq_t  vq;
    uint16_t index;
    uint32_t notify_off;    /* offset of this queue's notify register */
    uint64_t page;          /* physical page of the rings (0 = none) */
} virtio_pci_queue_t;

/**
 * virtio_pci_open - Locate the virtio structures of @pci.
 *
 * Walks the vendor capabilities, checks each structure lies inside its BAR
 * and that the BAR is mapped (pci_bar_map), then enables memory decoding
 * and bus mastering with INTx disabled. Does not touch the device status.
 * Returns VIRTIO_OK or a negative code (logged); on failure the PCI command
 * register is unchanged.
 */
int virtio_pci_open(pci_device_t *pci, virtio_pci_dev_t *vd);

/**
 * virtio_pci_close - Restore the PCI command register saved by open.
 * Call only after a successful virtio_pci_reset (the device must not be
 * doing DMA when bus mastering is turned off).
 */
void virtio_pci_close(virtio_pci_dev_t *vd);

/**
 * virtio_pci_reset - Write 0 to device_status and wait (bounded, 100 ms)
 * until the device reads back 0. Returns VIRTIO_OK or VIRTIO_E_TIMEOUT.
 */
int virtio_pci_reset(virtio_pci_dev_t *vd);

/**
 * virtio_pci_negotiate - ACKNOWLEDGE, DRIVER, accept VERSION_1 only,
 * FEATURES_OK, and check the device kept FEATURES_OK.
 * @device_features_out: receives the 64 bits the device offered (may be NULL)
 */
int virtio_pci_negotiate(virtio_pci_dev_t *vd, uint64_t *device_features_out);

/**
 * virtio_pci_setup_queue - Allocate and enable virtqueue @index.
 * @wanted: preferred size (clamped to the device maximum and VIRTQ_MAX_SIZE)
 * @q:      receives the queue; q->page is set as soon as a page is allocated,
 *          so the caller frees it (after a reset) even on failure
 */
int virtio_pci_setup_queue(virtio_pci_dev_t *vd, uint16_t index, uint16_t wanted,
                           virtio_pci_queue_t *q);

/** virtio_pci_driver_ok - Set DRIVER_OK; checks the device did not fail. */
int virtio_pci_driver_ok(virtio_pci_dev_t *vd);

/** virtio_pci_notify - Tell the device queue @q has new buffers. */
void virtio_pci_notify(virtio_pci_dev_t *vd, const virtio_pci_queue_t *q);

/**
 * virtio_pci_wait - Poll @q until its request completes.
 * @timeout_ms: bound on the wait (TSC when calibrated, else PIT; a spin cap
 *              also applies in case no clock is running)
 * @len_out:    bytes the device wrote
 * @elapsed_us: receives the time waited in microseconds (PIT resolution,
 *              1 ms, when the TSC is not calibrated; may be NULL)
 *
 * Returns VIRTIO_OK, VIRTIO_E_TIMEOUT, VIRTIO_E_DEVICE (DEVICE_NEEDS_RESET)
 * or a ring-validation error from virtq_poll.
 */
int virtio_pci_wait(virtio_pci_dev_t *vd, virtio_pci_queue_t *q, uint32_t timeout_ms,
                    uint32_t *len_out, uint64_t *elapsed_us);

/**
 * virtio_pci_read_cfg32 - Read a 32-bit device-config field consistently
 * (retries while config_generation changes). Returns VIRTIO_OK,
 * VIRTIO_E_INVAL (outside the structure) or VIRTIO_E_DEVICE.
 */
int virtio_pci_read_cfg32(virtio_pci_dev_t *vd, uint32_t offset, uint32_t *out);

/**
 * virtio_pci_clock_init - Calibrate the TSC against the PIT for wait
 * deadlines. Call once at boot with interrupts enabled. Returns TSC cycles
 * per ms, or 0 when the PIT is not running or the result is implausible;
 * waits then fall back to the PIT and the spin cap (logged).
 */
uint64_t virtio_pci_clock_init(void);

/** virtio_pci_status - Current device_status byte. */
uint8_t virtio_pci_status(virtio_pci_dev_t *vd);

/* Log helpers shared with the virtio drivers (serial log). */
void virtio_log_hex(uint64_t v, int digits);
void virtio_log_dec(uint64_t v);

#endif /* NEOLYX_VIRTIO_PCI_H */
