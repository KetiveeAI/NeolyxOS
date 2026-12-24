/*
 * AHCI Block Device Adapter for NXFS
 * 
 * Bridges AHCI driver to NXFS block device operations.
 * Converts between AHCI sectors (512 bytes) and NXFS blocks (4096 bytes).
 * 
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_AHCI_BLOCK_H
#define NEOLYX_AHCI_BLOCK_H

#include <stddef.h>
#include <stdint.h>

/* AHCI block device handle */
typedef struct {
    int port;               /* AHCI port number */
    uint64_t sector_count;  /* Total sectors on device/partition */
    uint64_t block_count;   /* Total 4KB blocks (sector_count / 8) */
    uint64_t partition_offset; /* Offset in sectors from start of disk */
} ahci_block_dev_t;

/**
 * Where on the disk a range of sectors of this device is. The only place that
 * turns a sector of a partition into one of the disk: every read and write of a
 * file system goes through it, so nothing can reach outside its partition.
 *
 * @param sector First sector, counted from the start of the device
 * @param count  Number of sectors, not 0
 * @param lba    Out: first sector on the disk
 * @return 0, or -1 when any part of the range is outside the device
 */
static inline int ahci_block_locate(const ahci_block_dev_t *dev, uint64_t sector,
                                    uint64_t count, uint64_t *lba) {
    if (!dev || !lba || count == 0) return -1;
    if (sector >= dev->sector_count || count > dev->sector_count - sector) return -1;
    if (sector > ~0ULL - dev->partition_offset) return -1;
    *lba = dev->partition_offset + sector;
    return 0;
}

/**
 * Initialize AHCI block device adapter.
 * Must be called before using NXFS with AHCI.
 * 
 * @return 0 on success
 */
int ahci_block_init(void);

/**
 * Open an AHCI port as a block device.
 * 
 * @param port AHCI port number
 * @return Block device handle or NULL on error
 */
ahci_block_dev_t *ahci_block_open(int port);

/**
 * Open an AHCI partition as a block device. Refused when it is empty or any
 * part of it is outside the disk.
 * 
 * @param port AHCI port number
 * @param start_sector Start sector (LBA) of partition
 * @param sector_count Size of partition in sectors
 * @return Block device handle or NULL on error
 */
ahci_block_dev_t *ahci_block_open_partition(int port, uint64_t start_sector, uint64_t sector_count);

/**
 * Flush the drive write cache under this device (FLUSH CACHE EXT).
 * @return 0 on success, -1 on failure (logged by the AHCI driver)
 */
int ahci_block_flush(void *device);

/**
 * Close an AHCI block device. Its handle must not be used afterwards: unmount
 * the volume first. NULL is ignored.
 */
void ahci_block_close(ahci_block_dev_t *dev);

/**
 * Read a 4KB block from AHCI device.
 * 
 * @param device Block device handle
 * @param block Block number (4KB block)
 * @param buffer Buffer to read into (must be 4096 bytes)
 * @return 0 on success
 */
int ahci_block_read(void *device, uint64_t block, void *buffer);

/**
 * Write a 4KB block to AHCI device.
 * 
 * @param device Block device handle
 * @param block Block number (4KB block)
 * @param buffer Data to write (must be 4096 bytes)
 * @return 0 on success
 */
int ahci_block_write(void *device, uint64_t block, const void *buffer);

/**
 * Get total block count (4KB blocks).
 */
uint64_t ahci_block_get_count(void *device);

/**
 * Get block size (always 4096).
 */
uint32_t ahci_block_get_size(void *device);

#endif /* NEOLYX_AHCI_BLOCK_H */
