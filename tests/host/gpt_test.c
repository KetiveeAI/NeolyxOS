/*
 * NeolyxOS host test: the partition table reader (kernel/src/storage/gpt.c)
 *
 * Good tables, every single damaged byte, wrong tables with correct checksums,
 * unreadable sectors and random changes. The disk is one allocation of exactly
 * its size and every read is checked, so reading outside it is seen.
 *
 * gcc -std=gnu11 -O2 -Wall -Wextra -fsanitize=address,undefined -idirafter kernel/include \
 *     tests/host/gpt_test.c kernel/src/storage/gpt.c -o /tmp/gpt_test && /tmp/gpt_test
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include <stdio.h>
#include <stdlib.h>
#include "gpt_disk.h"

static int checks, failures;
#define CHECK(c, ...) do { checks++; if (!(c)) { \
    if (failures++ < 20) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

#define SECTORS 4096u
static const uint8_t EFI[16] = GPT_TYPE_EFI_SYSTEM_BYTES, SYS[16] = GPT_TYPE_NEOLYX_SYSTEM_BYTES;
static sector_t *disk, *good;
static uint64_t outside, bad_sector;    /* 0 = none: sector 0 has its own test */
static int mbr_bad;
static gpt_table_t t;

static int rd(void *ctx, uint64_t lba, uint32_t count, void *buffer) {
    uint64_t sectors = *(uint64_t *)ctx;
    if (count == 0 || lba >= sectors || count > sectors - lba) { outside++; return -1; }
    if ((bad_sector && lba == bad_sector) || (mbr_bad && lba == 0)) return -1;
    memcpy(buffer, disk[lba], (size_t)count * 512);
    return 0;
}
static gpt_result_t run(uint64_t sectors) { return gpt_read(rd, &sectors, sectors, &t); }

/* Only the sectors a test writes to, tables and first partitions: this runs often */
static void reset(void) {
    memcpy(disk, good, 130 * 512);
    memcpy(disk[SECTORS - 34], good[SECTORS - 34], 34 * 512);
}
/* The table most tests start from. The ones with many thousand cases use one
 * with few entries: the same code reads it and it is much faster to sum. */
static uint32_t entries;
static void make_good(uint32_t n) {
    entries = n;
    memset(good, 0, SECTORS * 512);
    memset(disk, 0, SECTORS * 512);
    gpt_entry(good, 2, 128, 0, EFI, 0x11, 64, 127);
    gpt_entry(good, 2, 128, 1, SYS, 0x22, 128, SECTORS - 34);
    gpt_finish(good, SECTORS, n);
}
static void break_backup(void) { disk[SECTORS - 1][0] ^= 1; }

/* What must hold for every accepted table */
static void check_sane(void) {
    CHECK(t.count <= GPT_MAX_PARTITIONS && t.last_usable < SECTORS, "count or usable area");
    for (uint32_t i = 0; i < t.count; i++) {
        const gpt_partition_t *p = &t.part[i];
        CHECK(p->first_lba >= 2 && p->first_lba <= p->last_lba && p->last_lba < SECTORS - 1, "partition %u off the disk", i);
        for (uint32_t j = 0; j < i; j++)
            CHECK(p->first_lba > t.part[j].last_lba || t.part[j].first_lba > p->last_lba, "%u and %u overlap", i, j);
    }
}

static void test_good(void) {
    uint8_t id[16];
    CHECK(gpt_crc32(0, "123456789", 9) == 0xCBF43926u, "crc32 check value");
    CHECK(gpt_crc32(gpt_crc32(0, "1234", 4), "56789", 5) == 0xCBF43926u, "crc32 in parts");
    reset();
    CHECK(run(SECTORS) == GPT_OK && t.count == 2 && !t.from_backup, "good table");
    CHECK(t.part[0].first_lba == 64 && t.part[0].last_lba == 127 && gpt_guid_equal(t.part[0].type, EFI), "first");
    memset(id, 0x22, 16);
    CHECK(gpt_find(&t, id) == &t.part[1] && gpt_guid_equal(t.part[1].type, SYS), "find");
    memset(id, 0x33, 16);
    CHECK(!gpt_find(&t, id), "find: not there");
    memset(id, 0, 16);
    CHECK(!gpt_find(&t, id) && !gpt_find(NULL, id) && !gpt_find(&t, NULL), "find: zero and NULL");

    /* A virtual disk that was made larger: the backup is not at its end */
    CHECK(run(SECTORS - 1) != GPT_OK || t.last_usable < SECTORS - 1, "smaller disk");
    memset(disk[SECTORS - 1], 0, 512);
    CHECK(run(SECTORS) == GPT_OK && !t.from_backup, "no backup at the end");

    /* Entry sizes other than 128 */
    for (uint32_t size = 256; size <= 4096; size *= 2) {
        memset(disk, 0, SECTORS * 512);
        gpt_mbr(disk);
        gpt_entry(disk, 2, size, 0, EFI, 0x11, 700, 710);
        gpt_entry(disk, 2, size, 7, SYS, 0x22, 711, 720);
        gpt_header(disk, SECTORS, 1, 2, 8, size);
        CHECK(run(SECTORS) == GPT_OK && t.count == 2 && t.part[1].last_lba == 720, "entries of %u bytes", size);
    }
    /* A number of entries that does not fill its last sector */
    memset(disk, 0, SECTORS * 512);
    gpt_mbr(disk);
    gpt_entry(disk, 2, 128, 4, EFI, 0x11, 700, 710);
    gpt_header(disk, SECTORS, 1, 2, 5, 128);
    CHECK(run(SECTORS) == GPT_OK && t.count == 1, "five entries");
}

