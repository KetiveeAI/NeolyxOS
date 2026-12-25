/*
 * NeolyxOS host test: which volume the kernel mounts at start
 *
 * The real boot_volume.c, gpt.c, ahci_block.c, vfs.c, fat.c and nxfs.c on disks
 * in memory: the cases of docs/kernel/proposals/installer.md, "How the kernel
 * mounts", and that no access leaves the partition it belongs to. Each case
 * runs in a process of its own.
 *
 * gcc -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined \
 *     -idirafter kernel/include tests/host/boot_volume_test.c kernel/src/storage/boot_volume.c \
 *     kernel/src/storage/gpt.c kernel/src/storage/ahci_block.c kernel/src/fs/vfs.c \
 *     kernel/src/fs/fat.c kernel/src/fs/nxfs.c -o /tmp/boot_volume_test
 * /tmp/boot_volume_test [-v] [case]
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "gpt_disk.h"
#include "drivers/ahci.h"
#include "fs/fat.h"
#include "fs/nxfs.h"
#include "fs/vfs.h"
#include "storage/ahci_block.h"
#include "storage/boot_volume.h"

#define CHECK(c, ...) do { if (!(c)) { printf("      line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); \
    fflush(stdout); _exit(1); } } while (0)

const char *__asan_default_options(void);
const char *__asan_default_options(void) { return "detect_leaks=0"; }

/* ============ Kernel services ============ */

static int verbose;
static char log_text[1 << 20];
static size_t log_len;
void serial_putc(char c) {
    if (log_len + 1 < sizeof(log_text)) log_text[log_len++] = c;
    if (verbose) fputc(c, stderr);
}
void serial_puts(const char *s) { while (*s) serial_putc(*s++); }
void *kmalloc(size_t n) { return malloc(n); }
void *kzalloc(size_t n) { return calloc(1, n); }
void kfree(void *p) { free(p); }
int sip_check_path(const char *path, int operation) { (void)path; (void)operation; return 0; }
uint64_t pmm_alloc_page(void) { return (uint64_t)(uintptr_t)malloc(4096); }
void pmm_free_page(uint64_t page) { free((void *)(uintptr_t)page); }

/* ============ Disks ============ */

#define PORTS 6
#define ESP_FIRST 2048u
#define ESP_LAST (ESP_FIRST + 69999u)       /* FAT32 with 512-byte clusters */
#define SYS_FIRST 73728u
#define SYS_LAST (SYS_FIRST + 79999u)
#define SECTORS 160000u
#define ALL 0u, (SECTORS - 1)

static const uint8_t EFI[16] = GPT_TYPE_EFI_SYSTEM_BYTES, SYS[16] = GPT_TYPE_NEOLYX_SYSTEM_BYTES;

typedef struct {
    sector_t *d;
    uint64_t writes, stray;         /* stray: writes outside every range below */
    struct { uint64_t first, last; } allowed[2];
    int dead;                       /* found, but does not answer */
} disk_t;
static disk_t disks[PORTS];
static uint64_t off_disk;

static int reach(int port, uint64_t lba, uint32_t count) {
    if (port < 0 || port >= PORTS || !disks[port].d || disks[port].dead) return -1;
    if (count == 0 || lba >= SECTORS || count > SECTORS - lba) { off_disk++; return -1; }
    return 0;
}
int ahci_read(int port, uint64_t lba, uint32_t count, void *buffer) {
    if (reach(port, lba, count) != 0) return -1;
    memcpy(buffer, disks[port].d[lba], (size_t)count * 512);
    return 0;
}
int ahci_write(int port, uint64_t lba, uint32_t count, const void *buffer) {
    if (reach(port, lba, count) != 0) return -1;
    disk_t *k = &disks[port];
    int inside = 0;
    for (int i = 0; i < 2; i++) inside |= lba >= k->allowed[i].first && lba + count - 1 <= k->allowed[i].last;
    if (!inside) k->stray++;
    k->writes++;
    memcpy(k->d[lba], buffer, (size_t)count * 512);
    return 0;
}
int ahci_flush(int port) { (void)port; return 0; }
int ahci_identify(int port, ahci_drive_t *info) {
    if (port < 0 || port >= PORTS || !disks[port].d || disks[port].dead) return -1;
    info->port = port;
    info->sectors = SECTORS;
    return 0;
}
int ahci_probe_drives(ahci_drive_t *drives, int max) {
    int n = 0;
    for (int p = 0; p < PORTS && n < max; p++) {
        if (!disks[p].d) continue;
        drives[n].port = p;
        if (!disks[p].dead) drives[n].sectors = SECTORS;
        n++;
    }
    return n;
}

