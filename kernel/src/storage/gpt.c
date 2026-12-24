/*
 * NeolyxOS GPT (GUID Partition Table) reader. See include/storage/gpt.h.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include "storage/gpt.h"

#define MBR_ENTRIES         446u
#define MBR_TYPE_GPT        0xEEu
#define HEADER_LBA          1u
#define HEADER_MIN          92u         /* bytes the specification defines */
#define ENTRY_MIN           128u
#define REVISION_MAJOR      1u

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t get64(const uint8_t *p) {
    return (uint64_t)get32(p) | (uint64_t)get32(p + 4) << 32;
}

static void copy_guid(uint8_t *to, const uint8_t *from) {
    for (uint32_t i = 0; i < GPT_GUID_SIZE; i++) to[i] = from[i];
}

int gpt_guid_equal(const uint8_t a[GPT_GUID_SIZE], const uint8_t b[GPT_GUID_SIZE]) {
    for (uint32_t i = 0; i < GPT_GUID_SIZE; i++) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
}

int gpt_guid_is_zero(const uint8_t guid[GPT_GUID_SIZE]) {
    for (uint32_t i = 0; i < GPT_GUID_SIZE; i++) {
        if (guid[i]) return 0;
    }
    return 1;
}

uint32_t gpt_crc32(uint32_t crc, const void *data, uint32_t size) {
    const uint8_t *p = (const uint8_t *)data;
    crc = ~crc;
    while (size--) {
        crc ^= *p++;
        for (int i = 0; i < 8; i++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

const char *gpt_result_text(gpt_result_t result) {
    switch (result) {
        case GPT_OK:          return "ok";
        case GPT_ERR_INVALID: return "invalid disk";
        case GPT_ERR_IO:      return "the partition table cannot be read";
        case GPT_ERR_NONE:    return "no GPT";
        case GPT_ERR_DAMAGED: return "the partition table is damaged";
    }
    return "unknown";
}

const gpt_partition_t *gpt_find(const gpt_table_t *table, const uint8_t guid[GPT_GUID_SIZE]) {
    if (!table || !guid || gpt_guid_is_zero(guid) || table->count > GPT_MAX_PARTITIONS) return 0;
    for (uint32_t i = 0; i < table->count; i++) {
        if (gpt_guid_equal(table->part[i].guid, guid)) return &table->part[i];
    }
    return 0;
}

/* Add one used entry, or refuse it. */
static int take_entry(gpt_table_t *t, const uint8_t *e) {
    if (gpt_guid_is_zero(e)) return 1;      /* type zero: unused */
    if (t->count >= GPT_MAX_PARTITIONS) return 0;

    uint64_t first = get64(e + 32), last = get64(e + 40);
    if (first > last || first < t->first_usable || last > t->last_usable) return 0;
    if (gpt_guid_is_zero(e + 16)) return 0;
    for (uint32_t i = 0; i < t->count; i++) {
        const gpt_partition_t *p = &t->part[i];
        if (first <= p->last_lba && p->first_lba <= last) return 0;
        if (gpt_guid_equal(p->guid, e + 16)) return 0;
    }

    gpt_partition_t *p = &t->part[t->count++];
    copy_guid(p->type, e);
    copy_guid(p->guid, e + 16);
    p->first_lba = first;
    p->last_lba = last;
    return 1;
}

/* Read the table whose header is at @at. GPT_OK, GPT_ERR_IO or GPT_ERR_DAMAGED. */
static gpt_result_t read_table(gpt_read_fn read, void *ctx, uint64_t sectors, uint64_t at, gpt_table_t *t) {
    static const uint8_t signature[8] = { 'E', 'F', 'I', ' ', 'P', 'A', 'R', 'T' };
    uint8_t s[GPT_SECTOR_SIZE];

    t->count = 0;
    if (read(ctx, at, 1, s) != 0) return GPT_ERR_IO;
    for (uint32_t i = 0; i < 8; i++) {
        if (s[i] != signature[i]) return GPT_ERR_DAMAGED;
    }

    uint32_t header_size = get32(s + 12), header_crc = get32(s + 16);
    if (get32(s + 8) >> 16 != REVISION_MAJOR) return GPT_ERR_DAMAGED;
    if (header_size < HEADER_MIN || header_size > GPT_SECTOR_SIZE) return GPT_ERR_DAMAGED;
    for (uint32_t i = 16; i < 20; i++) s[i] = 0;    /* summed as zero */
    if (gpt_crc32(0, s, header_size) != header_crc) return GPT_ERR_DAMAGED;
    if (get64(s + 24) != at) return GPT_ERR_DAMAGED;

    t->first_usable = get64(s + 40);
    t->last_usable = get64(s + 48);
    copy_guid(t->disk_guid, s + 56);
    uint64_t entries_at = get64(s + 72);
    uint32_t entries = get32(s + 80), entry_size = get32(s + 84), entries_crc = get32(s + 88);

    /* An entry is 128 * 2^n bytes. So it fills sectors, or a sector holds a
     * whole number of them. */
    if (entries == 0 || entries > GPT_MAX_ENTRIES) return GPT_ERR_DAMAGED;
    if (entry_size < ENTRY_MIN || entry_size > GPT_MAX_ENTRY_SIZE || (entry_size & (entry_size - 1))) {
        return GPT_ERR_DAMAGED;
    }
    uint32_t bytes = entries * entry_size;          /* at most 4 MB */
    uint64_t length = (bytes + GPT_SECTOR_SIZE - 1) / GPT_SECTOR_SIZE;

    /* Both tables lie outside the usable area, and nothing is off the disk.
     * No sum here can overflow: each value is checked against the size first. */
    if (t->first_usable > t->last_usable || t->last_usable >= sectors) return GPT_ERR_DAMAGED;
    if (entries_at >= sectors || length > sectors - entries_at) return GPT_ERR_DAMAGED;
    if (at == HEADER_LBA) {
        if (entries_at <= at || entries_at + length > t->first_usable) return GPT_ERR_DAMAGED;
    } else {
        if (t->first_usable <= HEADER_LBA) return GPT_ERR_DAMAGED;
        if (entries_at <= t->last_usable || entries_at + length > at) return GPT_ERR_DAMAGED;
    }

    uint32_t crc = 0, left = bytes;
    int good = 1;
    for (uint64_t i = 0; i < length; i++) {
        if (read(ctx, entries_at + i, 1, s) != 0) return GPT_ERR_IO;
        uint32_t n = left < GPT_SECTOR_SIZE ? left : GPT_SECTOR_SIZE;
        crc = gpt_crc32(crc, s, n);
        /* Entries larger than a sector start in every (size / 512)th one */
        uint32_t offset = (uint32_t)(i * GPT_SECTOR_SIZE);
        for (uint32_t j = 0; j < n && good; j += ENTRY_MIN) {
            if ((offset + j) % entry_size == 0) good = take_entry(t, s + j);
        }
        left -= n;
    }
    return good && crc == entries_crc ? GPT_OK : GPT_ERR_DAMAGED;
}

static void clear_table(gpt_table_t *t) {
    uint8_t *p = (uint8_t *)t;
    for (uint32_t i = 0; i < sizeof(*t); i++) p[i] = 0;
}

gpt_result_t gpt_read(gpt_read_fn read, void *ctx, uint64_t sectors, gpt_table_t *out) {
    uint8_t mbr[GPT_SECTOR_SIZE];

    if (!out) return GPT_ERR_INVALID;
    clear_table(out);
    if (!read || sectors < 6) return GPT_ERR_INVALID;   /* MBR, two headers, two tables, one sector */

    /* Without the protective MBR a table is a leftover of an earlier use */
    if (read(ctx, 0, 1, mbr) != 0) return GPT_ERR_IO;
    if (mbr[510] != 0x55 || mbr[511] != 0xAA) return GPT_ERR_NONE;
    int protective = 0;
    for (uint32_t i = 0; i < 4; i++) {
        if (mbr[MBR_ENTRIES + 16 * i + 4] == MBR_TYPE_GPT) protective = 1;
    }
    if (!protective) return GPT_ERR_NONE;

    gpt_result_t first = read_table(read, ctx, sectors, HEADER_LBA, out);
    if (first == GPT_OK) return GPT_OK;
    clear_table(out);
    gpt_result_t second = read_table(read, ctx, sectors, sectors - 1, out);
    if (second == GPT_OK) {
        out->from_backup = 1;
        return GPT_OK;
    }
    clear_table(out);
    return first == GPT_ERR_IO && second == GPT_ERR_IO ? GPT_ERR_IO : GPT_ERR_DAMAGED;
}
