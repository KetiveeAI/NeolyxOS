/*
 * NeolyxOS boot volume: finds and mounts the volume the system runs from.
 *
 * The rules are in docs/kernel/proposals/installer.md, "How the kernel mounts".
 *
 * Copyright (c) 2026 KetiveeAI
 */

#ifndef NEOLYX_BOOT_VOLUME_H
#define NEOLYX_BOOT_VOLUME_H

#include <stdint.h>

/**
 * boot_volume_mount - Mount the system the loader was started from.
 * @guid: GUID of the partition the loader was started from, 16 bytes in
 *        on-disk order
 *
 * Looks for the partition in the GPT of every AHCI disk, mounts the system
 * partition of the same disk at / and the EFI folder of the EFI partition at
 * /EFI. Never uses another disk: when anything is missing or ambiguous it
 * mounts nothing at / and logs why. Call it once, after vfs_init(), the file
 * systems' init and ahci_block_init().
 *
 * Returns 0 when / is mounted (also when only /EFI could not be), else -1.
 */
int boot_volume_mount(const uint8_t guid[16]);

/**
 * boot_volume_mount_whole_disk - Mount the FAT32 volume that fills the disk on
 * AHCI port 0 at /: for a loader that passes no GUID, so for images without
 * partitions. Returns 0, or -1 (logged).
 */
int boot_volume_mount_whole_disk(void);

/** boot_volume_port - AHCI port of the disk at /, or -1 when none is mounted. */
int boot_volume_port(void);

#endif /* NEOLYX_BOOT_VOLUME_H */
