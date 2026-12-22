/*
 * Host unit test: file names stay out of the log (kernel/include/fs/log_path.h),
 * and the file system still logs its audit lines and errors without them
 * (kernel/src/fs/vfs.c and fat.c on a RAM disk, log captured).
 *
 * Build and run from the repository root:
 *   gcc -std=gnu11 -O1 -Wall -Wextra -Wno-unused-parameter -idirafter kernel/include \
 *       -o /tmp/log_path_test tests/host/log_path_test.c \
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
#include "fs/sip.h"
#include "fs/log_path.h"

extern int fat_format(void *device, uint64_t total_sectors, const char *volume_label);

static int g_checks, g_failed;
#define CHECK(cond) do {                                                      \
    g_checks++;                                                               \
    if (!(cond)) { g_failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

/* ---- the kernel around the filesystem ---- */

#define DISK_SECTORS (600ull * 2048)
static uint8_t *g_disk;
static int g_disk_full_stop;                    /* 1 = every write fails */
static int g_sip_deny;                          /* 1 = SIP refuses everything */
static char g_log[65536];
static size_t g_len;

int ahci_read(int port, uint64_t sector, uint32_t count, void *buffer) {
    (void)port;
    if (sector + count > DISK_SECTORS) return -1;
    memcpy(buffer, g_disk + sector * 512, count * 512ull);
    return 0;
}
int ahci_write(int port, uint64_t sector, uint32_t count, const void *buffer) {
    (void)port;
    if (g_disk_full_stop || sector + count > DISK_SECTORS) return -1;
    memcpy(g_disk + sector * 512, buffer, count * 512ull);
    return 0;
}
int ahci_flush(int port) { (void)port; return 0; }
void serial_putc(char c) { if (g_len + 1 < sizeof(g_log)) { g_log[g_len++] = c; g_log[g_len] = '\0'; } }
void serial_puts(const char *s) { while (*s) serial_putc(*s++); }
void *kmalloc(size_t n) { return malloc(n); }
void *kzalloc(size_t n) { return calloc(1, n); }
void kfree(void *p) { free(p); }
int sip_check_path(const char *path, int operation) { (void)path; (void)operation; return g_sip_deny ? -13 : 0; }

static struct { int port; uint64_t sector_count, block_count, partition_offset; } g_dev;

static void log_clear(void) { g_len = 0; g_log[0] = '\0'; }
static int logged(const char *s) { return strstr(g_log, s) != NULL; }

static void shows(const char *path, const char *want) {
    char out[LOG_PATH_MAX];
    log_path_format(path, out, (int)sizeof(out));
    g_checks++;
    if (strcmp(out, want) != 0) {
        g_failed++;
        printf("  FAIL %s -> %s, want %s\n", path ? path : "NULL", out, want);
    }
}

static void test_format(void) {
    printf("what is shown\n");
    shows("/", "/");
    shows("/System/Config/desktop.nlc", "/System/Config/desktop.nlc");
    shows("/apps/fdtest", "/apps/fdtest");
    shows("/kernel.bin", "/kernel.bin");
    shows("/Applications/Lab.app/bin/lab", "/Applications/Lab.app/bin/lab");
    shows("/Users", "/Users");
    shows("/Users/ana/Documents", "/Users/ana/Documents");
    shows("/Users/ana/Documents/Notes", "/Users/ana/Documents/Notes");
    shows("/users/ana/DOCUMENTS/x", "/users/ana/DOCUMENTS/<name:1>");

    printf("what is hidden\n");
    shows("/Users/ana/Documents/Notes/Flu.txt", "/Users/ana/Documents/Notes/<name:7>");
    shows("/Users/ana/Documents/Notes/.Flu.txt.saving", "/Users/ana/Documents/Notes/<name:15>");
    shows("/Users/ana/Documents/Notes/Recently Deleted/Flu.txt",
          "/Users/ana/Documents/Notes/Recently Deleted/<name:7>");
    shows("/Users/ana/Ward 3/Flu.txt", "/Users/ana/<name:6>/<name:7>");
    shows("/Users/Flu.txt", "/Users/<name:7>");
    shows("/Users/Flu.txt/", "/Users/<name:7>");
    shows("/Flu.txt", "/<name:7>");
    shows("/tmp/Flu.txt", "/tmp/<name:7>");
    shows("/Volumes/Ana USB/a", "/Volumes/<name:7>/<name:1>");
    shows("Flu.txt", "<name:7>");
    shows("System/Flu.txt", "<name:6>/<name:7>");

    printf("tricks and bad input\n");
    shows("/System/../Users/ana/Flu.txt", "/System/../<name:5>/<name:3>/<name:7>");
    shows("/SystemX/Flu", "/<name:7>/<name:3>");
    shows("//Users//ana//Flu.txt", "/Users/ana/<name:7>");
    shows("/System/a\nb", "/System/a?b");
    shows(NULL, "(null)");
    shows("", "");
    char small[24];
    for (int cap = 1; cap <= (int)sizeof(small); cap++) {
        memset(small, 'Z', sizeof(small));
        log_path_format("/Users/ana/Documents/Secret/Secret", small, cap);
        CHECK(memchr(small, '\0', (size_t)cap) != NULL && !strstr(small, "Secret"));
        CHECK(cap == (int)sizeof(small) || small[cap] == 'Z');
    }
    log_path_format("/System/abcdefghijklmnopqrstuvwxyz", small, (int)sizeof(small));
    CHECK(strcmp(small, "/System/abcdefghijkl...") == 0);
    CHECK(strcmp(log_path_format("/x", NULL, 0), "") == 0);
}

