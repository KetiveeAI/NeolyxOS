/*
 * Host unit test: VFS node lifetime on FAT32 (kernel/src/fs/vfs.c and
 * kernel/src/fs/fat.c) on a RAM disk.
 *
 * FAT makes a new node for every path component it looks up. Before
 * ops #706 none of them were freed, so every open, stat, listing, create,
 * delete and rename lost 352 bytes of kernel heap per component (about
 * 900 KB per fdtest run in QEMU).
 *
 * Checks, each against a count of live kmalloc/kzalloc blocks taken while
 * nothing is open (the count must come back to that baseline exactly):
 *   - open and close, deep paths, many times; reads through the handle
 *     still work while it is open; two handles on one file;
 *   - stat (the copy has no pointers into a freed node), readdir, statfs,
 *     create of files and directories, makedirs, unlink, rename;
 *   - every refusal: not found, not a directory, existing name, open file
 *     busy for delete and rename, directory opened for writing, O_EXCL;
 *   - vfs_resolve + vfs_node_put, including the mount root (not freed);
 *   - a close frees the node only when it was the last holder.
 * Built with AddressSanitizer, so a node used after it is freed fails the
 * run.
 *
 * Build and run from the repository root:
 *   gcc -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined \
 *       -idirafter kernel/include -o /tmp/vfs_node_test tests/host/vfs_node_test.c \
 *       kernel/src/fs/fat.c kernel/src/fs/vfs.c
 *
 * Copyright (c) 2025-2026 KetiveeAI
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

#define DISK_SECTORS (600ull * 2048)            /* 600 MB (FAT32), only touched pages use memory */
static uint8_t *g_disk;

int ahci_read(int port, uint64_t sector, uint32_t count, void *buffer) {
    (void)port;
    if (sector + count > DISK_SECTORS) return -1;
    memcpy(buffer, g_disk + sector * 512, count * 512ull);
    return 0;
}
int ahci_write(int port, uint64_t sector, uint32_t count, const void *buffer) {
    (void)port;
    if (sector + count > DISK_SECTORS) return -1;
    memcpy(g_disk + sector * 512, buffer, count * 512ull);
    return 0;
}
int ahci_flush(int port) { (void)port; return 0; }
void serial_puts(const char *s) { if (getenv("NX_SERIAL")) fputs(s, stdout); }
void serial_putc(char c) { if (getenv("NX_SERIAL")) putchar(c); }

/* Live kernel heap blocks: the leak counter */
static long g_live;
void *kmalloc(size_t n) { void *p = malloc(n); if (p) g_live++; return p; }
void *kzalloc(size_t n) { void *p = calloc(1, n); if (p) g_live++; return p; }
void kfree(void *p) { if (p) { g_live--; free(p); } }
int sip_check_path(const char *path, int operation) { (void)path; (void)operation; return 0; }  /* allow */

/* must match fat.c's fat_ahci_dev_t */
static struct { int port; uint64_t sector_count, block_count, partition_offset; } g_dev;

static int write_file(const char *path, const char *text) {
    vfs_file_t *f = vfs_open(path, VFS_O_WRONLY | VFS_O_CREATE | VFS_O_TRUNC);
    if (!f) return 0;
    int64_t n = (int64_t)strlen(text);
    int ok = vfs_write(f, text, (uint64_t)n) == n;
    vfs_close(f);
    return ok;
}

static int read_is(const char *path, const char *want) {
    vfs_file_t *f = vfs_open(path, VFS_O_RDONLY);
    if (!f) return 0;
    char buf[256] = {0};
    int64_t n = vfs_read(f, buf, sizeof(buf) - 1);
    vfs_close(f);
    return n == (int64_t)strlen(want) && memcmp(buf, want, (size_t)n) == 0;
}

static void test_setup_tree(void) {
    printf("tree\n");
    CHECK(vfs_makedirs("/a/b/c/d", 0755) == VFS_OK);
    CHECK(write_file("/a/b/c/d/deep.txt", "deep file"));
    CHECK(write_file("/top.txt", "top file"));
}

static void test_open_close(long base) {
    printf("open and close\n");
    for (int i = 0; i < 200; i++) {
        vfs_file_t *f = vfs_open("/a/b/c/d/deep.txt", VFS_O_RDONLY);
        CHECK(f != NULL);
        if (!f) return;
        CHECK(f->node->parent == NULL);         /* the walk's directories are gone */
        char buf[16] = {0};
        CHECK(vfs_read(f, buf, 4) == 4 && memcmp(buf, "deep", 4) == 0);
        CHECK(vfs_close(f) == VFS_OK);
    }
    CHECK(g_live == base);

    /* Two handles on one file: each has its own node; closing one keeps
     * the other working */
    vfs_file_t *a = vfs_open("/top.txt", VFS_O_RDONLY);
    vfs_file_t *b = vfs_open("/top.txt", VFS_O_RDONLY);
    CHECK(a && b && a->node != b->node);
    if (a && b) {
        CHECK(vfs_close(a) == VFS_OK);
        char buf[16] = {0};
        CHECK(vfs_read(b, buf, 3) == 3 && memcmp(buf, "top", 3) == 0);
        CHECK(vfs_close(b) == VFS_OK);
    }
    CHECK(g_live == base);
}

