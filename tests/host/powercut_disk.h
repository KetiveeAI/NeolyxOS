/*
 * A simulated disk with a volatile write cache, for the power-cut tests
 * (install_powercut_test.c, fat_powercut_test.c). Include it once, after
 * fs/vfs.h and fs/fat.h; it provides the kernel services fat.c and vfs.c
 * call, so each test links those two files and nothing else of the kernel.
 *
 * Record the writes and flushes of an operation (recording), go back
 * (disk_revert), then cut() puts on the disk what a power cut after the
 * k-th of them can leave:
 *   ordered    exactly the writes up to the cut;
 *   reordered  every write before the last flush, and an arbitrary part of
 *              the ones after it (what a drive with a write cache may do).
 * boot() mounts the volume again; volume_sound() says whether every file
 * owns its clusters alone.
 *
 * With POWERCUT_NXFS defined the volume is NXFS (link nxfs.c and vfs.c). Its
 * unit is the 4 KB block: a block is written whole or not at all, as a drive
 * with 4 KB sectors does.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#ifndef POWERCUT_DISK_H
#define POWERCUT_DISK_H

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

static int checks = 0;
static int failures = 0;

#define CHECK(cond, ...) do { \
    checks++; \
    if (!(cond)) { \
        if (failures++ < 20) { printf("[POWERCUT] FAIL (line %d) ", __LINE__); printf(__VA_ARGS__); printf("\n"); } \
    } \
} while (0)

/* ============ Kernel services the file systems use ============ */

/* The VFS keeps looked-up nodes for the life of the kernel, so memory
 * comes from an arena that every simulated boot empties. */
#define ARENA_SIZE (256u * 1024 * 1024)
static uint8_t *arena;
static size_t arena_used;

void *kmalloc(size_t size) {
    size_t n = (size + 15) & ~(size_t)15;
    if (n > ARENA_SIZE - arena_used) { printf("[POWERCUT] arena full\nRESULT: FAIL\n"); exit(1); }
    void *p = arena + arena_used;
    arena_used += n;
    return p;
}
void *kzalloc(size_t size) { return memset(kmalloc(size), 0, size); }
void kfree(void *p) { (void)p; }
static int verbose = 0;
void serial_puts(const char *s) { if (verbose) fputs(s, stdout); }
void serial_putc(char c) { if (verbose) putchar(c); }
int sip_check_path(const char *path, int operation) { (void)path; (void)operation; return 0; }

/* ============ The disk ============ */

#ifdef POWERCUT_NXFS
#include "fs/nxfs.h"
#define UNIT NXFS_BLOCK_SIZE
#define SECTORS_MAX 1500u
#define CLUSTER_SIZES { 8 }          /* sectors; NXFS has one block size */
#else
#define UNIT 512
#define SECTORS_MAX (4u * 70000 + 2000)
#define CLUSTER_SIZES { 1, 4 }
#endif
static uint8_t (*disk)[UNIT];          /* what the driver reads: cache and media */
static uint8_t (*saved)[UNIT];         /* sectors as they were at disk_mark() */
static uint8_t *is_dirty;
static uint32_t dirty[SECTORS_MAX];
static uint32_t dirty_count;

typedef struct { uint32_t sector; uint8_t data[UNIT]; } wr_t;     /* sector 0xFFFFFFFF = flush */
#define FLUSH_MARK 0xFFFFFFFFu
#define LOG_MAX 20000
typedef struct { wr_t *w; uint32_t n; } wlog_t;
static wlog_t *recording;

static uint32_t disk_ops;              /* writes and flushes since the last reset */
static uint32_t fail_from, fail_count; /* these operations fail; 0 = none */
static int fail_lands;                 /* a failed write is on the disk all the same */

static void disk_put(uint32_t sector, const void *data) {
    if (!is_dirty[sector]) {
        is_dirty[sector] = 1;
        memcpy(saved[sector], disk[sector], UNIT);
        dirty[dirty_count++] = sector;
    }
    memcpy(disk[sector], data, UNIT);
}

/* The state disk_revert() goes back to is the one now on the disk */
static void disk_mark(void) {
    for (uint32_t i = 0; i < dirty_count; i++) is_dirty[dirty[i]] = 0;
    dirty_count = 0;
}