/* A file system on its own, so tests see what mounting finds and not what it made */
static void start_kernel(void) {
    vfs_init();
    fat_init();
    nxfs_init();
    ahci_block_init();
}

static void allow(int port, uint64_t first, uint64_t last, uint64_t first2, uint64_t last2) {
    disk_t *k = &disks[port];
    k->allowed[0].first = first; k->allowed[0].last = last;
    k->allowed[1].first = first2; k->allowed[1].last = last2;
}

static void new_disk(int port) {
    disks[port].d = mmap(NULL, SECTORS * 512ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    CHECK(disks[port].d != MAP_FAILED, "no memory");
    allow(port, ALL, 1, 0);
}

static void put_file(const char *path, const char *text) {
    int err = 0;
    vfs_file_t *f = vfs_open_ex(path, VFS_O_WRONLY | VFS_O_CREATE, &err);
    CHECK(f, "cannot create %s (%d)", path, err);
    CHECK(vfs_write(f, text, strlen(text)) == (int64_t)strlen(text) && vfs_close(f) == VFS_OK, "cannot write %s", path);
}
static int has(const char *path, const char *text) {
    char b[200] = { 0 };
    vfs_file_t *f = vfs_open(path, VFS_O_RDONLY);
    if (!f) return 0;
    int64_t n = vfs_read(f, b, sizeof(b) - 1);
    vfs_close(f);
    return n >= 0 && strcmp(b, text) == 0;
}

/* FAT32 with 512-byte clusters. fat_format() uses larger ones for large volumes. */
static void fat32(int port, uint64_t first, uint64_t sectors) {
    sector_t *d = disks[port].d + first;
    uint32_t fat = (uint32_t)((sectors + 2) * 4 / 512 + 1);
    fat32_bpb_t *b = (fat32_bpb_t *)d[0];
    memset(d[0], 0, 512);
    b->bpb.bytes_per_sector = 512;
    b->bpb.sectors_per_cluster = 1;
    b->bpb.reserved_sectors = 32;
    b->bpb.num_fats = 2;
    b->bpb.total_sectors_32 = (uint32_t)sectors;
    b->fat_size_32 = fat;
    b->root_cluster = 2;
    b->fs_info = 1;
    memcpy(d[0] + 82, "FAT32   ", 8);
    d[0][510] = 0x55; d[0][511] = 0xAA;
    put32(d[1], 0x41615252); put32(d[1] + 484, 0x61417272); put32(d[1] + 508, 0xAA550000);
    put32(d[1] + 488, 0xFFFFFFFF); put32(d[1] + 492, 0xFFFFFFFF);
    for (int i = 0; i < 2; i++) {
        put32(d[32 + (uint32_t)i * fat], 0x0FFFFFF8);
        put32(d[32 + (uint32_t)i * fat] + 4, 0x0FFFFFFF);
        put32(d[32 + (uint32_t)i * fat] + 8, 0x0FFFFFFF);
    }
}

/* Fill a volume through the kernel's own drivers, then unmount it */
static void fill(int port, uint64_t first, uint64_t sectors, const char *fs, int system, const char *name) {
    start_kernel();
    ahci_block_dev_t *dev = ahci_block_open_partition(port, first, sectors);
    CHECK(dev && vfs_mount("/", dev, fs, 0) == VFS_OK, "cannot set up %s", fs);
    if (system) CHECK(vfs_create("/System", VFS_DIRECTORY, 0755) == VFS_OK, "mkdir /System");
    if (strcmp(fs, "fat32") == 0) {
        CHECK(vfs_makedirs("/EFI/BOOT", 0755) == VFS_OK, "mkdir /EFI/BOOT");
        put_file("/EFI/BOOT/kernel.bin", "kernel");
    }
    put_file("/name.txt", name);
    CHECK(vfs_unmount("/") == VFS_OK, "unmount");
    ahci_block_close(dev);
}

enum { NONE, FAT, NXFS };

static void system_partition(int port, int fs, const char *name) {
    uint64_t sectors = SYS_LAST - SYS_FIRST + 1;
    if (fs == NONE) return;
    if (fs == FAT) fat32(port, SYS_FIRST, sectors);
    else {
        start_kernel();
        ahci_block_dev_t *dev = ahci_block_open_partition(port, SYS_FIRST, sectors);
        CHECK(dev && nxfs_format(dev, dev->block_count, "NeolyxOS", 0, NULL) == 0, "nxfs_format");
        ahci_block_close(dev);
    }
    fill(port, SYS_FIRST, sectors, fs == FAT ? "fat32" : "nxfs", 1, name);
}

/* An installed disk. @id is the GUID byte of its EFI partition, @id + 1 of the other. */
static void installed(int port, uint8_t id, int fs, const char *name) {
    new_disk(port);
    fat32(port, ESP_FIRST, ESP_LAST - ESP_FIRST + 1);
    fill(port, ESP_FIRST, ESP_LAST - ESP_FIRST + 1, "fat32", 0, "efi partition");
    system_partition(port, fs, name);
    gpt_entry(disks[port].d, 2, 128, 0, EFI, id, ESP_FIRST, ESP_LAST);
    gpt_entry(disks[port].d, 2, 128, 1, SYS, (uint8_t)(id + 1), SYS_FIRST, SYS_LAST);
    gpt_finish(disks[port].d, SECTORS, 128);
    allow(port, ESP_FIRST, ESP_LAST, SYS_FIRST, SYS_LAST);
}

static void image(int port, const char *name) {
    new_disk(port);
    fat32(port, 0, SECTORS);
    fill(port, 0, SECTORS, "fat32", 1, name);
}

/* Start: from here on writes are counted */
static int boot(int id) {
    uint8_t guid[16];
    memset(guid, id, 16);
    start_kernel();
    for (int p = 0; p < PORTS; p++) disks[p].writes = disks[p].stray = 0;
    log_len = 0;
    int rc = id < 0 ? boot_volume_mount_whole_disk() : boot_volume_mount(guid);
    log_text[log_len] = 0;
    return rc;
}

static void check_refused(int id, const char *why) {
    vfs_node_t st;
    CHECK(boot(id) == -1, "it was mounted");
    CHECK(strstr(log_text, why), "the log does not say \"%s\"", why);
    CHECK(boot_volume_port() == -1, "port %d", boot_volume_port());
    CHECK(vfs_stat("/name.txt", &st) != VFS_OK && !vfs_open("/name.txt", VFS_O_RDONLY), "something is at /");
    for (int p = 0; p < PORTS; p++) CHECK(disks[p].writes == 0, "wrote to port %d", p);
}

/* The running system: files on both volumes, and only the right disk is written */
static void check_running(int port, const char *name) {
    CHECK(boot_volume_port() == port, "port %d", boot_volume_port());
    CHECK(has("/name.txt", name), "the wrong volume is at /");
    CHECK(has("/EFI/BOOT/kernel.bin", "kernel"), "/EFI/BOOT/kernel.bin");
    put_file("/new.txt", "new");
    put_file("/EFI/BOOT/flag.flg", "flag");
    CHECK(has("/new.txt", "new") && has("/EFI/BOOT/flag.flg", "flag"), "written files");
    vfs_sync_report_t report;
    CHECK(vfs_sync_all(&report) == VFS_OK, "sync");
    for (int p = 0; p < PORTS; p++) {
        CHECK(disks[p].stray == 0, "wrote outside the partitions of port %d", p);
        CHECK(p == port || disks[p].writes == 0, "wrote to port %d", p);
    }
    CHECK(disks[port].writes > 0, "nothing was written");
}

/* ============ Cases ============ */

static void c_image(void) { image(0, "image"); installed(1, 0x11, FAT, "other"); CHECK(boot(-1) == 0, "refused"); check_running(0, "image"); }
static void c_image_missing(void) { installed(0, 0x11, FAT, "a"); CHECK(boot(-1) == -1 && boot_volume_port() == -1, "a GPT disk mounted as one volume"); }
static void c_no_disk(void) { CHECK(boot(-1) == -1, "mounted"); check_refused(0x11, "no SATA disk has the start partition"); }
static void c_nxfs(void) {
    image(0, "old image"); installed(1, 0x21, NXFS, "other"); installed(3, 0x11, NXFS, "mine");
    CHECK(boot(0x11) == 0, "refused"); check_running(3, "mine");
}
static void c_fat(void) {
    image(0, "old image"); installed(1, 0x21, NXFS, "other"); installed(4, 0x11, FAT, "mine");
    CHECK(boot(0x11) == 0, "refused"); check_running(4, "mine");
}
static void c_dead_disk(void) {
    installed(0, 0x21, NXFS, "dead"); disks[0].dead = 1; installed(2, 0x11, NXFS, "mine");
    CHECK(boot(0x11) == 0, "refused"); check_running(2, "mine");
}
static void c_not_found(void) { image(0, "old"); installed(1, 0x21, NXFS, "b"); check_refused(0x11, "no SATA disk has the start partition"); }
static void c_zero_guid(void) {
    installed(0, 0x11, NXFS, "a"); check_refused(0, "empty partition GUID");
    CHECK(boot_volume_mount(NULL) == -1, "NULL");
}
static void c_copy(void) { installed(0, 0x11, NXFS, "a"); installed(1, 0x11, NXFS, "copy"); check_refused(0x11, "two disks"); }
static void c_two_systems(void) {
    installed(0, 0x11, NXFS, "a");
    gpt_entry(disks[0].d, 2, 128, 2, SYS, 0x55, SYS_LAST + 1, SYS_LAST + 100);
    gpt_finish(disks[0].d, SECTORS, 128);
    check_refused(0x11, "more than one system partition");
}
static void c_blank_system(void) { image(1, "other"); installed(0, 0x11, NONE, ""); check_refused(0x11, "no NXFS or FAT32 volume"); }
static void c_system_elsewhere(void) {      /* the system partition of another disk is never used */
    installed(1, 0x21, NXFS, "other"); installed(0, 0x11, NXFS, "a");
    memset(disks[0].d[2] + 128, 0, 128);
    gpt_finish(disks[0].d, SECTORS, 128);
    check_refused(0x11, "holds no system");
}
static void c_single(void) {                /* the USB test image: one partition with everything */
    new_disk(2);
    fat32(2, SYS_FIRST, SYS_LAST - SYS_FIRST + 1);
    fill(2, SYS_FIRST, SYS_LAST - SYS_FIRST + 1, "fat32", 1, "usb");
    gpt_entry(disks[2].d, 2, 128, 0, EFI, 0x11, SYS_FIRST, SYS_LAST);
    gpt_finish(disks[2].d, SECTORS, 128);
    allow(2, SYS_FIRST, SYS_LAST, 1, 0);
    CHECK(boot(0x11) == 0, "refused"); check_running(2, "usb");
}
static void c_backup_table(void) {
    installed(0, 0x11, NXFS, "a");
    disks[0].d[1][20] ^= 1;
    disks[0].d[1][60] ^= 1;
    CHECK(boot(0x11) == 0 && strstr(log_text, "using the backup"), "backup not used"); check_running(0, "a");
}
static void c_damaged_tables(void) {
    installed(1, 0x21, NXFS, "b"); installed(0, 0x11, NXFS, "a");
    disks[0].d[1][60] ^= 1; disks[0].d[SECTORS - 1][60] ^= 1;
    check_refused(0x11, "no SATA disk has the start partition");
}
static void c_no_efi_folder(void) {         /* / is what matters: /EFI missing is a warning */
    installed(0, 0x11, NXFS, "a");
    memset(disks[0].d[ESP_FIRST], 0, 512);
    CHECK(boot(0x11) == 0 && strstr(log_text, "WARNING: the EFI partition"), "no warning");
    CHECK(has("/name.txt", "a") && !has("/EFI/BOOT/kernel.bin", "kernel"), "files");
}

/* A file system that claims to be larger than its partition must not get out of it */
static void c_fat_too_large(void) {
    installed(0, 0x11, FAT, "a");
    put32(disks[0].d[SYS_FIRST] + 32, SYS_LAST - SYS_FIRST + 2);
    check_refused(0x11, "cannot be mounted");
}
static void c_nxfs_too_large(void) {
    installed(0, 0x11, NXFS, "a");
    nxfs_superblock_t *sb = (nxfs_superblock_t *)disks[0].d[SYS_FIRST];
    sb->total_blocks += 100;
    sb->checksum = gpt_crc32(~0u, sb, NXFS_SUPERBLOCK_SUMMED);     /* NXFS starts its CRC at 0 */
    check_refused(0x11, "larger than its disk or partition");
}

/* Fill both volumes until they are full: the last writes are the ones at the edge */
static void full(int fs) {
    static char block[1 << 20];
    memset(block, 0xAB, sizeof(block));
    installed(0, 0x11, fs, "a");
    memset(disks[0].d[SYS_LAST + 1], 0xCD, 512);
    memset(disks[0].d[ESP_LAST + 1], 0xCD, 512);
    CHECK(boot(0x11) == 0, "refused");
    static const char *const path[] = { "/big.bin", "/EFI/big.bin" };
    for (int i = 0; i < 2; i++) {
        int err = 0;
        vfs_file_t *f = vfs_open_ex(path[i], VFS_O_WRONLY | VFS_O_CREATE, &err);
        CHECK(f, "create %s", path[i]);
        uint64_t total = 0;
        int64_t n;
        while (total < SECTORS * 512ull && (n = vfs_write(f, block, sizeof(block))) > 0) total += (uint64_t)n;
        vfs_close(f);
        CHECK(total > 10u << 20 && total < SECTORS * 512ull, "%s took %llu bytes", path[i], (unsigned long long)total);
    }
    CHECK(disks[0].stray == 0 && off_disk == 0, "%llu writes outside the partitions", (unsigned long long)disks[0].stray);
    for (int i = 0; i < 512; i++) CHECK(disks[0].d[SYS_LAST + 1][i] == 0xCD && disks[0].d[ESP_LAST + 1][i] == 0xCD, "neighbour changed");
}
static void c_full_nxfs(void) { full(NXFS); }
static void c_full_fat(void) { full(FAT); }

/* /EFI is the EFI folder: the rest of the EFI partition cannot be reached */
static void c_efi_folder(void) {
    installed(0, 0x11, NXFS, "a");
    CHECK(boot(0x11) == 0, "refused");
    static const char *const out[] = { "/EFI/../name.txt", "/EFI/BOOT/../../name.txt", "/EFI/./../name.txt", "/EFI/name.txt" };
    for (size_t i = 0; i < sizeof(out) / sizeof(*out); i++) CHECK(!has(out[i], "efi partition"), "%s leaves the folder", out[i]);
    vfs_dirent_t e[16];
    uint32_t n = 0;
    CHECK(vfs_readdir("/EFI", e, 16, &n) == VFS_OK && n == 1 && strcasecmp(e[0].name, "BOOT") == 0, "/EFI lists %u entries, first %s", n, e[0].name);
    CHECK(has("/efi/boot/KERNEL.BIN", "kernel"), "/efi is not /EFI");
    CHECK(vfs_unlink("/efi") != VFS_OK && vfs_rename("/efi", "/gone") != VFS_OK, "a mounted folder was deleted or moved");
    CHECK(vfs_rename("/EFI/BOOT/kernel.bin", "/kernel.bin") != VFS_OK, "moved from one volume to another");
    CHECK(has("/EFI/BOOT/kernel.bin", "kernel"), "the file is gone");
}

static void c_block_layer(void) {
    static uint8_t b[4096];
    new_disk(0);
    start_kernel();
    static const uint64_t bad[][2] = { { 100, 0 }, { SECTORS, 1 }, { SECTORS - 7, 8 }, { 1, SECTORS }, { ~0ULL, 1 }, { ~0ULL, 2 },
                                       { 8, ~0ULL }, { 0, SECTORS + 1 } };
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++)
        CHECK(!ahci_block_open_partition(0, bad[i][0], bad[i][1]), "opened %llu + %llu", (unsigned long long)bad[i][0], (unsigned long long)bad[i][1]);
    CHECK(!ahci_block_open(5) && !ahci_block_open(-1), "opened a port without a disk");

    /* 20 sectors: two whole blocks. The half block at the end is not used. */
    ahci_block_dev_t *dev = ahci_block_open_partition(0, 1000, 20);
    allow(0, 1000, 1019, 1, 0);
    CHECK(dev && ahci_block_get_count(dev) == 2, "open");
    CHECK(ahci_block_write(dev, 0, b) == 0 && ahci_block_write(dev, 1, b) == 0 && ahci_block_read(dev, 1, b) == 0, "inside");
    static const uint64_t block[] = { 2, 3, ~0ULL, ~0ULL / 8, ~0ULL / 8 + 1, (~0ULL - 1000) / 8, 1ULL << 61 };
    for (size_t i = 0; i < sizeof(block) / sizeof(*block); i++)
        CHECK(ahci_block_write(dev, block[i], b) != 0 && ahci_block_read(dev, block[i], b) != 0, "block %llu", (unsigned long long)block[i]);
    CHECK(disks[0].writes == 2 && disks[0].stray == 0 && off_disk == 0, "an access left the partition");
    ahci_block_close(dev);
    CHECK(ahci_block_read(dev, 0, b) != 0, "closed device still reads");

    int open = 0;
    while (open < 100 && ahci_block_open_partition(0, 0, 8)) open++;
    CHECK(open == 8, "%d devices", open);
}