static void test_no_table(void) {
    reset();
    disk[0][510] = 0;
    CHECK(run(SECTORS) == GPT_ERR_NONE && t.count == 0, "no boot signature");
    reset();
    disk[0][446 + 4] = 0x0C;
    CHECK(run(SECTORS) == GPT_ERR_NONE, "a table left behind on an MBR disk");
    memset(disk, 0, SECTORS * 512);
    CHECK(run(SECTORS) == GPT_ERR_NONE, "empty disk");
    gpt_mbr(disk);
    CHECK(run(SECTORS) == GPT_ERR_DAMAGED, "protective MBR alone");
    reset();
    for (uint64_t n = 0; n < 40; n++) CHECK(run(n) != GPT_OK, "%u sectors", (unsigned)n);
    uint64_t n = SECTORS;
    CHECK(gpt_read(NULL, &n, n, &t) == GPT_ERR_INVALID && gpt_read(rd, &n, n, NULL) == GPT_ERR_INVALID, "NULL");
}

static void test_every_byte(void) {
    for (uint32_t i = 0; i < 92 + 128 * entries; i++) {
        uint8_t *main_table = i < 92 ? &disk[1][i] : &disk[2][0] + (i - 92);
        reset();
        *main_table ^= 0x10;
        CHECK(run(SECTORS) == GPT_OK && t.from_backup && t.count == 2, "byte %u: backup not used", i);
        break_backup();
        CHECK(run(SECTORS) == GPT_ERR_DAMAGED && t.count == 0, "byte %u: damaged table used", i);
    }
}

/* Change the main table, correct its checksums, and it must still be refused */
static void refuse_header(uint32_t at, uint64_t value, int wide, const char *what) {
    reset();
    if (wide) put64(disk[1] + at, value); else put32(disk[1] + at, (uint32_t)value);
    gpt_sum(disk, 1, 2, 128 * 128);
    CHECK(run(SECTORS) == GPT_OK && t.from_backup, "%s = %llx: backup not used", what, (unsigned long long)value);
    break_backup();
    CHECK(run(SECTORS) == GPT_ERR_DAMAGED, "%s = %llx accepted", what, (unsigned long long)value);
}

static void refuse_entry(uint32_t at, uint64_t value, const char *what) {
    reset();
    put64(disk[2] + 128 + at, value);
    gpt_sum(disk, 1, 2, 128 * 128);
    break_backup();
    CHECK(run(SECTORS) == GPT_ERR_DAMAGED, "entry %s = %llx accepted", what, (unsigned long long)value);
}