static void test_queries(long base) {
    printf("stat, readdir, statfs, resolve\n");
    for (int i = 0; i < 100; i++) {
        vfs_node_t st;
        memset(&st, 0xAA, sizeof(st));
        CHECK(vfs_stat("/a/b/c/d/deep.txt", &st) == VFS_OK);
        CHECK(st.type == VFS_FILE && st.size == 9);
        CHECK(st.private_data == NULL && st.parent == NULL && st.ref_count == 0 && st.flags == 0);
        CHECK(vfs_stat("/a/b/c", &st) == VFS_OK && st.type == VFS_DIRECTORY);

        vfs_dirent_t ents[16];
        uint32_t n = 0;
        CHECK(vfs_readdir("/a/b/c/d", ents, 16, &n) == VFS_OK && n >= 1);
        CHECK(vfs_readdir("/top.txt", ents, 16, &n) == VFS_ERR_NOT_DIR);

        vfs_statfs_t s;
        CHECK(vfs_statfs("/a/b", &s) == VFS_OK);

        vfs_node_t *r = vfs_resolve("/a/b/c/d/deep.txt");
        CHECK(r != NULL && (r->flags & VFS_NODE_TRANSIENT) && r->parent == NULL);
        vfs_node_put(r);
        vfs_node_t *root = vfs_resolve("/");
        CHECK(root != NULL && root == root->mount->root);
        vfs_node_put(root);                     /* the mount root stays */
        CHECK(vfs_resolve("/") == root);
        vfs_node_put(NULL);
    }
    CHECK(g_live == base);
}

static void test_changes(long base) {
    printf("create, unlink, rename\n");
    for (int i = 0; i < 50; i++) {
        CHECK(vfs_create("/a/b/new.txt", VFS_FILE, 0644) == VFS_OK);
        CHECK(vfs_create("/a/b/new.txt", VFS_FILE, 0644) == VFS_ERR_EXIST);
        CHECK(vfs_create("/a/b/dir", VFS_DIRECTORY, 0755) == VFS_OK);
        CHECK(vfs_rename("/a/b/new.txt", "/a/b/c/moved.txt") == VFS_OK);
        CHECK(vfs_rename("/a/b/c/moved.txt", "/a/b/c/d/moved.txt") == VFS_OK);
        CHECK(vfs_unlink("/a/b/c/d/moved.txt") == VFS_OK);
        CHECK(vfs_unlink("/a/b/dir") == VFS_OK);
    }
    CHECK(read_is("/a/b/c/d/deep.txt", "deep file"));
    CHECK(g_live == base);
}

static void test_refusals(long base) {
    printf("refusals\n");
    for (int i = 0; i < 50; i++) {
        vfs_node_t st;
        CHECK(vfs_stat("/a/b/missing", &st) == VFS_ERR_NOT_FOUND);
        CHECK(vfs_stat("/top.txt/below", &st) == VFS_ERR_NOT_FOUND);   /* walk through a file */
        CHECK(vfs_open("/a/b/c/missing.txt", VFS_O_RDONLY) == NULL);
        CHECK(vfs_open("/a/b/c", VFS_O_WRONLY) == NULL);              /* directory for writing */
        CHECK(vfs_open("/top.txt", VFS_O_RDWR | VFS_O_CREATE | VFS_O_EXCL) == NULL);
        CHECK(vfs_create("/nodir/x.txt", VFS_FILE, 0644) == VFS_ERR_NOT_FOUND);
        CHECK(vfs_create("/top.txt/x.txt", VFS_FILE, 0644) != VFS_OK);
        CHECK(vfs_unlink("/a/b/missing") == VFS_ERR_NOT_FOUND);
        CHECK(vfs_rename("/a/b/missing", "/a/x") == VFS_ERR_NOT_FOUND);
        CHECK(vfs_rename("/top.txt", "/nodir/x") == VFS_ERR_NOT_FOUND);
        CHECK(vfs_rename("/top.txt", "/top.txt/x") == VFS_ERR_NOT_DIR);
        CHECK(vfs_unlink("/") != VFS_OK);

        /* An open file can be neither deleted nor renamed */
        vfs_file_t *f = vfs_open("/top.txt", VFS_O_RDONLY);
        CHECK(f != NULL);
        CHECK(vfs_unlink("/top.txt") == VFS_ERR_BUSY);
        CHECK(vfs_rename("/top.txt", "/top2.txt") == VFS_ERR_BUSY);
        if (f) CHECK(vfs_close(f) == VFS_OK);
    }
    CHECK(read_is("/top.txt", "top file"));
    CHECK(g_live == base);
}

static void test_open_handles_hold(long base) {
    printf("open handles hold their node\n");
    vfs_file_t *fs[20];
    for (int i = 0; i < 20; i++) fs[i] = vfs_open("/a/b/c/d/deep.txt", VFS_O_RDONLY);
    long held = g_live;
    CHECK(held == base + 20);                   /* one node per handle, nothing else */
    for (int i = 0; i < 20; i++) {
        CHECK(fs[i] != NULL);
        if (fs[i]) CHECK(vfs_close(fs[i]) == VFS_OK);
    }
    CHECK(g_live == base);
    vfs_file_t closed = {0};
    CHECK(vfs_close(&closed) == VFS_ERR_INVALID);
}

int main(void) {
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
    test_setup_tree();
    /* Warm up once so one-time allocations (free-cluster count) are made */
    vfs_statfs_t s;
    CHECK(vfs_statfs("/", &s) == VFS_OK);
    CHECK(read_is("/a/b/c/d/deep.txt", "deep file"));
    long base = g_live;
    printf("live blocks with nothing open: %ld\n", base);

    test_open_close(base);
    test_queries(base);
    test_changes(base);
    test_refusals(base);
    test_open_handles_hold(base);

    printf("live blocks at the end: %ld\n", g_live);
    printf("%d checks, %d failed\nRESULT: %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
