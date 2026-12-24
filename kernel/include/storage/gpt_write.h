/*
 * NeolyxOS GPT (GUID Partition Table) writer
 *
 * Used by the installer only. It writes the two tables of a disk that is about
 * to be erased; reading and checking a table is storage/gpt.h. The layout is
 * the disk contract in docs/kernel/proposals/installer.md.
 *
 * Plain C without kernel services: tests/host/install_core_test.c links it as it
 * is and checks the result with sgdisk.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#ifndef NEOLYX_GPT_WRITE_H
#define NEOLYX_GPT_WRITE_H

#include <stdint.h>
#include "storage/gpt.h"

/* The disk. All return 0 on success; @ctx is the caller's. */
typedef struct {
    int (*read)(void *ctx, uint64_t lba, uint32_t count, void *buffer);
    int (*write)(void *ctx, uint64_t lba, uint32_t count, const void *buffer);
    int (*flush)(void *ctx);
    void *ctx;
} gpt_disk_t;

typedef struct {
    uint8_t  type[GPT_GUID_SIZE];
    uint8_t  guid[GPT_GUID_SIZE];
    uint64_t first_lba, last_lba;   /* inclusive */
    const char *name;               /* ASCII, at most 36 characters */
} gpt_new_partition_t;

/* Sectors of one table, header included; the main one is behind the MBR */
#define GPT_TABLE_SECTORS   33u
/* Scratch memory for both functions; not for a kernel stack */
#define GPT_WORK_BYTES      (2u * GPT_TABLE_SECTORS * GPT_SECTOR_SIZE)
/* Cleared at the start of the disk: up to the first partition */
#define GPT_WIPE_SECTORS    2048u

static inline uint64_t gpt_first_usable(void) { return GPT_TABLE_SECTORS + 1; }
/* Only for a disk with more than 2 * GPT_TABLE_SECTORS + 1 sectors */
static inline uint64_t gpt_last_usable(uint64_t sectors) { return sectors - GPT_TABLE_SECTORS - 1; }

/* A random GUID (version 4) from 16 random bytes, in place */
void gpt_make_guid(uint8_t random[GPT_GUID_SIZE]);

/**
 * gpt_wipe - Make sure nothing on the disk is a volume or a table any more:
 * zeros over its first GPT_WIPE_SECTORS sectors and over the backup table,
 * then a flush. @work: GPT_WORK_BYTES.
 */
gpt_result_t gpt_wipe(const gpt_disk_t *disk, uint64_t sectors, void *work);

/**
 * gpt_write - Write protective MBR, main and backup table, and read them back.
 *
 * Every partition must lie in the usable area, start on NEOLYX_PART_ALIGN,
 * overlap no other and have a GUID of its own; otherwise nothing is written.
 * The MBR goes last, after a flush: before it, no table on the disk counts.
 * GPT_OK only when the disk gave back what was written.
 */
gpt_result_t gpt_write(const gpt_disk_t *disk, uint64_t sectors, const uint8_t disk_guid[GPT_GUID_SIZE],
                       const gpt_new_partition_t *parts, uint32_t count, void *work);

#endif /* NEOLYX_GPT_WRITE_H */
