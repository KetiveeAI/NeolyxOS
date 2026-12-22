/*
 * Host test for the FAT cluster allocator: the real driver
 * (kernel/src/fs/fat.c) on a simulated disk that counts every sector read
 * and can fail chosen sectors.
 *
 * Build and run (from the repository root):
 *   gcc -std=c11 -O1 -Wall -Wextra -Wno-unused-parameter -idirafter kernel/include \
 *       tests/host/fat_alloc_test.c kernel/src/fs/fat.c -o /tmp/fat_alloc_test
 *   /tmp/fat_alloc_test
 *
 * Checks: each FAT sector is read once per search, the search starts at the
 * first cluster that may be free, a full disk and a failed read are
 * different errors, no used cluster is taken, and freed ones, also below the
 * last allocation, are used again.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "fs/vfs.h"
#include "fs/fat.h"

static int checks = 0;
static int failures = 0;

#define CHECK(cond, ...) do { \
    checks++; \
    if (!(cond)) { failures++; printf("[FATALLOC] FAIL (line %d) ", __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

/* ============ Kernel services the driver uses ============ */

void *kmalloc(size_t size) { return malloc(size); }
void *kzalloc(size_t size) { return calloc(1, size); }
void kfree(void *p) { free(p); }
void serial_puts(const char *s) { (void)s; }
void serial_putc(char c) { (void)c; }
void vfs_register_fs(vfs_fs_type_t *fs_type) { (void)fs_type; }

/* ============ Disk: FAT32, 512-byte clusters, two FATs ============ */

#define CLUSTERS   66000u               /* FAT32 needs at least 65525 */
#define RESERVED   32u
#define FAT_SIZE   (((CLUSTERS + 2) * 4 + 511) / 512)
#define DATA_START (RESERVED + 2 * FAT_SIZE)
#define SECTORS    (DATA_START + CLUSTERS)
#define LAST       (CLUSTERS + 1)       /* highest cluster number */
#define EOC        0x0FFFFFFFu
#define NONE       0xFFFFFFFFu

static uint32_t disk[SECTORS][128];
static uint32_t fat_reads;              /* reads of the first FAT */
static uint32_t bad_read = NONE, bad_write = NONE;

int ahci_read(int port, uint64_t sector, uint32_t count, void *buffer) {
    (void)port;
    if (count != 1 || sector >= SECTORS || sector == bad_read) return -1;
    if (sector >= RESERVED && sector < RESERVED + FAT_SIZE) fat_reads++;
    memcpy(buffer, disk[sector], 512);
    return 0;
}
int ahci_write(int port, uint64_t sector, uint32_t count, const void *buffer) {
    (void)port;
    if (count != 1 || sector >= SECTORS || sector == bad_write) return -1;
    memcpy(disk[sector], buffer, 512);
    return 0;
}
int ahci_flush(int port) { (void)port; return 0; }

static struct { int port; uint64_t sector_count, block_count, partition_offset; } dev;
static vfs_mount_t mnt;
static fat_mount_t *fat;

static uint32_t entry(int copy, uint32_t c) { return disk[RESERVED + (uint32_t)copy * FAT_SIZE + c / 128][c % 128]; }
static void put(uint32_t c, uint32_t v) {
    disk[RESERVED + c / 128][c % 128] = v;
    disk[RESERVED + FAT_SIZE + c / 128][c % 128] = v;
}