static void disk_revert(void) {
    for (uint32_t i = 0; i < dirty_count; i++) {
        memcpy(disk[dirty[i]], saved[dirty[i]], UNIT);
        is_dirty[dirty[i]] = 0;
    }
    dirty_count = 0;
}

static void record(uint32_t sector, const void *data) {
    if (!recording) return;
    if (recording->n >= LOG_MAX) { printf("[POWERCUT] write log full\nRESULT: FAIL\n"); exit(1); }
    wr_t *w = &recording->w[recording->n++];
    w->sector = sector;
    if (data) memcpy(w->data, data, UNIT);
}

static int op_fails(void) {
    disk_ops++;
    return fail_from && disk_ops >= fail_from && disk_ops - fail_from < fail_count;
}

int ahci_read(int port, uint64_t sector, uint32_t count, void *buffer) {
    (void)port;
    if (sector + count > SECTORS_MAX) return -1;
    memcpy(buffer, disk[sector], (size_t)count * UNIT);
    return 0;
}

int ahci_write(int port, uint64_t sector, uint32_t count, const void *buffer) {
    (void)port;
    if (sector + count > SECTORS_MAX) return -1;
    int failed = op_fails();
    if (failed && !fail_lands) return -1;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *d = (const uint8_t *)buffer + (size_t)i * UNIT;
        record((uint32_t)sector + i, d);
        disk_put((uint32_t)sector + i, d);
    }
    return failed ? -1 : 0;
}

int ahci_flush(int port) {
    (void)port;
    if (op_fails()) return -1;
    record(FLUSH_MARK, NULL);
    return 0;
}

/* ============ Volume ============ */

#ifdef POWERCUT_NXFS

static uint32_t spc;                   /* only named in messages */

static int nx_read(void *d, uint64_t b, void *buf) { (void)d; return ahci_read(0, b, 1, buf); }
static int power_off;                  /* unmounting must not write to the disk a cut left */
static int nx_write(void *d, uint64_t b, const void *buf) { (void)d; return power_off ? 0 : ahci_write(0, b, 1, buf); }
static int nx_flush(void *d) { (void)d; return power_off ? 0 : ahci_flush(0); }
static uint64_t nx_count(void *d) { (void)d; return SECTORS_MAX; }
static uint32_t nx_size(void *d) { (void)d; return UNIT; }
static nxfs_block_ops_t nx_ops = { nx_read, nx_write, nx_count, nx_size, nx_flush };
static int nx_dev;

static void nx_start(void) {
    static int first = 1;
    if (first) { vfs_init(); nxfs_init(); nxfs_set_block_ops(&nx_ops); first = 0; }
    else {
        power_off = 1;
        vfs_unmount("/");
        power_off = 0;
    }
    arena_used = 0;
}

static void make_volume(uint32_t sectors_per_cluster) {
    spc = sectors_per_cluster;
    nx_start();
    memset(disk, 0, (size_t)SECTORS_MAX * UNIT);
    if (nxfs_format(&nx_dev, SECTORS_MAX, "TEST", 0, NULL) != 0) { printf("[POWERCUT] format failed\nRESULT: FAIL\n"); exit(1); }
    dirty_count = 0;
    memset(is_dirty, 0, SECTORS_MAX);
}

static void boot(void) {
    nx_start();
    if (vfs_mount("/", &nx_dev, "nxfs", 0) != VFS_OK) { printf("[POWERCUT] mount failed\nRESULT: FAIL\n"); exit(1); }
}

/* ============ Is the volume sound? ============ */

static uint8_t used[SECTORS_MAX], used_inode[SECTORS_MAX];
static uint32_t lost;                  /* blocks marked used that no file has; allowed after a cut */

static int bit(uint64_t map, uint64_t n) { return disk[map + n / 8 / UNIT][n / 8 % UNIT] >> (n % 8) & 1; }

/* Every name leads to an inode of its own, every inode to blocks of its own,
 * and all of them are marked as used */