#define DIR  "/Users/ana/Documents/Notes"
#define NOTE DIR "/Zebrawood 4711.txt"
#define TEMP DIR "/.Zebrawood 4711.txt.saving"

static void test_vfs(void) {
    printf("file system log\n");
    CHECK(vfs_makedirs(DIR, 0755) == VFS_OK);
    log_clear();

    /* What Notes does: write beside, rename, open again */
    vfs_file_t *f = vfs_open(TEMP, VFS_O_RDWR | VFS_O_CREATE);
    CHECK(f && vfs_write(f, "hello", 5) == 5);
    if (f) vfs_close(f);
    CHECK(logged("[VFS] Created: " DIR "/<name:26>\n"));
    CHECK(logged("[VFS] Opened for writing: " DIR "/<name:26> inode "));
    CHECK(vfs_rename(TEMP, NOTE) == VFS_OK);
    CHECK(logged("[VFS] Renamed: " DIR "/<name:26> -> " DIR "/<name:18>\n"));
    f = vfs_open(NOTE, VFS_O_RDONLY);
    CHECK(f != NULL);
    CHECK(logged("[VFS] Opened: " DIR "/<name:18> inode "));

    /* Errors keep their lines */
    CHECK(vfs_unlink(NOTE) == VFS_ERR_BUSY && logged("[VFS] Delete refused, file is open: " DIR "/<name:18>\n"));
    if (f) vfs_close(f);
    CHECK(!vfs_open(DIR "/Zebrawood none.txt", VFS_O_RDONLY));
    CHECK(logged("[VFS] Open failed, not found: " DIR "/<name:18>\n"));
    CHECK(!vfs_open(DIR, VFS_O_RDWR) && logged("cannot open a directory for writing: " DIR "\n"));
    g_sip_deny = 1;
    CHECK(!vfs_open(NOTE, VFS_O_RDWR) && logged("[VFS] SIP: Write denied to " DIR "/<name:18>\n"));
    CHECK(!vfs_open("/System/Security/accounts.nlc", VFS_O_RDONLY));
    CHECK(logged("[VFS] SIP: Read denied to /System/Security/accounts.nlc\n"));
    g_sip_deny = 0;
    g_disk_full_stop = 1;
    CHECK(vfs_create(DIR "/Zebrawood new.txt", VFS_FILE, 0644) != VFS_OK);
    CHECK(logged("[VFS] Create failed: " DIR "/<name:17>\n") && logged("[FAT] Create failed: <name:17>\n"));
    CHECK(vfs_unlink(NOTE) != VFS_OK && logged("[VFS] Delete failed: " DIR "/<name:18>\n"));
    g_disk_full_stop = 0;
    CHECK(vfs_unlink(NOTE) == VFS_OK && logged("[VFS] Deleted: " DIR "/<name:18>\n"));

    CHECK(!logged("Zebrawood") && !logged("4711"));
    CHECK(!logged("[VFS_RESOLVE]") && !logged("[VFS_FIND_MOUNT]"));
    CHECK(g_len + 1 < sizeof(g_log));           /* nothing was cut off */
    if (g_failed) printf("---- log ----\n%s", g_log);
}

int main(void) {
    test_format();
    g_disk = calloc(DISK_SECTORS, 512);
    if (!g_disk) { printf("no memory\nRESULT: FAIL\n"); return 1; }
    g_dev.sector_count = DISK_SECTORS;
    g_dev.block_count = DISK_SECTORS / 8;
    vfs_init();
    fat_init();
    if (fat_format(&g_dev, DISK_SECTORS, "NXTEST") != 0 || vfs_mount("/", &g_dev, "fat32", 0) != VFS_OK) {
        printf("cannot format or mount the test volume\nRESULT: FAIL\n");
        return 1;
    }
    test_vfs();
    printf("%d checks, %d failed\nRESULT: %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
