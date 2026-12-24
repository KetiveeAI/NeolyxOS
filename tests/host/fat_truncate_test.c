/*
 * Host unit test: ftruncate, statfs and open-file refresh on FAT32
 * (kernel/src/fs/fat.c through kernel/src/fs/vfs.c) on a RAM disk.
 *
 * Checks:
 *   - growing an empty file and a written one gives zeros; shrinking keeps
 *     the start; bytes that were cut off never come back;
 *   - free space (statfs) follows every change exactly and equals what a
 *     fresh mount counts from the FAT;
 *   - two open files on one path agree after writes and truncates;
 *   - no space, too large and disk errors are refused and leave the file
 *     and the free space as they were;
 *   - a long random run against a plain memory model.
 * With a path as argument the volume is written there (before the disk
 * error test), so
 * "fsck.fat -n FILE" can check it.
 *
 * Build and run from the repository root:
 *   gcc -std=gnu11 -O1 -Wall -Wextra -Wno-unused-parameter -idirafter kernel/include \
 *       -o /tmp/fat_truncate_test tests/host/fat_truncate_test.c \
 *       kernel/src/fs/fat.c kernel/src/fs/vfs.c
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs/vfs.h"
#include "fs/fat.h"

extern int fat_format(void *device, uint64_t total_sectors, const char *volume_label);

static int g_checks, g_failed;
#define CHECK(cond) do {                                                      \
    g_checks++;                                                               \
    if (!(cond)) { g_failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

/* ---- the kernel around the filesystem ---- */

#define DISK_SECTORS (600ull * 2048)            /* 600 MB, only touched pages use memory */
static uint8_t *g_disk;
static long g_writes_left = -1;                 /* disk writes until one fails; -1 = never */

int ahci_read(int port, uint64_t sector, uint32_t count, void *buffer) {
    (void)port;
    if (sector + count > DISK_SECTORS) return -1;
    memcpy(buffer, g_disk + sector * 512, count * 512ull);
    return 0;
}
int ahci_write(int port, uint64_t sector, uint32_t count, const void *buffer) {
    (void)port;
    if (sector + count > DISK_SECTORS) return -1;
    if (g_writes_left == 0) return -1;
    if (g_writes_left > 0) g_writes_left--;
    memcpy(g_disk + sector * 512, buffer, count * 512ull);
    return 0;
}
int ahci_flush(int port) { (void)port; return 0; }
void serial_puts(const char *s) { if (getenv("NX_SERIAL")) fputs(s, stdout); }
void serial_putc(char c) { if (getenv("NX_SERIAL")) putchar(c); }
void *kmalloc(size_t n) { return malloc(n); }
void *kzalloc(size_t n) { return calloc(1, n); }
void kfree(void *p) { free(p); }
int sip_check_path(const char *path, int operation) { (void)path; (void)operation; return 0; }  /* allow */

/* must match fat.c's fat_ahci_dev_t */
static struct { int port; uint64_t sector_count, block_count, partition_offset; } g_dev;

static uint64_t free_blocks(void) {
    vfs_statfs_t s;
    memset(&s, 0, sizeof(s));
    if (vfs_statfs("/", &s) != VFS_OK) return ~0ull;
    return s.free_blocks;
}

/* Free clusters as a mount that knows nothing yet counts them */
static uint64_t recount(void) {
    vfs_node_t *root = vfs_resolve("/");
    fat_mount_t *fat = root ? (fat_mount_t *)root->mount->private_data : NULL;
    vfs_node_put(root);     /* the mount root: kept, but give back what was resolved */
    if (!fat) return ~0ull;
    fat->free_known = 0;
    return free_blocks();
}

static int file_is(vfs_file_t *f, const uint8_t *want, uint64_t size) {
    if (f->node->size != size) return 0;
    uint8_t *buf = malloc(size + 16);
    if (vfs_seek(f, 0, VFS_SEEK_SET) != 0) { free(buf); return 0; }
    int64_t got = 0;
    while (got < (int64_t)size + 16) {
        int64_t r = vfs_read(f, buf + got, size + 16 - (uint64_t)got);
        if (r <= 0) break;
        got += r;
    }
    int ok = got == (int64_t)size && memcmp(buf, want, size) == 0;
    free(buf);
    return ok;
}

