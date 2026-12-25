/*
 * NeolyxOS AHCI command completion rules
 *
 * Pure functions (no hardware access) that decide, from the port registers
 * a polling loop reads, whether a command is still running, finished
 * cleanly, failed, or ran out of time. The driver (drivers/ahci.c) calls
 * them on every poll; tests/host/ahci_cmd_test.c checks them on the host.
 *
 * Kernel-internal: nothing here is part of the user ABI.
 *
 * Copyright (c) 2025 KetiveeAI.
 */

#ifndef NEOLYX_AHCI_CMD_H
#define NEOLYX_AHCI_CMD_H

#include <stdint.h>

/* ============ Result codes (returned by ahci_read/ahci_write/ahci_identify) ============ */

#define AHCI_OK             0
#define AHCI_ERR_INVALID   (-1)  /* bad port, buffer, count or driver not ready */
#define AHCI_ERR_TIMEOUT   (-2)  /* the drive did not finish the command in time */
#define AHCI_ERR_DEVICE    (-3)  /* the drive or HBA reported an error */
#define AHCI_ERR_BUSY      (-4)  /* the port never became ready to take a command */
#define AHCI_ERR_PORT_DOWN (-5)  /* the port failed to reset after an earlier error */

/* ============ Register bits used by the rules ============ */

/* PxIS: error interrupts (AHCI 1.3.1, 3.3.5) */
#define AHCI_PxIS_TFES      (1u << 30)  /* Task File Error Status */
#define AHCI_PxIS_HBFS      (1u << 29)  /* Host Bus Fatal Error */
#define AHCI_PxIS_HBDS      (1u << 28)  /* Host Bus Data Error */
#define AHCI_PxIS_IFS       (1u << 27)  /* Interface Fatal Error */
#define AHCI_PxIS_ERRORS    (AHCI_PxIS_TFES | AHCI_PxIS_HBFS | AHCI_PxIS_HBDS | AHCI_PxIS_IFS)

/* PxTFD.STS: the ATA status register as the drive last reported it */
#define AHCI_TFD_ERR        0x01u       /* error */
#define AHCI_TFD_DRQ        0x08u       /* data request */
#define AHCI_TFD_DF         0x20u       /* device fault */
#define AHCI_TFD_BSY        0x80u       /* busy */

/* ============ Time limits ============ */

/* A command that takes longer than this has failed. The time the port needs
 * before it takes the command counts too. The computer stands still for that
 * long; a shorter limit would fail a slow but healthy drive. */
#define AHCI_CMD_TIMEOUT_MS     15000u
/* The link must be up again this long after a COMRESET. */
#define AHCI_READY_TIMEOUT_MS   1000u
/* Stopping or starting the command engine (AHCI 1.3.1, 10.1.2: 500 ms). */
#define AHCI_ENGINE_TIMEOUT_MS  500u

/*
 * Polls allowed while the clock stands still, so that no wait is endless. That
 * happens only without a calibrated cycle counter: system calls run with
 * interrupts off, and then no timer interrupt moves the clock either
 * (pit_clock.h). A poll reads two or three HBA registers; 20 million took
 * 144 seconds in QEMU with KVM and take less where registers are faster.
 */
#define AHCI_SPIN_CAP           20000000ull

/* ============ Rules ============ */

/* Result of one poll of a running command */
#define AHCI_POLL_PENDING   1          /* still running: poll again */
/* otherwise one of AHCI_OK or AHCI_ERR_DEVICE */

/*
 * ahci_cmd_poll - Decide the state of the command in @slot_mask.
 *
 * @ci:  PxCI as read now
 * @is:  PxIS as read now
 * @tfd: PxTFD as read now
 * @slot_mask: the command's slot bit (1u << slot); must be non-zero
 *
 * An error interrupt wins over everything: the HBA stops processing and
 * PxCI may never clear. When the slot bit has cleared the drive's final
 * status must not carry ERR or DF, or the data is not trustworthy.
 */
