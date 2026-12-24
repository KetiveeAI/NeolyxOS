/*
 * NeolyxOS GPT (GUID Partition Table) reader
 *
 * Reads and checks the partition table of a disk (UEFI specification 2.10,
 * section 5.3). Everything on the disk is treated as hostile input: a table is
 * used only when its checksums, bounds and every partition in it are right.
 * Read only: a damaged table is never repaired.
 *
 * Plain C without kernel services, so that host tests link it as it is
 * (tests/host/gpt_test.c).
 *
 * Copyright (c) 2026 KetiveeAI
 */

#ifndef NEOLYX_GPT_H
#define NEOLYX_GPT_H

#include <stdint.h>

#define GPT_SECTOR_SIZE     512u
#define GPT_GUID_SIZE       16u
#define GPT_MAX_PARTITIONS  128u    /* used entries kept; a table with more is refused */
#define GPT_MAX_ENTRIES     1024u   /* entries a table may have, used or not */
#define GPT_MAX_ENTRY_SIZE  4096u

/*
 * The layout of a NeolyxOS disk: docs/kernel/proposals/installer.md, "The disk
 * contract". Change it there first. GUIDs are bytes in on-disk order.
 */
#define NEOLYX_ESP_FIRST_LBA    2048ull
#define NEOLYX_ESP_SECTORS      1048576ull      /* 512 MiB */
#define NEOLYX_PART_ALIGN       2048ull         /* first sector of a partition */

/* C12A7328-F81F-11D2-BA4B-00A0C93EC93B */
#define GPT_TYPE_EFI_SYSTEM_BYTES \
    { 0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B }
/* 5346584E-0000-0100-4E45-4F4C59584F53 */
#define GPT_TYPE_NEOLYX_SYSTEM_BYTES \
    { 0x4E, 0x58, 0x46, 0x53, 0x00, 0x00, 0x00, 0x01, 0x4E, 0x45, 0x4F, 0x4C, 0x59, 0x58, 0x4F, 0x53 }

typedef struct {
    uint8_t  type[GPT_GUID_SIZE];
    uint8_t  guid[GPT_GUID_SIZE];   /* unique to this partition */
    uint64_t first_lba;
    uint64_t last_lba;              /* inclusive */
} gpt_partition_t;

typedef struct {
    uint8_t  disk_guid[GPT_GUID_SIZE];
    uint64_t first_usable;
    uint64_t last_usable;
    int      from_backup;           /* the main table is damaged; this is the backup */
    uint32_t count;
    gpt_partition_t part[GPT_MAX_PARTITIONS];
} gpt_table_t;

typedef enum {
    GPT_OK = 0,
    GPT_ERR_INVALID   = -1,         /* bad argument, or a disk too small for a table */
    GPT_ERR_IO        = -2,         /* sector 0 or both tables cannot be read */
    GPT_ERR_NONE      = -3,         /* no GPT on this disk */
    GPT_ERR_DAMAGED   = -4,         /* a GPT disk, but neither table can be used */
} gpt_result_t;

/* Read @count sectors at @lba; 0 on success. @ctx is the caller's. */
typedef int (*gpt_read_fn)(void *ctx, uint64_t lba, uint32_t count, void *buffer);

/**
 * gpt_read - Read and check the partition table of a disk.
 * @sectors: size of the disk
 * @out:     filled in on GPT_OK, else empty. About 6 KB: not for a kernel stack.
 *
 * A table is used only when all of this holds: the protective MBR; signature,
 * revision, header and entry checksums; the table and the usable area are on
 * the disk and apart from each other; and every used entry lies in the usable
 * area, overlaps no other and has a GUID of its own. The backup is read, at the
 * last sector, only when the main table cannot be used.
 */
gpt_result_t gpt_read(gpt_read_fn read, void *ctx, uint64_t sectors, gpt_table_t *out);

/* The partition with this unique GUID, or 0. An all-zero GUID finds nothing. */
const gpt_partition_t *gpt_find(const gpt_table_t *table, const uint8_t guid[GPT_GUID_SIZE]);

int gpt_guid_equal(const uint8_t a[GPT_GUID_SIZE], const uint8_t b[GPT_GUID_SIZE]);
int gpt_guid_is_zero(const uint8_t guid[GPT_GUID_SIZE]);

/* CRC-32 as GPT uses it. Start with @crc 0; pass the result to continue. */
uint32_t gpt_crc32(uint32_t crc, const void *data, uint32_t size);

const char *gpt_result_text(gpt_result_t result);

#endif /* NEOLYX_GPT_H */