/* A mounted volume whose clusters 3 to @used_to are in use */
static void volume(uint32_t used_to) {
    if (fat) fat_unmount(&mnt);
    bad_read = bad_write = NONE;
    memset(disk, 0, sizeof(disk));
    uint8_t *b = (uint8_t *)disk[0];
    fat32_bpb_t *bpb = (fat32_bpb_t *)b;
    bpb->bpb.bytes_per_sector = 512;
    bpb->bpb.sectors_per_cluster = 1;
    bpb->bpb.reserved_sectors = RESERVED;
    bpb->bpb.num_fats = 2;
    bpb->bpb.total_sectors_32 = SECTORS;
    bpb->fat_size_32 = FAT_SIZE;
    bpb->root_cluster = 2;
    memcpy(b + 82, "FAT32   ", 8);
    b[510] = 0x55; b[511] = 0xAA;
    put(0, 0x0FFFFFF8);
    for (uint32_t c = 1; c <= used_to; c++) put(c, EOC);
    memset(&mnt, 0, sizeof(mnt));
    mnt.device = &dev;
    if (fat_mount(&mnt) != VFS_OK) { printf("[FATALLOC] mount failed\nRESULT: FAIL\n"); exit(1); }
    fat = (fat_mount_t *)mnt.private_data;
    fat_reads = 0;
}

static vfs_node_t *new_file(const char *name) {
    int rc = mnt.root->ops->create(mnt.root, name, VFS_FILE, 0);
    vfs_node_t *n = rc == VFS_OK ? mnt.root->ops->finddir(mnt.root, name) : NULL;
    if (!n) { printf("[FATALLOC] cannot create %s (%d)\nRESULT: FAIL\n", name, rc); exit(1); }
    return n;
}

/* ============ Tests ============ */

static void test_hint(void) {
    const uint32_t used = 50000;
    volume(used);
    uint32_t c = fat_alloc_cluster(fat);
    CHECK(c == used + 1, "first free cluster is %u, got %u", used + 1, c);
    CHECK(entry(0, c) == EOC && entry(1, c) == EOC, "allocated cluster not marked in both FATs");
    /* the search, then one read by the update of the entry */
    CHECK(fat_reads == used / 128 + 1 + 1, "first search read %u FAT sectors", fat_reads);

    fat_reads = 0;
    int in_order = 1;
    for (uint32_t i = 0; i < 600; i++) if (fat_alloc_cluster(fat) != used + 2 + i) in_order = 0;
    CHECK(in_order, "the search does not go on from the last allocation");
    CHECK(fat_reads <= 2 * 600 + 5, "600 allocations read %u FAT sectors", fat_reads);

    /* The top 4 bits are reserved: an entry with only those set is free */
    volume(10);
    put(11, 0xF0000000);
    c = fat_alloc_cluster(fat);
    CHECK(c == 11 && entry(0, 11) == 0xFFFFFFFF, "reserved bits: cluster %u, entry %08x", c, entry(0, 11));
}

static void test_full_reuse(void) {
    volume(LAST - 1);
    CHECK(fat_alloc_cluster(fat) == LAST, "the last cluster is not used");
    fat_reads = 0;
    CHECK(fat_alloc_cluster(fat) == 0, "allocated a cluster on a full disk");
    CHECK(fat_reads == 0, "a disk known to be full was searched again (%u reads)", fat_reads);

    volume(LAST);
    CHECK(fat_alloc_cluster(fat) == 0, "allocated a cluster on a full disk");
    CHECK(fat_reads <= FAT_SIZE, "full disk: %u sectors read, the FAT has %u", fat_reads, FAT_SIZE);

    /* Freed clusters below the hint are used again, each once */
    put(900, 901); put(901, 40000); put(40000, EOC);
    CHECK(fat_free_chain(fat, 900) == 0, "free chain failed");
    fat_reads = 0;
    uint32_t a = fat_alloc_cluster(fat), b = fat_alloc_cluster(fat), c = fat_alloc_cluster(fat);
    CHECK(a == 900 && b == 901 && c == 40000, "freed clusters came back as %u %u %u", a, b, c);
    CHECK(fat_reads <= FAT_SIZE, "a fragmented disk: %u sectors read for 3 clusters", fat_reads);
    CHECK(fat_alloc_cluster(fat) == 0, "more clusters came back than were freed");
}