static int sound_inode(uint64_t n, int is_dir, int depth) {
    const nxfs_superblock_t *sb = (const nxfs_superblock_t *)disk[0];
    uint64_t per = UNIT / sizeof(nxfs_inode_t);
    if (depth > 12 || n == 0 || n >= sb->total_inodes || used_inode[n] || !bit(sb->inode_bitmap_block, n)) return 0;
    used_inode[n] = 1;
    const nxfs_inode_t *in = (const nxfs_inode_t *)disk[sb->inode_table_block + n / per] + n % per;
    if (!(in->flags & (is_dir ? NXFS_INODE_DIR : NXFS_INODE_FILE))) return 0;
    for (int i = 0; i < 12 && in->extents[i].block_count; i++) {
        for (uint32_t k = 0; k < in->extents[i].block_count; k++) {
            uint64_t b = in->extents[i].start_block + k;
            if (b >= SECTORS_MAX || used[b] || !bit(sb->block_bitmap_block, b)) return 0;
            used[b] = 1;
            for (uint32_t pos = 0; is_dir && pos < UNIT; ) {
                const nxfs_dirent_t *de = (const nxfs_dirent_t *)(disk[b] + pos);
                if (de->record_len < 12 || de->record_len > UNIT - pos) return 0;
                int dot = de->name[0] == '.' && (de->name_len == 1 || (de->name_len == 2 && de->name[1] == '.'));
                if (de->inode && !dot && !sound_inode(de->inode, de->file_type == 2, depth + 1)) return 0;
                pos += de->record_len;
            }
        }
    }
    return 1;
}

__attribute__((unused)) static int volume_sound(void) {
    const nxfs_superblock_t *sb = (const nxfs_superblock_t *)disk[0];
    uint64_t per = UNIT / sizeof(nxfs_inode_t);
    uint64_t tables = sb->inode_table_block + (sb->total_inodes + per - 1) / per;
    memset(used, 0, sizeof(used));
    memset(used, 1, tables);
    memset(used_inode, 0, sizeof(used_inode));
    if (!sound_inode(sb->root_inode, 1, 0)) return 0;
    lost = 0;
    for (uint32_t b = 0; b < SECTORS_MAX; b++) lost += !used[b] && bit(sb->block_bitmap_block, b);
    return 1;
}

#else

static struct { int port; uint64_t sector_count, block_count, partition_offset; } dev;
static uint32_t spc;                   /* sectors per cluster */
static uint32_t fat_size, data_start, clusters;
#define RESERVED 32

static void make_volume(uint32_t sectors_per_cluster) {
    spc = sectors_per_cluster;
    clusters = 66000;                  /* FAT32 needs at least 65525 */
    fat_size = ((clusters + 2) * 4 + 511) / 512;
    data_start = RESERVED + 2 * fat_size;
    uint32_t total = data_start + clusters * spc;
    memset(disk, 0, (size_t)SECTORS_MAX * 512);
    uint8_t *b = disk[0];
    fat32_bpb_t *bpb = (fat32_bpb_t *)b;
    bpb->bpb.bytes_per_sector = 512;
    bpb->bpb.sectors_per_cluster = (uint8_t)spc;
    bpb->bpb.reserved_sectors = RESERVED;
    bpb->bpb.num_fats = 2;
    bpb->bpb.total_sectors_32 = total;
    bpb->fat_size_32 = fat_size;
    bpb->root_cluster = 2;
    memcpy(b + 82, "FAT32   ", 8);
    b[510] = 0x55; b[511] = 0xAA;
    for (int c = 0; c < 2; c++) {
        uint32_t *f = (uint32_t *)disk[RESERVED + (uint32_t)c * fat_size];
        f[0] = 0x0FFFFFF8; f[1] = 0x0FFFFFFF; f[2] = 0x0FFFFFFF;
    }
    dirty_count = 0;
    memset(is_dirty, 0, SECTORS_MAX);
    dev.sector_count = total;
}

static void boot(void) {
    static int first = 1;
    if (first) { vfs_init(); fat_init(); first = 0; }
    else vfs_unmount("/");
    arena_used = 0;
    if (vfs_mount("/", &dev, "fat32", 0) != VFS_OK) { printf("[POWERCUT] mount failed\nRESULT: FAIL\n"); exit(1); }
}

