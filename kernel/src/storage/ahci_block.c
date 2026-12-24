/*
 * AHCI Block Device Adapter for NXFS
 * 
 * Converts AHCI 512-byte sectors to NXFS 4096-byte blocks.
 * Uses PMM for DMA-safe buffers.
 * 
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "storage/ahci_block.h"
#include "drivers/ahci.h"
#include "fs/nxfs.h"
#include "mm/pmm.h"

/* ============ External Dependencies ============ */

extern void serial_puts(const char *s);
extern void serial_putc(char c);

/* ============ Constants ============ */

#define SECTOR_SIZE     512
#define BLOCK_SIZE      4096
#define SECTORS_PER_BLOCK (BLOCK_SIZE / SECTOR_SIZE)  /* 8 */

/* ============ Memory Helpers ============ */

static void ab_memcpy(void *dst, const void *src, uint64_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
}

/* ============ Block Operations ============ */

static nxfs_block_ops_t ahci_nxfs_ops;

int ahci_block_read(void *device, uint64_t block, void *buffer) {
    ahci_block_dev_t *dev = (ahci_block_dev_t *)device;
    if (!dev || !buffer) return -1;
    
    /* The block must be inside this device, which may be one partition */
    uint64_t sector;
    if (block > ~0ULL / SECTORS_PER_BLOCK ||
        ahci_block_locate(dev, block * SECTORS_PER_BLOCK, SECTORS_PER_BLOCK, &sector) != 0) {
        serial_puts("[AHCI_BLK] Read beyond device end\n");
        return -1;
    }
    
    /* Allocate DMA-safe buffer */
    uint64_t dma_phys = pmm_alloc_page();
    if (!dma_phys) {
        serial_puts("[AHCI_BLK] Failed to allocate DMA buffer\n");
        return -1;
    }
    
    uint8_t *dma_buf = (uint8_t *)dma_phys;
    
    /* Read 8 sectors (4KB) */
    if (ahci_read(dev->port, sector, SECTORS_PER_BLOCK, dma_buf) != 0) {
        pmm_free_page(dma_phys);
        serial_puts("[AHCI_BLK] AHCI read failed\n");
        return -1;
    }
    
    /* Copy to user buffer */
    ab_memcpy(buffer, dma_buf, BLOCK_SIZE);
    
    pmm_free_page(dma_phys);
    return 0;
}

int ahci_block_write(void *device, uint64_t block, const void *buffer) {
    ahci_block_dev_t *dev = (ahci_block_dev_t *)device;
    if (!dev || !buffer) return -1;
    
    /* The block must be inside this device, which may be one partition */
    uint64_t sector;
    if (block > ~0ULL / SECTORS_PER_BLOCK ||
        ahci_block_locate(dev, block * SECTORS_PER_BLOCK, SECTORS_PER_BLOCK, &sector) != 0) {
        serial_puts("[AHCI_BLK] Write beyond device end\n");
        return -1;
    }
    
    /* Allocate DMA-safe buffer */
    uint64_t dma_phys = pmm_alloc_page();
    if (!dma_phys) {
        serial_puts("[AHCI_BLK] Failed to allocate DMA buffer\n");
        return -1;
    }
    
    uint8_t *dma_buf = (uint8_t *)dma_phys;
    
    /* Copy from user buffer */
    ab_memcpy(dma_buf, buffer, BLOCK_SIZE);
    
    /* Write 8 sectors (4KB) */
    if (ahci_write(dev->port, sector, SECTORS_PER_BLOCK, dma_buf) != 0) {
        pmm_free_page(dma_phys);
        serial_puts("[AHCI_BLK] AHCI write failed\n");
        return -1;
    }
    
    pmm_free_page(dma_phys);
    return 0;
}

uint64_t ahci_block_get_count(void *device) {
    ahci_block_dev_t *dev = (ahci_block_dev_t *)device;
    if (!dev) return 0;
    return dev->block_count;
}