static void test_basic(uint32_t bs) {
    printf("grow, shrink, grow\n");
    uint64_t free0 = free_blocks();
    CHECK(free0 != ~0ull && free0 > 1000 && free0 == recount());
    vfs_file_t *f = vfs_open("/a.bin", VFS_O_RDWR | VFS_O_CREATE);
    CHECK(f != NULL);
    if (!f) return;
    static uint8_t model[400000];
    CHECK(vfs_truncate(f, 5000) == VFS_OK && file_is(f, model, 5000));
    CHECK(free_blocks() == free0 - (5000 + bs - 1) / bs);
    memset(model, 'A', 20000);
    vfs_seek(f, 0, VFS_SEEK_SET);
    CHECK(vfs_write(f, model, 20000) == 20000);
    CHECK(vfs_truncate(f, 1000) == VFS_OK);
    memset(model + 1000, 0, sizeof(model) - 1000);
    CHECK(file_is(f, model, 1000));
    CHECK(free_blocks() == free0 - (1000 + bs - 1) / bs);
    CHECK(vfs_truncate(f, 300000) == VFS_OK && file_is(f, model, 300000));
    CHECK(vfs_truncate(f, 2ull * bs) == VFS_OK && file_is(f, model, 2ull * bs));
    CHECK(free_blocks() == free0 - 2);
    CHECK(vfs_truncate(f, 2ull * bs) == VFS_OK && free_blocks() == free0 - 2);

    vfs_file_t *g = vfs_open("/a.bin", VFS_O_RDWR);
    CHECK(g && g->node->size == 2ull * bs);
    CHECK(vfs_truncate(f, 0) == VFS_OK && g->node->size == 0 && free_blocks() == free0);
    CHECK(vfs_write(g, "second", 6) == 6 && f->node->size == 6 && file_is(f, (const uint8_t *)"second", 6));
    CHECK(recount() == free0 - 1);
    vfs_close(g);

    CHECK(vfs_truncate(f, 0x100000000ull) == VFS_ERR_FBIG && f->node->size == 6);
    CHECK(vfs_truncate(f, ~0ull) == VFS_ERR_FBIG && f->node->size == 6);
    uint64_t left = free_blocks();
    CHECK(vfs_truncate(f, (left + 2) * bs) == VFS_ERR_NO_SPACE && free_blocks() == left);
    CHECK(file_is(f, (const uint8_t *)"second", 6));
    vfs_close(f);

    f = vfs_open("/a.bin", VFS_O_RDONLY);
    CHECK(f && vfs_truncate(f, 0) != VFS_OK && f->node->size == 6);
    vfs_close(f);
    CHECK(vfs_truncate(NULL, 0) != VFS_OK && vfs_statfs(NULL, NULL) != VFS_OK);
    CHECK(vfs_unlink("/a.bin") == VFS_OK && free_blocks() == free0 && recount() == free0);
}

/* The n-th disk write fails, for every n until one run needs fewer: the
 * grown file must be the old one or the new one, and the chain usable. */
static void test_disk_errors(uint32_t bs) {
    printf("disk errors while growing\n");
    static uint8_t model[200000];
    memset(model, 0, sizeof(model));
    memset(model, 'B', 700);
    int finished = 0;
    for (long n = 0; n < 400 && !finished; n++) {
        vfs_file_t *f = vfs_open("/e.bin", VFS_O_RDWR | VFS_O_CREATE | VFS_O_TRUNC);
        CHECK(f && vfs_write(f, model, 700) == 700);
        if (!f) return;
        g_writes_left = n;
        int rc = vfs_truncate(f, 12ull * bs);
        g_writes_left = -1;
        if (rc == VFS_OK) { finished = 1; CHECK(file_is(f, model, 12ull * bs)); }
        else if (!file_is(f, model, 700)) { printf("  (write %ld failed)\n", n); CHECK(0 && "file changed after a failed grow"); }
        /* and it still works afterwards */
        CHECK(vfs_truncate(f, 3ull * bs) == VFS_OK && file_is(f, model, 3ull * bs));
        vfs_close(f);
        CHECK(vfs_unlink("/e.bin") == VFS_OK);
    }
    CHECK(finished);
    CHECK(free_blocks() == recount());
}

