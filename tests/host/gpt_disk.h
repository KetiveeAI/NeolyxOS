/*
 * Makes partition tables in memory for gpt_test.c and boot_volume_test.c. Both
 * can also make wrong ones: change a field, then gpt_sum() to give the damaged
 * table correct checksums again, as an attacker would.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#ifndef GPT_DISK_H
#define GPT_DISK_H

#include <stdint.h>
#include <string.h>
#include "storage/gpt.h"

typedef uint8_t sector_t[512];

static inline void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static inline void put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static inline uint32_t read32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* Set entry @i of the array at @lba. @type and @id fill the GUIDs' bytes. */
static inline uint8_t *gpt_entry(sector_t *d, uint64_t lba, uint32_t size, uint32_t i,
                                 const uint8_t *type, uint8_t id, uint64_t first, uint64_t last) {
    uint8_t *e = d[lba] + (uint64_t)i * size;
    memset(e, 0, size);
    memcpy(e, type, 16);
    memset(e + 16, id, 16);
    put64(e + 32, first);
    put64(e + 40, last);
    return e;
}

/* Checksums of the header at @at and its @entries entries of @size at @array */
static inline void gpt_sum(sector_t *d, uint64_t at, uint64_t array, uint32_t bytes) {
    uint8_t *h = d[at];
    put32(h + 88, gpt_crc32(0, d[array], bytes));
    put32(h + 16, 0);
    uint32_t size = read32(h + 12);
    put32(h + 16, gpt_crc32(0, h, size <= 512 ? size : 92));
}

/* Write a header. The entries are already in place. */
static inline void gpt_header(sector_t *d, uint64_t sectors, uint64_t at, uint64_t array,
                              uint32_t entries, uint32_t size) {
    uint64_t length = ((uint64_t)entries * size + 511) / 512;
    uint8_t *h = d[at];
    memset(h, 0, 512);
    memcpy(h, "EFI PART", 8);
    put32(h + 8, 0x00010000);
    put32(h + 12, 92);
    put64(h + 24, at);
    put64(h + 32, at == 1 ? sectors - 1 : 1);
    put64(h + 40, 2 + length);
    put64(h + 48, sectors - 2 - length);
    memset(h + 56, 0xD1, 16);
    put64(h + 72, array);
    put32(h + 80, entries);
    put32(h + 84, size);
    gpt_sum(d, at, array, entries * size);
}

static inline void gpt_mbr(sector_t *d) {
    memset(d[0], 0, 512);
    d[0][446 + 4] = 0xEE;
    put32(d[0] + 446 + 8, 1);
    put32(d[0] + 446 + 12, 0xFFFFFFFF);
    d[0][510] = 0x55;
    d[0][511] = 0xAA;
}

/* Finish a disk whose @entries entries of 128 bytes were set at sector 2 */
static inline void gpt_finish(sector_t *d, uint64_t sectors, uint32_t entries) {
    uint32_t length = (entries * 128 + 511) / 512;
    gpt_mbr(d);
    memcpy(d[sectors - 1 - length], d[2], length * 512);
    gpt_header(d, sectors, 1, 2, entries, 128);
    gpt_header(d, sectors, sectors - 1, sectors - 1 - length, entries, 128);
}

#endif /* GPT_DISK_H */