uint32_t ahci_block_get_size(void *device) {
    (void)device;
    return BLOCK_SIZE;
}

/* ============ Initialization ============ */

#define MAX_BLOCK_DEVICES 8

static ahci_block_dev_t block_devices[MAX_BLOCK_DEVICES];
static uint8_t block_device_used[MAX_BLOCK_DEVICES];

static void ab_log_port(const char *what, int port) {
    serial_puts(what);
    if (port >= 10) serial_putc((char)('0' + port / 10));
    serial_putc((char)('0' + port % 10));
    serial_puts("\n");
}

/* Open sectors @start.. of the disk on @port; @count 0 means the whole disk */
static ahci_block_dev_t *ab_open(int port, uint64_t start, uint64_t count) {
    ahci_drive_t drive;
    drive.sectors = 0;
    if (ahci_identify(port, &drive) != 0 || drive.sectors == 0) {
        serial_puts("[AHCI_BLK] Failed to identify drive\n");
        return NULL;
    }
    if (start >= drive.sectors || count > drive.sectors - start) {
        ab_log_port("[AHCI_BLK] ERROR: refused a partition outside the disk on port ", port);
        return NULL;
    }
    
    for (int i = 0; i < MAX_BLOCK_DEVICES; i++) {
        if (block_device_used[i]) continue;
        block_device_used[i] = 1;
        ahci_block_dev_t *dev = &block_devices[i];
        dev->port = port;
        dev->sector_count = count ? count : drive.sectors;
        dev->block_count = dev->sector_count / SECTORS_PER_BLOCK;
        dev->partition_offset = start;
        return dev;
    }
    serial_puts("[AHCI_BLK] ERROR: too many open devices\n");
    return NULL;
}

ahci_block_dev_t *ahci_block_open(int port) {
    ahci_block_dev_t *dev = ab_open(port, 0, 0);
    if (dev) ab_log_port("[AHCI_BLK] Opened port ", port);
    return dev;
}

ahci_block_dev_t *ahci_block_open_partition(int port, uint64_t start_sector, uint64_t sector_count) {
    if (sector_count == 0) {
        serial_puts("[AHCI_BLK] ERROR: refused an empty partition\n");
        return NULL;
    }
    ahci_block_dev_t *dev = ab_open(port, start_sector, sector_count);
    if (dev) ab_log_port("[AHCI_BLK] Opened partition on port ", port);
    return dev;
}

/* Flush the drive's write cache (FLUSH CACHE EXT). 0 on success. */
int ahci_block_flush(void *device) {
    ahci_block_dev_t *dev = (ahci_block_dev_t *)device;
    if (!dev) return -1;
    return ahci_flush(dev->port);
}

void ahci_block_close(ahci_block_dev_t *dev) {
    for (int i = 0; i < MAX_BLOCK_DEVICES; i++) {
        if (dev != &block_devices[i]) continue;
        /* A handle used by mistake afterwards reads and writes nothing */
        dev->sector_count = 0;
        dev->block_count = 0;
        block_device_used[i] = 0;
    }
}

int ahci_block_init(void) {
    serial_puts("[AHCI_BLK] Initializing AHCI block adapter...\n");
    
    /* Set up NXFS block operations */
    ahci_nxfs_ops.read_block = ahci_block_read;
    ahci_nxfs_ops.write_block = ahci_block_write;
    ahci_nxfs_ops.get_block_count = ahci_block_get_count;
    ahci_nxfs_ops.get_block_size = ahci_block_get_size;
    ahci_nxfs_ops.flush = ahci_block_flush;
    
    /* Register with NXFS */
    nxfs_set_block_ops(&ahci_nxfs_ops);
    
    /* Devices opened before stay open: this may be called again, to have NXFS
     * use this adapter */
    
    serial_puts("[AHCI_BLK] Ready\n");
    return 0;
}