static void test_random(uint32_t bs) {
    printf("random run against a model\n");
    enum { MAX = 260000 };
    static uint8_t model[MAX], data[9000];
    memset(model, 0, sizeof(model));
    uint64_t size = 0, free0 = recount();
    srand(12345);
    vfs_file_t *f[2] = { vfs_open("/r.bin", VFS_O_RDWR | VFS_O_CREATE), vfs_open("/r.bin", VFS_O_RDWR) };
    CHECK(f[0] && f[1]);
    if (!f[0] || !f[1]) return;
    int bad = 0;
    for (int i = 0; i < 3000 && !bad; i++) {
        vfs_file_t *h = f[rand() & 1];
        if (rand() % 2) {
            uint64_t to = (uint64_t)rand() % MAX;
            if (rand() % 4 == 0) to = to / bs * bs;
            if (vfs_truncate(h, to) != VFS_OK) bad = 1;
            if (to < size) memset(model + to, 0, size - to);
            size = to;
        } else {
            uint64_t at = size ? (uint64_t)rand() % (size + 1) : 0;
            uint64_t n = 1 + (uint64_t)rand() % sizeof(data);
            if (at + n > MAX) n = MAX - at;
            for (uint64_t k = 0; k < n; k++) data[k] = (uint8_t)(1 + rand() % 255);
            vfs_seek(h, (int64_t)at, VFS_SEEK_SET);
            if (n && vfs_write(h, data, n) != (int64_t)n) bad = 2;
            memcpy(model + at, data, n);
            if (at + n > size) size = at + n;
        }
        if (f[0]->node->size != size || f[1]->node->size != size) bad = 3;
        if (free_blocks() != free0 - (size + bs - 1) / bs) bad = 4;
        if (i % 20 == 0 && !(file_is(f[0], model, size) && file_is(f[1], model, size))) bad = 5;
        if (bad) printf("  (step %d, reason %d)\n", i, bad);
    }
    CHECK(!bad);
    CHECK(file_is(f[0], model, size) && recount() == free0 - (size + bs - 1) / bs);
    vfs_close(f[0]);
    vfs_close(f[1]);
}

int main(int argc, char **argv) {
    g_disk = calloc(DISK_SECTORS, 512);
    if (!g_disk) { printf("no memory\nRESULT: FAIL\n"); return 1; }
    g_dev.port = 0;
    g_dev.sector_count = DISK_SECTORS;
    g_dev.block_count = DISK_SECTORS / 8;
    vfs_init();
    fat_init();
    if (fat_format(&g_dev, DISK_SECTORS, "NXTEST") != 0 || vfs_mount("/", &g_dev, "fat32", 0) != VFS_OK) {
        printf("cannot format or mount the test volume\nRESULT: FAIL\n");
        return 1;
    }
    vfs_statfs_t s;
    memset(&s, 0, sizeof(s));
    CHECK(vfs_statfs("/", &s) == VFS_OK);
    CHECK(strcmp(s.fs_type, "fat32") == 0 && strcmp(s.mount_path, "/") == 0 && !s.read_only);
    CHECK(s.block_size >= 512 && s.total_blocks * s.block_size <= DISK_SECTORS * 512);
    test_basic(s.block_size);
    test_random(s.block_size);

    if (argc > 1) {
        FILE *o = fopen(argv[1], "wb");
        int ok = o && fwrite(g_disk, 512, DISK_SECTORS, o) == DISK_SECTORS;
        if (o && fclose(o) != 0) ok = 0;
        CHECK(ok);
    }
    /* Last: a disk that refuses every write leaks clusters, which fsck reports */
    test_disk_errors(s.block_size);
    printf("%d checks, %d failed\nRESULT: %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
