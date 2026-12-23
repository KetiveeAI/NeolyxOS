/*
 * NeolyxOS AHCI/SATA Driver Implementation
 * 
 * AHCI controller driver for SATA disk access.
 * 
 * Copyright (c) 2025 KetiveeAI.
 */

#include "drivers/ahci.h"
#include "storage/write_guard.h"
#include "mm/kheap.h"
#include "mm/pmm.h"
#include "drivers/ahci_cmd.h"
#include "drivers/pit.h"

/* ============ External Dependencies ============ */

extern void serial_puts(const char *s);
extern void serial_putc(char c);

/* ============ I/O Port Functions ============ */

static inline void outl(uint16_t port, uint32_t val) {
    __asm__ volatile("outl %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint32_t inl(uint16_t port) {
    uint32_t ret;
    __asm__ volatile("inl %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

/* ============ PCI Access ============ */

#define PCI_CONFIG_ADDR 0xCF8
#define PCI_CONFIG_DATA 0xCFC

static uint32_t pci_read(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    uint32_t addr = (1 << 31) | (bus << 16) | (slot << 11) | (func << 8) | (offset & 0xFC);
    outl(PCI_CONFIG_ADDR, addr);
    return inl(PCI_CONFIG_DATA);
}

static void pci_write(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint32_t val) {
    uint32_t addr = (1 << 31) | (bus << 16) | (slot << 11) | (func << 8) | (offset & 0xFC);
    outl(PCI_CONFIG_ADDR, addr);
    outl(PCI_CONFIG_DATA, val);
}

/* ============ AHCI State ============ */

static hba_mem_t *ahci_base = NULL;
static hba_port_t *ahci_ports[AHCI_MAX_PORTS];
static int ahci_initialized = 0;

/* CAP as read at init, and the bounce buffer below 4 GB that a controller
 * without 64-bit addressing (CAP.S64A clear) needs for buffers above 4 GB.
 * It is allocated at init, while low memory is certain to be free.
 * -DAHCI_TEST_32BIT (test builds only) treats every controller that way. */
#define AHCI_BOUNCE_PAGES   16u
#define AHCI_BOUNCE_SECTORS (AHCI_BOUNCE_PAGES * PAGE_SIZE / AHCI_SECTOR_SIZE)
static uint32_t ahci_cap;
static uint8_t *ahci_bounce;
static volatile uint8_t ahci_bounce_busy;

/* Per-port command structures */
static hba_cmd_header_t *cmd_headers[AHCI_MAX_PORTS];
static hba_cmd_tbl_t *cmd_tables[AHCI_MAX_PORTS];

/* ============ Helpers ============ */

static void *ahci_memset(void *s, int c, size_t n) {
    uint8_t *p = (uint8_t *)s;
    while (n--) *p++ = (uint8_t)c;
    return s;
}

static void *ahci_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
    return dst;
}

static void serial_hex(uint32_t val) {
    const char *hex = "0123456789ABCDEF";
    serial_puts("0x");
    for (int i = 28; i >= 0; i -= 4) {
        serial_putc(hex[(val >> i) & 0xF]);
    }
}

/* ============ Port Detection ============ */

static int ahci_port_type(hba_port_t *port) {
    uint32_t ssts = port->ssts;
    uint8_t det = ssts & 0xF;
    uint8_t ipm = (ssts >> 8) & 0xF;
    
    if (det != 3) return 0;     /* Device not present */
    if (ipm != 1) return 0;     /* Not active */
    
    switch (port->sig) {
        case SATA_SIG_ATA:
            return 1;  /* SATA */
        case SATA_SIG_ATAPI:
            return 2;  /* ATAPI */
        default:
            return 0;
    }
}

/* One page the controller can reach with DMA. 0 on failure (logged). */
static uint64_t ahci_dma_page(void) {
    if (ahci_cap & AHCI_CAP_S64A) return pmm_alloc_page();
    return pmm_alloc_pages_below(1, PMM_4GB);
}

static void ahci_port_rebase(int port_num) {
    hba_port_t *port = ahci_ports[port_num];
    
    serial_puts("[AHCI] Rebasing port ");
    serial_putc('0' + port_num);
    serial_puts("...\n");
    
    /* Stop command engine */
    port->cmd &= ~HBA_PORT_CMD_ST;
    port->cmd &= ~HBA_PORT_CMD_FRE;
    
    /* Wait for engine to stop with timeout */
    int timeout = 100000;
    while ((port->cmd & (HBA_PORT_CMD_FR | HBA_PORT_CMD_CR)) && timeout--) {
        __asm__ volatile("pause");
    }
    if (timeout <= 0) {
        serial_puts("[AHCI] Port stop timeout\n");
    }
    
    /* Allocate command list (1KB aligned, 1KB size) */
    uint64_t clb = ahci_dma_page();
    if (!clb) {
        serial_puts("[AHCI] CLB alloc failed\n");
        return;
    }
    ahci_memset((void *)clb, 0, PAGE_SIZE);
    port->clb = (uint32_t)clb;
    port->clbu = clb >> 32;
    
    /* Allocate FIS buffer (256B aligned, 256B size) */
    uint64_t fb = ahci_dma_page();
    if (!fb) {
        serial_puts("[AHCI] FB alloc failed\n");
        return;
    }
    ahci_memset((void *)fb, 0, PAGE_SIZE);
    port->fb = (uint32_t)fb;
    port->fbu = fb >> 32;
    
    /* Command headers */
    cmd_headers[port_num] = (hba_cmd_header_t *)clb;
    
    /* Allocate command table for slot 0 */
    uint64_t ctba = ahci_dma_page();
    if (!ctba) {
        serial_puts("[AHCI] CTBA alloc failed\n");
        return;
    }
    ahci_memset((void *)ctba, 0, PAGE_SIZE);
    cmd_headers[port_num][0].ctba = (uint32_t)ctba;
    cmd_headers[port_num][0].ctbau = ctba >> 32;
    cmd_tables[port_num] = (hba_cmd_tbl_t *)ctba;
    
    /* Start command engine */
    timeout = 100000;
    while ((port->cmd & HBA_PORT_CMD_CR) && timeout--) {
        __asm__ volatile("pause");
    }
    port->cmd |= HBA_PORT_CMD_FRE;
    port->cmd |= HBA_PORT_CMD_ST;
    
    serial_puts("[AHCI] Port ");
    serial_putc('0' + port_num);
    serial_puts(" rebase complete\n");
}

/* ============ Command Execution ============ */

/*
 * Every command uses slot 0: the port has one command table (set up in
 * ahci_port_rebase for slot 0 only) and commands are issued one at a time.
 * port_busy guards against a second command entering while one is running
 * (for example from an interrupt path); port_down marks a port whose reset
 * failed, so later commands fail at once instead of waiting out a timeout.
 */
#define AHCI_SLOT       0u
#define AHCI_SLOT_MASK  (1u << AHCI_SLOT)

static volatile uint8_t port_busy[AHCI_MAX_PORTS];
static uint8_t port_down[AHCI_MAX_PORTS];
static uint32_t ahci_timeouts;      /* commands that timed out since boot */
static uint32_t ahci_dev_errors;    /* commands the drive or HBA failed */

#ifdef AHCI_FAULT_TIMEOUT_WRITE
/*
 * Fault injection (test builds only; off unless the kernel is built with
 * -DAHCI_FAULT_TIMEOUT_WRITE=N): the Nth write command after boot is
 * issued to the drive but treated as if it never completed, so the real
 * timeout, port recovery and error paths up through FAT and the VFS run.
 */
static uint32_t fault_write_seq;
#endif

static void serial_dec32(uint32_t v) {
    char buf[11];
    int i = 0;
    if (v == 0) { serial_putc('0'); return; }
    while (v && i < 10) { buf[i++] = (char)('0' + v % 10); v /= 10; }
    while (i--) serial_putc(buf[i]);
}

static void ahci_log_failure(int port_num, const char *what, uint64_t lba,
                             int rc, hba_port_t *port) {
    serial_puts("[AHCI] ERROR: port ");
    serial_dec32((uint32_t)port_num);
    serial_puts(" ");
    serial_puts(what);
    serial_puts(" lba ");
    serial_hex((uint32_t)(lba >> 32));
    serial_puts(":");
    serial_hex((uint32_t)lba);
    serial_puts(" failed: ");
    serial_puts(ahci_err_name(rc));
    serial_puts(" (is ");
    serial_hex(port->is);
    serial_puts(" tfd ");
    serial_hex(port->tfd);
    serial_puts(" serr ");
    serial_hex(port->serr);
    serial_puts(" ci ");
    serial_hex(port->ci);
    serial_puts("); since boot: ");
    serial_dec32(ahci_timeouts);
    serial_puts(" timeouts, ");
    serial_dec32(ahci_dev_errors);
    serial_puts(" errors\n");
}

/*
 * ahci_wait_engine - Wait until (cmd & mask) == 0, bounded.
 * Returns 0 when the bits cleared, AHCI_ERR_TIMEOUT otherwise.
 */
static int ahci_wait_engine(hba_port_t *port, uint32_t mask) {
    uint64_t start = pit_get_uptime_ms();
    uint64_t spins = 0;
    while (port->cmd & mask) {
        if (ahci_deadline_expired(start, pit_get_uptime_ms(), ++spins,
                                  AHCI_ENGINE_TIMEOUT_MS, AHCI_SPIN_CAP / 10)) {
            return AHCI_ERR_TIMEOUT;
        }
        __asm__ volatile("pause");
    }
    return 0;
}

/*
 * ahci_port_recover - Put a port back in a known state after a command
 * timed out or failed (AHCI 1.3.1, 6.2.2.2 software error recovery).
 *
 * Clearing PxCMD.ST makes the HBA drop every outstanding command (PxCI
 * clears), so a late DMA cannot land in a buffer the caller has already
 * reused. If the drive still reports BSY or DRQ, a COMRESET is sent.
 * Returns 0 when the port is running again; otherwise marks it down
 * (later commands fail at once with AHCI_ERR_PORT_DOWN) and returns -1.
 */
static int ahci_port_recover(int port_num) {
    hba_port_t *port = ahci_ports[port_num];

    serial_puts("[AHCI] Recovering port ");
    serial_dec32((uint32_t)port_num);
    serial_puts("\n");

    port->cmd &= ~HBA_PORT_CMD_ST;
    if (ahci_wait_engine(port, HBA_PORT_CMD_CR) != 0) {
        serial_puts("[AHCI] ERROR: command engine did not stop\n");
        port_down[port_num] = 1;
        return -1;
    }

    port->serr = (uint32_t)-1;  /* write 1 to clear */
    port->is = (uint32_t)-1;

    if (!ahci_port_ready(port->tfd)) {
        serial_puts("[AHCI] Drive still busy; sending COMRESET\n");
        port->sctl = (port->sctl & ~0xFu) | 0x1u;     /* DET = 1: COMRESET */
        uint64_t start = pit_get_uptime_ms();
        uint64_t spins = 0;
        /* Hold COMRESET at least 1 ms (AHCI 10.4.2); bounded by the spin cap */
        while (!ahci_deadline_expired(start, pit_get_uptime_ms(), ++spins, 2, 200000)) {
            __asm__ volatile("pause");
        }
        port->sctl &= ~0xFu;                            /* DET = 0 */
        start = pit_get_uptime_ms();
        spins = 0;
        while ((port->ssts & 0xFu) != 3u) {
            if (ahci_deadline_expired(start, pit_get_uptime_ms(), ++spins,
                                      AHCI_READY_TIMEOUT_MS, AHCI_SPIN_CAP / 10)) {
                serial_puts("[AHCI] ERROR: drive did not come back after COMRESET\n");
                port_down[port_num] = 1;
                return -1;
            }
            __asm__ volatile("pause");
        }
        port->serr = (uint32_t)-1;
        start = pit_get_uptime_ms();
        spins = 0;
        while (!ahci_port_ready(port->tfd)) {
            if (ahci_deadline_expired(start, pit_get_uptime_ms(), ++spins,
                                      AHCI_CMD_TIMEOUT_MS, AHCI_SPIN_CAP)) {
                serial_puts("[AHCI] ERROR: drive still busy after COMRESET\n");
                port_down[port_num] = 1;
                return -1;
            }
            __asm__ volatile("pause");
        }
    }

    port->is = (uint32_t)-1;
    port->cmd |= HBA_PORT_CMD_FRE;
    port->cmd |= HBA_PORT_CMD_ST;
    serial_puts("[AHCI] Port ");
    serial_dec32((uint32_t)port_num);
    serial_puts(" recovered\n");
    return 0;
}

/*
 * ahci_run_slot0 - Issue the command already built in slot 0 and wait for it.
 *
 * @fault: 1 to treat the command as never completing (fault injection)
 *
 * Returns AHCI_OK only when PxCI cleared, no error interrupt was raised
 * and the drive's final status has neither ERR nor DF. Every failure is
 * logged and leaves the port recovered (or marked down), never with the
 * command still outstanding.
 */
static int ahci_run_slot0(int port_num, const char *what, uint64_t lba, int fault) {
    hba_port_t *port = ahci_ports[port_num];
    int rc;

    /* Wait for the port to be ready (BSY and DRQ clear) */
    uint64_t start = pit_get_uptime_ms();
    uint64_t spins = 0;
    while (!ahci_port_ready(port->tfd)) {
        if (ahci_deadline_expired(start, pit_get_uptime_ms(), ++spins,
                                  AHCI_READY_TIMEOUT_MS, AHCI_SPIN_CAP / 5)) {
            rc = AHCI_ERR_BUSY;
            goto fail;
        }
        __asm__ volatile("pause");
    }

    port->is = (uint32_t)-1;           /* clear stale status before issuing */
    port->ci = AHCI_SLOT_MASK;

    start = pit_get_uptime_ms();
    spins = 0;
    for (;;) {
        uint32_t ci = port->ci;
        if (fault) ci |= AHCI_SLOT_MASK;
        rc = ahci_cmd_poll(ci, port->is, port->tfd, AHCI_SLOT_MASK);
        if (rc != AHCI_POLL_PENDING) break;
        if (ahci_deadline_expired(start, pit_get_uptime_ms(), ++spins,
                                  AHCI_CMD_TIMEOUT_MS, AHCI_SPIN_CAP)) {
            rc = AHCI_ERR_TIMEOUT;
            break;
        }
        __asm__ volatile("pause");
    }
    if (rc == AHCI_OK) return AHCI_OK;

fail:
    if (rc == AHCI_ERR_TIMEOUT) ahci_timeouts++;
    else ahci_dev_errors++;
    ahci_log_failure(port_num, what, lba, rc, port);
    (void)ahci_port_recover(port_num);
    return rc;
}

/*
 * ahci_issue_command - Read or write @count sectors at @lba through slot 0.
 *
 * @buffer must be physically addressable (identity mapped) and hold
 * count * 512 bytes. Returns AHCI_OK, or a negative AHCI_ERR_* code; on any
 * error the buffer contents are undefined and must not be used.
 */
/* One command; the controller must be able to reach @buffer. */
static int ahci_issue_direct(int port_num, uint64_t lba, uint32_t count,
                             void *buffer, int write) {
    if (!buffer || !ahci_transfer_valid(lba, count)) {
        serial_puts("[AHCI] ERROR: refused transfer (bad buffer, count or LBA)\n");
        return AHCI_ERR_INVALID;
    }
    if (!cmd_headers[port_num] || !cmd_tables[port_num]) {
        serial_puts("[AHCI] ERROR: port not set up\n");
        return AHCI_ERR_INVALID;
    }
    if (port_down[port_num]) return AHCI_ERR_PORT_DOWN;
    if (write && !storage_write_allowed("AHCI", lba, count)) return AHCI_ERR_INVALID;
    if (port_busy[port_num]) {
        serial_puts("[AHCI] ERROR: command issued while another is running on the port\n");
        return AHCI_ERR_BUSY;
    }
    port_busy[port_num] = 1;
    
    hba_cmd_header_t *hdr = &cmd_headers[port_num][AHCI_SLOT];
    hdr->cfl = sizeof(fis_reg_h2d_t) / 4;
    hdr->write = write ? 1 : 0;
    hdr->prdtl = 1;
    hdr->prdbc = 0;
    
    hba_cmd_tbl_t *tbl = cmd_tables[port_num];
    ahci_memset(tbl, 0, sizeof(hba_cmd_tbl_t));
    
    /* Setup PRDT */
    tbl->prdt[0].dba = (uint32_t)(uint64_t)buffer;
    tbl->prdt[0].dbau = (uint64_t)buffer >> 32;
    tbl->prdt[0].dbc = (count * AHCI_SECTOR_SIZE) - 1;
    tbl->prdt[0].interrupt = 1;
    
    /* Setup FIS */
    fis_reg_h2d_t *fis = (fis_reg_h2d_t *)tbl->cfis;
    ahci_memset(fis, 0, sizeof(fis_reg_h2d_t));
    
    fis->fis_type = FIS_TYPE_REG_H2D;
    fis->c = 1;
    fis->command = write ? ATA_CMD_WRITE_DMA_EX : ATA_CMD_READ_DMA_EX;
    fis->device = 1 << 6;  /* LBA mode */
    
    fis->lba0 = (uint8_t)lba;
    fis->lba1 = (uint8_t)(lba >> 8);
    fis->lba2 = (uint8_t)(lba >> 16);
    fis->lba3 = (uint8_t)(lba >> 24);
    fis->lba4 = (uint8_t)(lba >> 32);
    fis->lba5 = (uint8_t)(lba >> 40);
    
    fis->count_low = count & 0xFF;
    fis->count_high = (count >> 8) & 0xFF;
    
    int fault = 0;
#ifdef AHCI_FAULT_TIMEOUT_WRITE
    if (write && ++fault_write_seq == (uint32_t)(AHCI_FAULT_TIMEOUT_WRITE)) {
        serial_puts("[AHCI] FAULT INJECTION: treating this write as timed out\n");
        fault = 1;
    }
#endif
    int rc = ahci_run_slot0(port_num, write ? "write" : "read", lba, fault);
    port_busy[port_num] = 0;
    return rc;
}

/*
 * Read or write @count sectors. A buffer the controller cannot address goes
 * through the bounce buffer in pieces; every other transfer is one command.
 */
static int ahci_issue_command(int port_num, uint64_t lba, uint32_t count,
                              void *buffer, int write) {
    if (!buffer || !ahci_transfer_valid(lba, count) ||
        !ahci_dma_needs_bounce(ahci_cap, (uint64_t)(uintptr_t)buffer,
                               (uint64_t)count * AHCI_SECTOR_SIZE)) {
        return ahci_issue_direct(port_num, lba, count, buffer, write);
    }
    if (!ahci_bounce) {
        serial_puts("[AHCI] ERROR: buffer above 4 GB, 32-bit controller and no bounce buffer\n");
        return AHCI_ERR_INVALID;
    }
    if (ahci_bounce_busy) {
        serial_puts("[AHCI] ERROR: bounce buffer in use\n");
        return AHCI_ERR_BUSY;
    }
    ahci_bounce_busy = 1;
    
    uint8_t *data = (uint8_t *)buffer;
    int rc = AHCI_OK;
    while (count > 0) {
        uint32_t n = count > AHCI_BOUNCE_SECTORS ? AHCI_BOUNCE_SECTORS : count;
        uint32_t bytes = n * AHCI_SECTOR_SIZE;
        if (write) ahci_memcpy(ahci_bounce, data, bytes);
        rc = ahci_issue_direct(port_num, lba, n, ahci_bounce, write);
        if (rc != AHCI_OK) break;
        if (!write) ahci_memcpy(data, ahci_bounce, bytes);
        data += bytes;
        lba += n;
        count -= n;
    }
    ahci_bounce_busy = 0;
    return rc;
}

/* ============ Public API ============ */

int ahci_init(void) {
    serial_puts("[AHCI] Scanning for controllers...\n");
    
    /* Scan PCI for an AHCI controller (class 01, subclass 06, prog-if 01).
     * Every function of a multi-function device is checked: chipset SATA
     * controllers are usually not function 0 (q35/ICH9: 00:1f.2). */
    for (int bus = 0; bus < 256; bus++) {
        for (int slot = 0; slot < 32; slot++) {
            uint32_t vendor0 = pci_read((uint8_t)bus, (uint8_t)slot, 0, 0);
            if ((vendor0 & 0xFFFF) == 0xFFFF) continue;
            uint8_t header = (uint8_t)((pci_read((uint8_t)bus, (uint8_t)slot, 0, 0x0C) >> 16) & 0xFF);
            int nfunc = (header & 0x80) ? 8 : 1;

            for (int func = 0; func < nfunc; func++) {
                uint8_t b = (uint8_t)bus, d = (uint8_t)slot, f = (uint8_t)func;
                uint32_t vendor = pci_read(b, d, f, 0);
                if ((vendor & 0xFFFF) == 0xFFFF) continue;

                uint32_t class_info = pci_read(b, d, f, 8);
                uint8_t base_class = (class_info >> 24) & 0xFF;
                uint8_t sub_class = (class_info >> 16) & 0xFF;
                uint8_t prog_if = (class_info >> 8) & 0xFF;
                if (base_class != 0x01 || sub_class != 0x06 || prog_if != 0x01) continue;

                /* ABAR (BAR5): a memory BAR the kernel identity map covers */
                uint32_t bar5 = pci_read(b, d, f, 0x24);
                uint64_t abar = (uint64_t)(bar5 & ~0xFu);
                if ((bar5 & 0x1) || abar == 0) {
                    serial_puts("[AHCI] WARNING: controller with no usable ABAR, skipping\n");
                    continue;
                }
                if (((bar5 >> 1) & 0x3) == 0x2 && pci_read(b, d, f, 0x28) != 0) {
                    serial_puts("[AHCI] WARNING: ABAR above 4 GB, skipping controller\n");
                    continue;
                }
                ahci_base = (hba_mem_t *)abar;

                serial_puts("[AHCI] Found controller at ");
                serial_hex((uint32_t)abar);
                serial_puts(" (PCI ");
                serial_putc("0123456789ABCDEF"[(b >> 4) & 0xF]);
                serial_putc("0123456789ABCDEF"[b & 0xF]);
                serial_putc(':');
                serial_putc("0123456789ABCDEF"[(d >> 4) & 0xF]);
                serial_putc("0123456789ABCDEF"[d & 0xF]);
                serial_putc('.');
                serial_putc((char)('0' + f));
                serial_puts(")\n");

                /* Enable memory decoding and bus mastering */
                uint32_t cmd = pci_read(b, d, f, 4);
                cmd |= (1 << 2) | (1 << 1);
                pci_write(b, d, f, 4, cmd);

                goto found;
            }
        }
    }
    
    serial_puts("[AHCI] No controller found\n");
    return -1;
    
found:
    ahci_cap = ahci_base->cap;
#ifdef AHCI_TEST_32BIT
    serial_puts("[AHCI] TEST BUILD: ignoring CAP.S64A\n");
    ahci_cap &= ~AHCI_CAP_S64A;
#endif
    if (!(ahci_cap & AHCI_CAP_S64A) && !ahci_bounce) {
        ahci_bounce = (uint8_t *)pmm_alloc_pages_below(AHCI_BOUNCE_PAGES, PMM_4GB);
        serial_puts(ahci_bounce
            ? "[AHCI] 32-bit controller: DMA stays below 4 GB\n"
            : "[AHCI] ERROR: no bounce buffer; transfers above 4 GB will be refused\n");
    }
    
    /* Initialize ports */
    uint32_t pi = ahci_base->pi;
    for (int i = 0; i < AHCI_MAX_PORTS; i++) {
        if (pi & (1 << i)) {
            ahci_ports[i] = (hba_port_t *)((uint64_t)ahci_base + 0x100 + i * 0x80);
            
            int type = ahci_port_type(ahci_ports[i]);
            if (type == 1) {
                serial_puts("[AHCI] Port ");
                serial_putc('0' + i);
                serial_puts(": SATA drive detected\n");
                ahci_port_rebase(i);
            } else if (type == 2) {
                serial_puts("[AHCI] Port ");
                serial_putc('0' + i);
                serial_puts(": ATAPI drive detected\n");
            }
        }
    }
    
    ahci_initialized = 1;
    serial_puts("[AHCI] Ready\n");
    return 0;
}

int ahci_probe_drives(ahci_drive_t *drives, int max) {
    if (!ahci_initialized) return 0;
    
    int count = 0;
    uint32_t pi = ahci_base->pi;
    
    for (int i = 0; i < AHCI_MAX_PORTS && count < max; i++) {
        if (!(pi & (1 << i))) continue;
        
        int type = ahci_port_type(ahci_ports[i]);
        if (type == 1) {
            drives[count].port = i;
            drives[count].type = type;
            drives[count].present = 1;
            
            /* Get drive info */
            ahci_identify(i, &drives[count]);
            count++;
        }
    }
    
    return count;
}

/*
 * ahci_read - Read @count sectors at @lba into @buffer (identity mapped).
 * Returns 0 on success or a negative AHCI_ERR_* code (all logged); after an
 * error the buffer holds nothing the caller may use.
 */
int ahci_read(int port, uint64_t lba, uint32_t count, void *buffer) {
    if (!ahci_initialized || port < 0 || port >= AHCI_MAX_PORTS) return AHCI_ERR_INVALID;
    if (!ahci_ports[port]) return AHCI_ERR_INVALID;
    
    return ahci_issue_command(port, lba, count, buffer, 0);
}

/*
 * ahci_write - Write @count sectors at @lba from @buffer (identity mapped).
 * Returns 0 only when the drive reported the write complete without error;
 * otherwise a negative AHCI_ERR_* code (all logged).
 */
int ahci_write(int port, uint64_t lba, uint32_t count, const void *buffer) {
    if (!ahci_initialized || port < 0 || port >= AHCI_MAX_PORTS) return AHCI_ERR_INVALID;
    if (!ahci_ports[port]) return AHCI_ERR_INVALID;
    
    return ahci_issue_command(port, lba, count, (void *)buffer, 1);
}

int ahci_identify(int port, ahci_drive_t *info) {
    if (!ahci_initialized || !info || port < 0 || port >= AHCI_MAX_PORTS) return AHCI_ERR_INVALID;
    if (!ahci_ports[port] || !cmd_headers[port] || !cmd_tables[port]) {
        serial_puts("[AHCI] Port not initialized\n");
        return AHCI_ERR_INVALID;
    }
    if (port_down[port]) return AHCI_ERR_PORT_DOWN;
    if (port_busy[port]) {
        serial_puts("[AHCI] ERROR: IDENTIFY while another command is running\n");
        return AHCI_ERR_BUSY;
    }
    
    /* Use PMM for DMA buffer (physical address required) */
    uint64_t ident_phys = ahci_dma_page();
    if (!ident_phys) {
        serial_puts("[AHCI] Failed to allocate identify buffer\n");
        return AHCI_ERR_INVALID;
    }
    uint16_t *ident = (uint16_t *)ident_phys;
    ahci_memset(ident, 0, 512);
    
    port_busy[port] = 1;
    hba_cmd_header_t *hdr = &cmd_headers[port][AHCI_SLOT];
    hdr->cfl = sizeof(fis_reg_h2d_t) / 4;
    hdr->write = 0;
    hdr->prdtl = 1;
    hdr->prdbc = 0;
    
    hba_cmd_tbl_t *tbl = cmd_tables[port];
    ahci_memset(tbl, 0, sizeof(hba_cmd_tbl_t));
    
    /* Setup PRDT with physical address */
    tbl->prdt[0].dba = (uint32_t)ident_phys;
    tbl->prdt[0].dbau = (uint32_t)(ident_phys >> 32);
    tbl->prdt[0].dbc = 511;
    tbl->prdt[0].interrupt = 1;
    
    fis_reg_h2d_t *fis = (fis_reg_h2d_t *)tbl->cfis;
    ahci_memset(fis, 0, sizeof(fis_reg_h2d_t));
    fis->fis_type = FIS_TYPE_REG_H2D;
    fis->c = 1;
    fis->command = ATA_CMD_IDENTIFY;
    
    int rc = ahci_run_slot0(port, "IDENTIFY", 0, 0);
    port_busy[port] = 0;
    if (rc != AHCI_OK) {
        pmm_free_page(ident_phys);
        return rc;
    }
    
    /* Parse identify data */
    info->sectors = *(uint64_t *)&ident[100];  /* LBA48 capacity */
    if (info->sectors == 0) {
        info->sectors = *(uint32_t *)&ident[60];  /* LBA28 capacity */
    }
    
    /* Debug: print sector count */
    serial_puts("[AHCI] Sectors: ");
    serial_hex((uint32_t)info->sectors);
    serial_puts("\n");
    
    /* Model string (words 27-46, byte-swapped) */
    for (int i = 0; i < 20; i++) {
        info->model[i*2] = ident[27+i] >> 8;
        info->model[i*2+1] = ident[27+i] & 0xFF;
    }
    info->model[40] = '\0';
    
    /* Trim trailing spaces from model */
    for (int i = 39; i >= 0 && info->model[i] == ' '; i--) {
        info->model[i] = '\0';
    }
    
    /* Serial number (words 10-19, byte-swapped) */
    for (int i = 0; i < 10; i++) {
        info->serial[i*2] = ident[10+i] >> 8;
        info->serial[i*2+1] = ident[10+i] & 0xFF;
    }
    info->serial[20] = '\0';
    
    /* Debug: print model */
    serial_puts("[AHCI] Model: ");
    serial_puts(info->model);
    serial_puts("\n");
    
    pmm_free_page(ident_phys);
    return 0;
}

/*
 * ahci_flush - FLUSH CACHE EXT: the drive writes its volatile cache to media.
 *
 * Returns 0 once the drive reports the flush complete without error, -1 on
 * a bad port, a busy port, a timeout or an error status (each is logged).
 * Called by every filesystem's sync, so a failure here is what makes a
 * shutdown or fsync report -EIO.
 */
int ahci_flush(int port) {
    if (!ahci_initialized || port < 0 || port >= AHCI_MAX_PORTS) {
        serial_puts("[AHCI] Flush refused: no such port\n");
        return -1;
    }
    if (!ahci_ports[port]) {
        serial_puts("[AHCI] Flush refused: no drive on port\n");
        return -1;
    }
    if (!cmd_headers[port] || !cmd_tables[port]) {
        serial_puts("[AHCI] Flush refused: port not set up\n");
        return -1;
    }
    
    hba_port_t *p = ahci_ports[port];
    
    /* Clear pending interrupts */
    p->is = (uint32_t)-1;
    
    /* Slot 0 only: it is the one slot with a command table */
    if (port_down[port] || port_busy[port]) {
        serial_puts("[AHCI] Flush refused: port down or busy\n");
        return -1;
    }
    int slot = (int)AHCI_SLOT;
    
    hba_cmd_header_t *hdr = &cmd_headers[port][slot];
    hdr->cfl = sizeof(fis_reg_h2d_t) / 4;
    hdr->write = 0;
    hdr->prdtl = 0;  /* No data transfer */
    
    hba_cmd_tbl_t *tbl = cmd_tables[port];
    ahci_memset(tbl, 0, sizeof(hba_cmd_tbl_t));
    
    /* Setup FIS for FLUSH CACHE EXTENDED command */
    fis_reg_h2d_t *fis = (fis_reg_h2d_t *)tbl->cfis;
    ahci_memset(fis, 0, sizeof(fis_reg_h2d_t));
    fis->fis_type = FIS_TYPE_REG_H2D;
    fis->c = 1;
    fis->command = ATA_CMD_FLUSH_CACHE_EX;  /* 0xEA - 48-bit flush */
    fis->device = 1 << 6;  /* LBA mode */
    
    /* Wait for port ready */
    int timeout = 100000;
    while ((p->tfd & 0x88) && timeout--) {
        __asm__ volatile("pause");
    }
    if (timeout <= 0) {
        serial_puts("[AHCI] Flush timeout waiting for port\n");
        return -1;
    }
    
    /* Issue command */
    p->ci = 1u << slot;
    
    /* Wait for completion - flush can take longer than normal commands */
    int done = 0;
    for (uint32_t spin = 0; spin < 50000000u; spin++) {
        if (p->is & (1u << 30)) {            /* IS.TFES: task file error */
            serial_puts("[AHCI] Flush failed: drive reported a task file error\n");
            return -1;
        }
        if (!(p->ci & (1u << slot))) { done = 1; break; }
        __asm__ volatile("pause");
    }
    if (!done) {
        serial_puts("[AHCI] Flush failed: timeout\n");
        return -1;
    }
    if (p->tfd & 0x01) {                     /* TFD.STS.ERR */
        serial_puts("[AHCI] Flush failed: drive status ERR\n");
        return -1;
    }
    
    return 0;
}
