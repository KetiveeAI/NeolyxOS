/*
 * NeolyxOS GPT writer. See storage/gpt_write.h.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include "storage/gpt_write.h"

#define ENTRIES         128u
#define ENTRY_SIZE      128u
#define ENTRY_SECTORS   (GPT_TABLE_SECTORS - 1)
#define HEADER_SIZE     92u
#define NAME_MAX        36u

static void put(uint8_t *p, uint64_t value, uint32_t bytes) {
    for (uint32_t i = 0; i < bytes; i++) p[i] = (uint8_t)(value >> (8 * i));
}

static void zero(uint8_t *p, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) p[i] = 0;
}

static int same(const uint8_t *a, const uint8_t *b, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) if (a[i] != b[i]) return 0;
    return 1;
}

void gpt_make_guid(uint8_t r[GPT_GUID_SIZE]) {
    if (!r) return;
    r[7] = (uint8_t)((r[7] & 0x0F) | 0x40);     /* the first three fields are little-endian */
    r[8] = (uint8_t)((r[8] & 0x3F) | 0x80);
}

static int disk_ok(const gpt_disk_t *d, uint64_t sectors) {
    return d && d->read && d->write && d->flush && sectors > GPT_WIPE_SECTORS + GPT_TABLE_SECTORS;
}

static int parts_ok(const gpt_new_partition_t *p, uint32_t count, uint64_t sectors) {
    if (!p || count == 0 || count > ENTRIES) return 0;
    for (uint32_t i = 0; i < count; i++) {
        if (p[i].first_lba > p[i].last_lba || p[i].last_lba > gpt_last_usable(sectors)) return 0;
        if (p[i].first_lba < gpt_first_usable() || p[i].first_lba % NEOLYX_PART_ALIGN) return 0;
        if (gpt_guid_is_zero(p[i].guid) || gpt_guid_is_zero(p[i].type) || !p[i].name) return 0;
        for (uint32_t j = 0; j < i; j++) {
            if (p[i].first_lba <= p[j].last_lba && p[j].first_lba <= p[i].last_lba) return 0;
            if (gpt_guid_equal(p[i].guid, p[j].guid)) return 0;
        }
    }
    return 1;
}

gpt_result_t gpt_wipe(const gpt_disk_t *d, uint64_t sectors, void *work) {
    if (!disk_ok(d, sectors) || !work) return GPT_ERR_INVALID;
    zero(work, GPT_WORK_BYTES);
    for (uint32_t at = 0; at < GPT_WIPE_SECTORS; ) {
        uint32_t n = GPT_WIPE_SECTORS - at;
        if (n > GPT_TABLE_SECTORS) n = GPT_TABLE_SECTORS;
        if (d->write(d->ctx, at, n, work) != 0) return GPT_ERR_IO;
        at += n;
    }
    if (d->write(d->ctx, sectors - GPT_TABLE_SECTORS, GPT_TABLE_SECTORS, work) != 0) return GPT_ERR_IO;
    return d->flush(d->ctx) == 0 ? GPT_OK : GPT_ERR_IO;
}

static void make_header(uint8_t *h, uint64_t at, uint64_t other, uint64_t entries_at, uint64_t sectors,
                        const uint8_t *disk_guid, uint32_t entries_crc) {
    static const uint8_t signature[8] = { 'E', 'F', 'I', ' ', 'P', 'A', 'R', 'T' };
    zero(h, GPT_SECTOR_SIZE);
    for (uint32_t i = 0; i < 8; i++) h[i] = signature[i];
    put(h + 8, 0x00010000, 4);
    put(h + 12, HEADER_SIZE, 4);
    put(h + 24, at, 8);
    put(h + 32, other, 8);
    put(h + 40, gpt_first_usable(), 8);
    put(h + 48, gpt_last_usable(sectors), 8);
    for (uint32_t i = 0; i < GPT_GUID_SIZE; i++) h[56 + i] = disk_guid[i];
    put(h + 72, entries_at, 8);
    put(h + 80, ENTRIES, 4);
    put(h + 84, ENTRY_SIZE, 4);
    put(h + 88, entries_crc, 4);
    put(h + 16, gpt_crc32(0, h, HEADER_SIZE), 4);
}

/* Write @count sectors and compare what the disk gives back */
static gpt_result_t write_checked(const gpt_disk_t *d, uint64_t lba, uint32_t count,
                                  const uint8_t *data, uint8_t *back) {
    if (d->write(d->ctx, lba, count, data) != 0 || d->flush(d->ctx) != 0) return GPT_ERR_IO;
    if (d->read(d->ctx, lba, count, back) != 0) return GPT_ERR_IO;
    return same(data, back, count * GPT_SECTOR_SIZE) ? GPT_OK : GPT_ERR_IO;
}

gpt_result_t gpt_write(const gpt_disk_t *d, uint64_t sectors, const uint8_t disk_guid[GPT_GUID_SIZE],
                       const gpt_new_partition_t *parts, uint32_t count, void *work) {
    if (!disk_ok(d, sectors) || !work || !disk_guid || gpt_guid_is_zero(disk_guid)) return GPT_ERR_INVALID;
    if (!parts_ok(parts, count, sectors)) return GPT_ERR_INVALID;

    /* One table in memory: a sector for the header, then the entries. The
     * backup has them the other way round, so the header is there twice. */
    uint8_t *table = work, *back = table + GPT_TABLE_SECTORS * GPT_SECTOR_SIZE;
    uint8_t *entries = table + GPT_SECTOR_SIZE;
    zero(table, GPT_TABLE_SECTORS * GPT_SECTOR_SIZE);
    for (uint32_t i = 0; i < count; i++) {
        uint8_t *e = entries + i * ENTRY_SIZE;
        for (uint32_t k = 0; k < GPT_GUID_SIZE; k++) {
            e[k] = parts[i].type[k];
            e[16 + k] = parts[i].guid[k];
        }
        put(e + 32, parts[i].first_lba, 8);
        put(e + 40, parts[i].last_lba, 8);
        for (uint32_t k = 0; k < NAME_MAX && parts[i].name[k]; k++) e[56 + 2 * k] = (uint8_t)parts[i].name[k];
    }
    uint32_t crc = gpt_crc32(0, entries, ENTRIES * ENTRY_SIZE);
    uint64_t last = sectors - 1;

    /* Backup: entries, then its header in the last sector */
    gpt_result_t rc = write_checked(d, last - ENTRY_SECTORS, ENTRY_SECTORS, entries, back);
    if (rc != GPT_OK) return rc;
    make_header(table, last, 1, last - ENTRY_SECTORS, sectors, disk_guid, crc);
    rc = write_checked(d, last, 1, table, back);
    if (rc != GPT_OK) return rc;

    make_header(table, 1, last, 2, sectors, disk_guid, crc);
    rc = write_checked(d, 1, GPT_TABLE_SECTORS, table, back);
    if (rc != GPT_OK) return rc;

    /* Protective MBR: one partition of type EE over the whole disk */
    zero(table, GPT_SECTOR_SIZE);
    uint8_t *e = table + 446;
    e[2] = 0x02;                                /* CHS 0/0/2, the sector after the MBR */
    e[4] = 0xEE;
    e[5] = e[6] = e[7] = 0xFF;
    put(e + 8, 1, 4);
    put(e + 12, last > 0xFFFFFFFFu ? 0xFFFFFFFFu : last, 4);
    table[510] = 0x55;
    table[511] = 0xAA;
    return write_checked(d, 0, 1, table, back);
}