static void test_errors(void) {
    /* A FAT sector that cannot be read is an error, not used and not free */
    volume(1000);
    bad_read = RESERVED + 3;
    vfs_node_t *f = new_file("a.bin");
    int64_t rc = f->ops->write(f, "x", 0, 1);
    CHECK(rc == VFS_ERR_IO, "write with an unreadable FAT returned %lld", (long long)rc);
    CHECK(fat_alloc_cluster(fat) == 0, "allocated past an unreadable FAT sector");
    CHECK(mnt.root->ops->create(mnt.root, "dir", VFS_DIRECTORY, 0) == VFS_ERR_IO, "mkdir hides the read error");
    bad_read = NONE;
    CHECK(fat_alloc_cluster(fat) == 1001, "no recovery once the sector reads again");

    /* An entry that cannot be written: error, and the hint stays */
    volume(1000);
    bad_write = RESERVED + 1001 / 128;
    f = new_file("b.bin");
    rc = f->ops->write(f, "x", 0, 1);
    CHECK(rc == VFS_ERR_IO, "write with an unwritable FAT returned %lld", (long long)rc);
    bad_write = NONE;
    CHECK(fat_alloc_cluster(fat) == 1001, "a failed allocation used up its cluster");

    /* A full disk is VFS_ERR_NO_SPACE */
    volume(LAST);
    f = new_file("c.bin");
    rc = f->ops->write(f, "x", 0, 1);
    CHECK(rc == VFS_ERR_NO_SPACE, "write on a full disk returned %lld", (long long)rc);
    CHECK(mnt.root->ops->create(mnt.root, "dir", VFS_DIRECTORY, 0) == VFS_ERR_NO_SPACE, "mkdir on a full disk");

    /* A boot sector that claims more clusters than the FAT has entries for */
    volume(LAST);
    fat->total_clusters = CLUSTERS + 100000;
    uint32_t c = fat_alloc_cluster(fat);
    CHECK(c == 0 || c < FAT_SIZE * 128, "allocated cluster %u, outside the FAT", c);
    fat->bytes_per_sector = 4096;
    CHECK(fat_alloc_cluster(fat) == 0, "allocated with an unsupported sector size");
}

/* 300 KB through the driver's write and read, around used clusters */
static void test_big_file(void) {
    enum { SIZE = 300 * 1024 };
    static uint8_t data[SIZE], back[SIZE];
    for (uint32_t i = 0; i < SIZE; i++) data[i] = (uint8_t)(i ^ (i >> 8) * 31u ^ (i >> 16) * 7u);
    volume(45000);
    for (uint32_t c = 45001; c < 46000; c += 3) put(c, EOC);
    static uint32_t before[CLUSTERS + 2];
    for (uint32_t c = 0; c <= LAST; c++) before[c] = entry(0, c);

    vfs_node_t *f = new_file("big.bin");
    fat_reads = 0;
    CHECK(f->ops->write(f, data, 0, SIZE) == SIZE, "300 KB write is short");
    /* Per cluster: chain step, mark, link; the old search needed 45000 */
    CHECK(fat_reads < 45000 / 128 + 5 * 600, "300 KB write read %u FAT sectors", fat_reads);
    CHECK(f->ops->read(f, back, 0, SIZE) == SIZE && memcmp(data, back, SIZE) == 0, "300 KB read back differs");

    uint32_t taken = 0, clobbered = 0;
    for (uint32_t c = 0; c <= LAST; c++) {
        if (entry(0, c) != entry(1, c)) clobbered++;
        if (before[c] == entry(0, c)) continue;
        if (before[c] == 0) taken++; else clobbered++;
    }
    CHECK(taken == 600 && clobbered == 0, "%u clusters taken, %u used ones changed", taken, clobbered);
}

int main(void) {
    test_hint();
    test_full_reuse();
    test_errors();
    test_big_file();
    printf("[FATALLOC] %d checks, %d failed\n", checks, failures);
    printf("RESULT: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