static const struct { const char *name; void (*run)(void); } cases[] = {
    { "image", c_image }, { "image_missing", c_image_missing }, { "no_disk", c_no_disk }, { "nxfs", c_nxfs }, { "fat", c_fat },
    { "dead_disk", c_dead_disk }, { "not_found", c_not_found }, { "zero_guid", c_zero_guid }, { "copy", c_copy },
    { "two_systems", c_two_systems }, { "blank_system", c_blank_system }, { "system_elsewhere", c_system_elsewhere },
    { "single", c_single }, { "backup_table", c_backup_table }, { "damaged_tables", c_damaged_tables },
    { "no_efi_folder", c_no_efi_folder }, { "fat_too_large", c_fat_too_large }, { "nxfs_too_large", c_nxfs_too_large },
    { "full_nxfs", c_full_nxfs }, { "full_fat", c_full_fat }, { "efi_folder", c_efi_folder }, { "block_layer", c_block_layer },
};

int main(int argc, char **argv) {
    const char *only = NULL;
    int failures = 0, ran = 0;
    for (int i = 1; i < argc; i++) { if (strcmp(argv[i], "-v") == 0) verbose = 1; else only = argv[i]; }
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        if (only && strcmp(only, cases[i].name) != 0) continue;
        fflush(stdout);
        pid_t pid = fork();
        if (pid == 0) { alarm(60); cases[i].run(); fflush(stdout); _exit(0); }
        int status = 0;
        if (pid < 0 || waitpid(pid, &status, 0) != pid) { perror("fork"); return 1; }
        int bad = status != 0;
        printf("%s %s\n", bad ? "FAIL" : "ok  ", cases[i].name);
        failures += bad;
        ran++;
    }
    printf("%d cases, %d failures\nRESULT: %s\n", ran, failures, failures || !ran ? "FAIL" : "PASS");
    return failures || !ran;
}