static void test_hostile(void) {
    static const uint32_t header[] = { 0, 91, 513, 4096, 0xFFFFFFFF }, count[] = { 0, 1025, 0x02000000, 0xFFFFFFFF },
                          size[] = { 0, 1, 64, 127, 129, 192, 384, 8192, 0x80000000, 0xFFFFFFFF };
    static const uint64_t array[] = { 0, 1, 3, 64, 100, SECTORS - 1, SECTORS, ~0ULL, ~0ULL - 31 },
                          first[] = { 0, 1, 33, ~0ULL }, last[] = { 0, 33, SECTORS, SECTORS + 1, ~0ULL };
    for (size_t i = 0; i < sizeof(header) / sizeof(*header); i++) refuse_header(12, header[i], 0, "header size");
    for (size_t i = 0; i < sizeof(count) / sizeof(*count); i++) refuse_header(80, count[i], 0, "entry count");
    for (size_t i = 0; i < sizeof(size) / sizeof(*size); i++) refuse_header(84, size[i], 0, "entry size");
    for (size_t i = 0; i < sizeof(array) / sizeof(*array); i++) refuse_header(72, array[i], 1, "entry array");
    for (size_t i = 0; i < sizeof(first) / sizeof(*first); i++) refuse_header(40, first[i], 1, "first usable");
    for (size_t i = 0; i < sizeof(last) / sizeof(*last); i++) refuse_header(48, last[i], 1, "last usable");
    refuse_header(24, 2, 1, "own sector");
    refuse_header(8, 0x00020000, 0, "revision");

    refuse_entry(32, 0, "first");
    refuse_entry(32, 33, "first");
    refuse_entry(32, 127, "first");         /* the EFI partition's last sector */
    refuse_entry(32, 5000, "first");
    refuse_entry(32, ~0ULL, "first");
    refuse_entry(40, 127, "last");          /* before its first */
    refuse_entry(40, SECTORS - 33, "last"); /* the backup table */
    refuse_entry(40, SECTORS, "last");
    refuse_entry(40, ~0ULL, "last");

    reset();
    memset(disk[2] + 128 + 16, 0x11, 16);
    gpt_sum(disk, 1, 2, 128 * 128);
    break_backup();
    CHECK(run(SECTORS) == GPT_ERR_DAMAGED, "two partitions with one GUID accepted");
    memset(disk[2] + 128 + 16, 0, 16);
    gpt_sum(disk, 1, 2, 128 * 128);
    CHECK(run(SECTORS) == GPT_ERR_DAMAGED, "a partition without a GUID accepted");

    /* 128 used entries are kept, 129 are refused */
    for (uint32_t n = 128; n <= 129; n++) {
        memset(disk, 0, SECTORS * 512);
        gpt_mbr(disk);
        for (uint32_t i = 0; i < n; i++) {
            uint8_t *e = gpt_entry(disk, 2, 128, i, SYS, 0x44, 200 + i, 200 + i);
            put32(e + 16, i);
        }
        gpt_header(disk, SECTORS, 1, 2, 256, 128);
        CHECK(run(SECTORS) == (n == 128 ? GPT_OK : GPT_ERR_DAMAGED), "%u partitions", n);
    }

    /* The backup's own fields are checked as well */
    reset();
    disk[1][0] ^= 1;
    put64(disk[SECTORS - 1] + 72, SECTORS - 32);    /* runs into its header */
    gpt_sum(disk, SECTORS - 1, SECTORS - 33, 128 * 128);
    CHECK(run(SECTORS) == GPT_ERR_DAMAGED, "backup array over its header");
    reset();
    disk[1][0] ^= 1;
    put64(disk[SECTORS - 1] + 40, 1);
    gpt_sum(disk, SECTORS - 1, SECTORS - 33, 128 * 128);
    CHECK(run(SECTORS) == GPT_ERR_DAMAGED, "backup usable area over the main header");
}

static void test_unreadable(void) {
    reset();
    mbr_bad = 1;
    CHECK(run(SECTORS) == GPT_ERR_IO, "sector 0");
    mbr_bad = 0;
    for (bad_sector = 1; bad_sector <= 33; bad_sector++)
        CHECK(run(SECTORS) == GPT_OK && t.from_backup, "sector %u", (unsigned)bad_sector);
    bad_sector = SECTORS - 1;
    CHECK(run(SECTORS) == GPT_OK && !t.from_backup, "unreadable backup is not needed");
    disk[1][0] ^= 1;
    CHECK(run(SECTORS) == GPT_ERR_DAMAGED && t.count == 0, "damaged and unreadable");
    bad_sector = 0;
}

static void test_random(void) {
    static const uint64_t edge[] = { 0, 1, 2, 33, 34, 63, 64, 127, 128, SECTORS - 34, SECTORS - 33, SECTORS - 1, SECTORS,
                                     0x7FFFFFFF, 0xFFFFFFFF, 1ULL << 63, ~0ULL, ~0ULL - 1 };
    static const uint8_t field[] = { 8, 12, 24, 40, 48, 72, 80, 84 };
    int accepted = 0;
    srand(1);
    for (int n = 0; n < 60000; n++) {
        reset();
        for (int k = rand() % 3 + 1; k > 0; k--) {
            uint64_t v = rand() % 2 ? edge[rand() % 18] : (uint64_t)(rand() % 5000);
            if (rand() % 2) {
                uint32_t f = field[rand() % 8];
                if (f == 24 || f == 40 || f == 48 || f == 72) put64(disk[1] + f, v); else put32(disk[1] + f, (uint32_t)v);
            } else {
                uint8_t *e = disk[2] + 128 * (rand() % 4);
                e[rand() % 32] ^= (uint8_t)(rand() % 4);
                put64(e + (rand() % 2 ? 32 : 40), v);
            }
        }
        uint32_t bytes = read32(disk[1] + 80) * read32(disk[1] + 84);
        uint32_t size = read32(disk[1] + 80);
        gpt_sum(disk, 1, 2, size <= 1024 && bytes <= 128 * 1024 ? bytes : 128 * entries);
        if (rand() % 2) break_backup();
        if (run(SECTORS) == GPT_OK) { accepted++; check_sane(); }
        else CHECK(t.count == 0, "a refused table left partitions behind");
    }
    CHECK(accepted > 100, "only %d random tables were accepted", accepted);
}

int main(void) {
    disk = malloc(SECTORS * 512);
    good = calloc(SECTORS, 512);
    if (!disk || !good) return 1;
    make_good(128);
    test_good();
    test_no_table();
    test_hostile();
    test_unreadable();
    make_good(8);
    test_every_byte();
    test_random();
    CHECK(outside == 0, "%llu reads outside the disk", (unsigned long long)outside);
    free(disk);
    free(good);
    printf("%d checks, %d failures\nRESULT: %s\n", checks, failures, failures ? "FAIL" : "PASS");
    return failures != 0;
}