static inline int ahci_cmd_poll(uint32_t ci, uint32_t is, uint32_t tfd, uint32_t slot_mask) {
    if (slot_mask == 0) return AHCI_ERR_INVALID;
    if (is & AHCI_PxIS_ERRORS) return AHCI_ERR_DEVICE;
    if (ci & slot_mask) return AHCI_POLL_PENDING;
    if (tfd & (AHCI_TFD_ERR | AHCI_TFD_DF)) return AHCI_ERR_DEVICE;
    return AHCI_OK;
}

/*
 * ahci_port_ready - 1 when the port can take a command (BSY and DRQ clear).
 */
static inline int ahci_port_ready(uint32_t tfd) {
    return (tfd & (AHCI_TFD_BSY | AHCI_TFD_DRQ)) == 0;
}

/*
 * A wait with a time limit. Elapsed time ends it; the poll limit counts only
 * polls since the clock last moved, so it ends a wait when the clock stands
 * still from the start or stops part way, and never cuts a wait short while
 * the clock runs.
 */
typedef struct {
    uint64_t start_ms;
    uint64_t last_ms;       /* clock at the last poll */
    uint64_t still;         /* polls since it moved */
} ahci_wait_t;

static inline void ahci_wait_begin(ahci_wait_t *w, uint64_t now_ms) {
    w->start_ms = w->last_ms = now_ms;
    w->still = 0;
}

/*
 * ahci_wait_expired - 1 when a wait has run out of time. Call once per poll.
 *
 * @now_ms: kernel milliseconds now
 * @timeout_ms: the limit
 * @spin_cap: polls allowed while the clock stands still
 *
 * now_ms before the start (not expected) counts as no time elapsed rather
 * than as a huge interval.
 */
static inline int ahci_wait_expired(ahci_wait_t *w, uint64_t now_ms,
                                    uint32_t timeout_ms, uint64_t spin_cap) {
    if (now_ms >= w->start_ms && now_ms - w->start_ms >= (uint64_t)timeout_ms) return 1;
    if (now_ms > w->last_ms) {
        w->last_ms = now_ms;
        w->still = 0;
    }
    return ++w->still >= spin_cap;
}

/*
 * ahci_transfer_valid - 1 when a read or write of @count sectors may be
 * issued as one command with one PRD entry.
 *
 * One PRD entry moves at most 4 MiB (22-bit byte count), so 8192 sectors;
 * the FIS count field is 16 bits (0 would mean 65536, never sent here).
 * The LBA must fit in 48 bits and the range must not wrap.
 */
#define AHCI_MAX_SECTORS_PER_CMD 8192u
static inline int ahci_transfer_valid(uint64_t lba, uint32_t count) {
    if (count == 0 || count > AHCI_MAX_SECTORS_PER_CMD) return 0;
    if (lba >= (1ull << 48)) return 0;
    if (lba + count > (1ull << 48)) return 0;
    return 1;
}

/* Host capability CAP.S64A: the controller takes 64-bit addresses */
#define AHCI_CAP_S64A       (1u << 31)

/*
 * ahci_dma_needs_bounce - 1 when a controller cannot reach [@addr, @addr +
 * @bytes) itself and the data must go through a buffer below 4 GB.
 *
 * @cap: the HBA's CAP register. Without S64A the upper 32 address bits are
 * ignored, so a transfer would silently hit the wrong memory.
 */
static inline int ahci_dma_needs_bounce(uint32_t cap, uint64_t addr, uint64_t bytes) {
    if (cap & AHCI_CAP_S64A) return 0;
    return addr + bytes < addr || addr + bytes > (1ull << 32);
}

/*
 * ahci_err_name - Short text for a result code (for logs).
 */
static inline const char *ahci_err_name(int rc) {
    switch (rc) {
        case AHCI_OK:            return "ok";
        case AHCI_ERR_INVALID:   return "invalid request";
        case AHCI_ERR_TIMEOUT:   return "timeout";
        case AHCI_ERR_DEVICE:    return "device error";
        case AHCI_ERR_BUSY:      return "port busy";
        case AHCI_ERR_PORT_DOWN: return "port down";
        default:                 return "unknown error";
    }
}

#endif /* NEOLYX_AHCI_CMD_H */