/* ============ Is the volume sound? ============ */

static uint8_t used[70002];

static uint32_t fat_entry(uint32_t c) {
    return ((uint32_t *)disk[RESERVED + c * 4 / 512])[c % 128] & 0x0FFFFFFF;
}

/* Claim the chain at @c; returns its length or -1 (cross link, free or bad
 * cluster in it) */
static int claim(uint32_t c) {
    int n = 0;
    for (;;) {
        if (c < 2 || c >= clusters + 2 || used[c]) return -1;
        used[c] = 1;
        n++;
        uint32_t next = fat_entry(c);
        if (next >= FAT32_EOC) return n;
        c = next;
    }
}

static int sound_dir(uint32_t first, int depth) {
    if (depth > 12) return 0;
    for (uint32_t c = first; c < FAT32_EOC; c = fat_entry(c)) {
        fat_dirent_t *de = (fat_dirent_t *)disk[data_start + (c - 2) * spc];
        for (uint32_t i = 0; i < spc * 16; i++) {
            uint8_t f = (uint8_t)de[i].name[0];
            if (f == 0) continue;
            if (f == 0xE5 || de[i].attr == FAT_ATTR_LFN || f == '.') continue;
            uint32_t cl = ((uint32_t)de[i].first_cluster_hi << 16) | de[i].first_cluster_lo;
            if (cl == 0) {
                if (de[i].file_size != 0 || (de[i].attr & FAT_ATTR_DIRECTORY)) return 0;
                continue;
            }
            int n = claim(cl);
            if (n < 0) return 0;
            if (de[i].attr & FAT_ATTR_DIRECTORY) {
                if (!sound_dir(cl, depth + 1)) return 0;
            } else if (de[i].file_size > (uint32_t)n * spc * 512) {
                return 0;
            }
        }
    }
    return 1;
}

__attribute__((unused)) static int volume_sound(void) {
    memset(used, 0, sizeof(used));
    return claim(2) > 0 && sound_dir(2, 0);
}

#endif /* POWERCUT_NXFS */

/* ============ Files through the VFS ============ */

static long read_all(const char *path, uint8_t *buf, uint32_t cap) {
    vfs_file_t *f = vfs_open(path, VFS_O_RDONLY);
    if (!f) return -1;
    long got = 0;
    int64_t r;
    while ((uint32_t)got < cap && (r = vfs_read(f, buf + got, cap - (uint32_t)got)) > 0) got += (long)r;
    uint8_t extra;
    if ((uint32_t)got == cap && vfs_read(f, &extra, 1) > 0) got = -1;
    vfs_close(f);
    return got;
}

__attribute__((unused)) static int write_all(const char *path, const void *data, uint32_t size, uint32_t mode) {
    vfs_file_t *f = vfs_open(path, VFS_O_WRONLY | VFS_O_CREATE | mode);
    if (!f) return -1;
    int ok = size == 0 || vfs_write(f, data, size) == (int64_t)size;
    vfs_close(f);
    return ok ? 0 : -1;
}

__attribute__((unused)) static int is_text(const char *path, const char *text) {
    uint8_t b[256];
    long n = read_all(path, b, sizeof(b));
    return n == (long)strlen(text) && memcmp(b, text, (size_t)n) == 0;
}

/* ============ Cutting the power ============ */

static uint32_t rng = 12345;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

/* Put on the disk what is there when the power goes after the first @k
 * operations of @log. @mode 0: exactly those. 1: of the writes after the
 * last flush, only the last. 2: all but the first. 3 and up: a random part. */
static void cut(const wlog_t *log, uint32_t k, int mode) {
    uint32_t safe = 0;
    for (uint32_t i = 0; i < k; i++) if (log->w[i].sector == FLUSH_MARK) safe = i + 1;
    for (uint32_t i = 0; i < k; i++) {
        if (log->w[i].sector == FLUSH_MARK) continue;
        int keep = i < safe || mode == 0 || (mode == 1 && i == k - 1) || (mode == 2 && i != safe) ||
                   (mode > 2 && (rnd() & 1));
        if (keep) disk_put(log->w[i].sector, log->w[i].data);
    }
}

#endif /* POWERCUT_DISK_H */
