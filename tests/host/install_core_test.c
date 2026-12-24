/*
 * Host test: installing NeolyxOS on another disk (kernel/src/core/install_core.c)
 * with the real partition, FAT, NXFS and VFS code, on disks in memory:
 *   - what is written is right for sgdisk and fsck.fat too
 *   - only the chosen disk is written to; nothing personal is copied
 *   - power cuts and failing writes: the disk starts only when it is complete
 *
 * Usage: install_core_test [FOLDER for the disk file, default /tmp]
 *
 * Copyright (c) 2026 KetiveeAI
 */

#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "core/install_core.h"
#include "drivers/ahci.h"
#include "fs/nxfs.h"
#include "fs/vfs.h"
#include "storage/ahci_block.h"
#include "storage/gpt.h"

extern int fat_format(void *device, uint64_t total_sectors, const char *volume_label);
extern void fat_init(void);

static int g_checks, g_failed;
#define CHECK(cond) do {                                                      \
    g_checks++;                                                               \
    if (!(cond)) { g_failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

/* ============ Disks ============ */

#define SOURCE  0
#define OTHER   3               /* somebody's disk; nobody chose it */
#define TARGET  5
#define PORTS   8
#define SECTORS (INSTALL_MIN_BYTES / 512)
#define SOURCE_SECTORS (600ull * 2048)

static struct { uint8_t *data; uint64_t sectors; const char *model, *serial; } g_disk[PORTS];
static int g_running = SOURCE, g_guard, g_no_random;
static uint64_t g_writes, g_fail_at, g_cut_at;      /* counted on the target; 0 = never */
static int g_cut;
static uint64_t g_bad_sector = UINT64_MAX;                      /* reads of it give something else */
static int g_wrong_port;                            /* a write to another disk */
static int g_filling;                               /* the source is being made */

/* Writes since the last flush: a power cut may lose any of them */
typedef struct { uint64_t lba; uint32_t n; uint8_t *old; } undo_t;
static undo_t g_undo[4096];
static int g_undos;

static void undo_forget(void) {
    while (g_undos) free(g_undo[--g_undos].old);
}
static void power_cut(void) {
    g_cut = 1;
    int keep = rand() % 3;                          /* all, none or some of them */
    while (g_undos) {
        undo_t *u = &g_undo[--g_undos];
        if (keep == 1 || (keep == 2 && rand() % 2)) memcpy(g_disk[TARGET].data + u->lba * 512, u->old, u->n * 512ull);
        free(u->old);
    }
}

static int range_ok(int port, uint64_t lba, uint32_t n) {
    return port >= 0 && port < PORTS && g_disk[port].data && n && lba < g_disk[port].sectors && n <= g_disk[port].sectors - lba;
}
int ahci_read(int port, uint64_t lba, uint32_t n, void *buf) {
    if (!range_ok(port, lba, n) || (port == TARGET && g_cut)) return AHCI_ERR_INVALID;
    memcpy(buf, g_disk[port].data + lba * 512, n * 512ull);
    if (port == TARGET && g_bad_sector >= lba && g_bad_sector < lba + n) ((uint8_t *)buf)[(g_bad_sector - lba) * 512 + 7] ^= 1;
    return AHCI_OK;
}
int ahci_write(int port, uint64_t lba, uint32_t n, const void *buf) {
    if (port != TARGET && !g_filling) { g_wrong_port = 1; return AHCI_ERR_INVALID; }
    if (!range_ok(port, lba, n)) return AHCI_ERR_INVALID;
    if (port == TARGET) {
        if (g_cut) return AHCI_ERR_INVALID;
        g_writes++;
        if (g_writes == g_fail_at) return AHCI_ERR_INVALID;
        if (g_cut_at) {
            if (g_undos == 4096) { free(g_undo[0].old); memmove(g_undo, g_undo + 1, 4095 * sizeof(undo_t)); g_undos--; }
            undo_t u = { lba, n, malloc(n * 512ull) };
            memcpy(u.old, g_disk[port].data + lba * 512, n * 512ull);
            g_undo[g_undos++] = u;
        }
    }
    memcpy(g_disk[port].data + lba * 512, buf, n * 512ull);
    if (port == TARGET && g_writes == g_cut_at) { power_cut(); return AHCI_ERR_INVALID; }
    return AHCI_OK;
}
int ahci_flush(int port) {
    if (port == TARGET && g_cut) return AHCI_ERR_INVALID;
    if (port == TARGET) undo_forget();
    return AHCI_OK;
}
int ahci_identify(int port, ahci_drive_t *d) {
    if (port < 0 || port >= PORTS || !g_disk[port].data) return AHCI_ERR_INVALID;
    d->port = port;
    d->present = 1;
    d->sectors = g_disk[port].sectors;
    snprintf(d->model, sizeof(d->model), "%s", g_disk[port].model);
    snprintf(d->serial, sizeof(d->serial), "%s", g_disk[port].serial);
    return AHCI_OK;
}
int ahci_probe_drives(ahci_drive_t *d, int max) {
    int n = 0;
    for (int i = 0; i < PORTS && n < max; i++) if (g_disk[i].data) ahci_identify(i, &d[n++]);
    if (n < max) d[n++].port = 7;                   /* a drive that does not answer */
    return n;
}

/* ============ The kernel around it ============ */

static char g_log[1 << 20];
static size_t g_len;
void serial_putc(char c) { if (g_len + 1 < sizeof(g_log)) { g_log[g_len++] = c; g_log[g_len] = '\0'; } }
void serial_puts(const char *s) { while (*s) serial_putc(*s++); }
static int64_t g_blocks;
void *kmalloc(size_t n) { g_blocks++; return malloc(n); }
void *kzalloc(size_t n) { g_blocks++; return calloc(1, n); }
void kfree(void *p) { if (p) g_blocks--; free(p); }
uint64_t pmm_alloc_page(void) { return (uint64_t)(uintptr_t)aligned_alloc(4096, 4096); }
void pmm_free_page(uint64_t p) { free((void *)(uintptr_t)p); }
uint64_t pit_get_ticks(void) { static uint64_t t; return t++; }
int sip_check_path(const char *path, int operation) { (void)path; (void)operation; return 0; }
int boot_volume_port(void) { return g_running; }
int storage_write_guard_active(void) { return g_guard; }
int random_get_bytes_wait(void *buf, size_t n) {
    if (g_no_random) return -11;
    for (size_t i = 0; i < n; i++) ((uint8_t *)buf)[i] = (uint8_t)rand();
    return 0;
}

/* ============ Files ============ */

static int put_file(const char *path, uint32_t size) {
    uint8_t *b = malloc(size + 1);
    for (uint32_t i = 0; i < size; i++) b[i] = (uint8_t)(i * 7 + i / 251 + strlen(path) * 13 + (uint8_t)path[strlen(path) - 1]);
    vfs_file_t *f = vfs_open(path, VFS_O_WRONLY | VFS_O_CREATE);
    int ok = f && (!size || vfs_write(f, b, size) == (int64_t)size);
    if (f) vfs_close(f);
    free(b);
    return ok;
}

static uint8_t *get_file(const char *path, uint64_t *size) {
    vfs_file_t *f = vfs_open(path, VFS_O_RDONLY);
    if (!f) return NULL;
    *size = f->node->size;
    uint8_t *b = malloc(*size + 1);
    uint64_t at = 0;
    int64_t n;
    while (at < *size && (n = vfs_read(f, b + at, *size - at)) > 0) at += (uint64_t)n;
    vfs_close(f);
    if (at != *size) { free(b); return NULL; }
    return b;
}

static int same_file(const char *a, const char *b) {
    uint64_t n = 0, m = 0;
    uint8_t *x = get_file(a, &n), *y = get_file(b, &m);
    int same = x && y && n == m && !memcmp(x, y, n);
    free(x); free(y);
    return same;
}

static const struct { const char *path; uint32_t size; } FILES[] = {
    { "/EFI/BOOT/BOOTX64.EFI", 180001 }, { "/EFI/BOOT/kernel.bin", 700000 }, { "/EFI/BOOT/desktop.elf", 500123 },
    { "/apps/Notes", 65536 }, { "/apps/Long file name.data", 4097 }, { "/apps/empty", 0 },
    { "/apps/Lab.app/bin/lab", 131073 }, { "/System/Fonts/NXSans-Text.ttf", 90000 },
    { "/System/Library/Keys/roots/mozilla-roots.pem", 200000 }, { "/System/Library/Store/source", 40 },
};
#define N_FILES (int)(sizeof(FILES) / sizeof(FILES[0]))
/* What the user did with the install disk stays there */
static const char *const PERSONAL[] = {
    "/Users/ana/Documents/Flu.txt", "/Users/Shared/both.txt", "/home/old.txt", "/tmp/t", "/System/Security/accounts.nlc",
    "/System/Config/desktop.nlc", "/Library/Logs/install.log", "/Applications/Mine.app/bin/mine", "/kernel.bin", "/Secret/x",
};
#define N_PERSONAL (int)(sizeof(PERSONAL) / sizeof(PERSONAL[0]))

static void make_parent(const char *path) {
    char dir[256];
    snprintf(dir, sizeof(dir), "%s", path);
    *strrchr(dir, '/') = '\0';
    if (dir[0]) vfs_makedirs(dir, 0755);
}

static ahci_block_dev_t *g_source;
static int make_source(void) {
    g_filling = 1;
    g_source = ahci_block_open(SOURCE);
    if (!g_source || fat_format(g_source, SOURCE_SECTORS, "SOURCE") || vfs_mount("/", g_source, "fat32", 0) != VFS_OK) return -1;
    int ok = 1;
    for (int i = 0; i < N_FILES; i++) { make_parent(FILES[i].path); ok &= put_file(FILES[i].path, FILES[i].size); }
    for (int i = 0; i < N_PERSONAL; i++) { make_parent(PERSONAL[i]); ok &= put_file(PERSONAL[i], 1000 + (uint32_t)i); }
    ok &= vfs_makedirs("/EFI/NEOLYX", 0755) == VFS_OK && put_file("/EFI/NEOLYX/boot.log", 65536);
    g_filling = 0;
    return ok ? 0 : -1;
}

/* ============ What is on the new disk ============ */

static int raw_read(void *ctx, uint64_t lba, uint32_t n, void *buf) { (void)ctx; return ahci_read(TARGET, lba, n, buf); }
static ahci_block_dev_t *g_efi, *g_sys;

/* Mounts the new disk at /new-efi and /new, as the kernel finds it. 0 when there is no such system. */
static int new_mount(gpt_table_t *t) {
    static const uint8_t efi[] = GPT_TYPE_EFI_SYSTEM_BYTES, sys[] = GPT_TYPE_NEOLYX_SYSTEM_BYTES;
    if (gpt_read(raw_read, NULL, g_disk[TARGET].sectors, t) != GPT_OK || t->count != 2) return 0;
    if (!gpt_guid_equal(t->part[0].type, efi) || !gpt_guid_equal(t->part[1].type, sys)) return 0;
    g_efi = ahci_block_open_partition(TARGET, t->part[0].first_lba, t->part[0].last_lba - t->part[0].first_lba + 1);
    g_sys = ahci_block_open_partition(TARGET, t->part[1].first_lba, t->part[1].last_lba - t->part[1].first_lba + 1);
    if (g_efi && vfs_mount("/new-efi", g_efi, "fat32", 0) == VFS_OK) {
        if (g_sys && vfs_mount("/new", g_sys, "nxfs", 0) == VFS_OK) return 1;
        vfs_unmount("/new-efi");
        ahci_block_close(g_efi); ahci_block_close(g_sys);
        return -1;                                  /* an EFI volume without a system */
    }
    ahci_block_close(g_efi); ahci_block_close(g_sys);
    return 0;
}
static void new_unmount(void) {
    vfs_unmount("/new"); vfs_unmount("/new-efi");
    ahci_block_close(g_efi); ahci_block_close(g_sys);
}

static int exists(const char *path) { vfs_node_t n; return vfs_stat(path, &n) == VFS_OK; }

static int complete(void) {
    char to[256];
    for (int i = 0; i < N_FILES; i++) {
        snprintf(to, sizeof(to), "%s%s", strncmp(FILES[i].path, "/EFI", 4) ? "/new" : "/new-efi", FILES[i].path);
        if (!same_file(FILES[i].path, to)) { printf("  not the same: %s\n", to); return 0; }
    }
    return exists("/new-efi/EFI/BOOT/instald.mrk") && exists("/new-efi/EFI/NEOLYX/boot.log");
}

/* Would a computer start from the disk? 1 when it does and all is there, 0 when it does not, -1: starts half a system */
static int starts(void) {
    gpt_table_t t;
    int m = new_mount(&t);
    if (m <= 0) return 0;
    int r = !exists("/new-efi/EFI/BOOT/BOOTX64.EFI") ? 0 : complete() ? 1 : -1;
    new_unmount();
    return r;
}

/* ============ Tests ============ */

static install_plan_t g_plan;
static install_disk_t g_target;
static int g_percent, g_fell;
static void on_progress(void *ctx, const char *what, int percent) {
    (void)ctx;
    if (percent < g_percent || percent > 100 || !what) g_fell = 1;
    g_percent = percent;
}
static const char *go(int *erased) {
    g_percent = g_fell = g_cut = 0;
    g_writes = 0;
    g_len = 0;
    const char *why = install_run(&g_target, &g_plan, on_progress, NULL, erased);
    undo_forget();
    CHECK(!g_wrong_port && !g_fell);
    return why;
}

static void refuse(const char *what) {
    int erased = 1;
    uint64_t before = g_writes = 0;
    const char *why = install_run(&g_target, &g_plan, on_progress, NULL, &erased);
    CHECK(why && !erased && g_writes == before && !g_wrong_port);
    printf("  %s: %s\n", what, why ? why : "NOT REFUSED");
}

static void test_refusals(void) {
    printf("what is refused, before anything is written\n");
    install_disk_t d[PORTS];
    int n = install_find_disks(d, PORTS);
    CHECK(n == 3 && d[0].port == SOURCE && d[1].port == OTHER && d[2].port == TARGET);
    CHECK(install_find_disks(d, 1) == 1 && install_find_disks(NULL, 3) == 0);
    install_find_disks(d, PORTS);
    CHECK(install_refusal(&d[0]) && !install_refusal(&d[2]) && install_refusal(NULL));
    g_target = d[2];

    install_disk_t keep = g_target;
    g_target = d[0]; refuse("the running disk");
    g_target = keep; g_target.port = 99; refuse("no such port");
    g_target = keep; g_target.port = -1; refuse("a negative port");
    g_target = keep; g_running = TARGET; refuse("running from the target"); g_running = -1; refuse("nothing at /");
    g_running = SOURCE;
    g_guard = 1; refuse("write protection"); g_guard = 0;
    g_no_random = 1; refuse("no random numbers"); g_no_random = 0;
    g_disk[TARGET].serial = "OTHER"; refuse("another disk on the port"); g_disk[TARGET].serial = "T-1";
    g_disk[TARGET].sectors--; refuse("another size"); g_disk[TARGET].sectors++;
    g_target.sectors = 1000; refuse("a small disk"); g_target = keep;
    install_plan_t p = g_plan;
    g_plan.items = NULL; refuse("no plan"); g_plan = p;
    g_plan.count--; refuse("a plan without the loader"); g_plan = p;
    g_plan.system_bytes = 1ull << 40; refuse("too much to copy"); g_plan = p;
    g_plan.efi_bytes = 500u << 20; refuse("too much for the EFI partition"); g_plan = p;
}

static void test_plan(void) {
    printf("the plan\n");
    install_plan_t p;
    g_filling = 1;                                  /* the renames are the test's */
    for (int i = 0; i < 3; i++) {
        CHECK(vfs_rename(FILES[i].path, "/EFI/BOOT/away") == VFS_OK);
        CHECK(install_plan_make(&p) != NULL);
        install_plan_free(&p);
        CHECK(vfs_rename("/EFI/BOOT/away", FILES[i].path) == VFS_OK);
    }
    g_filling = 0;
    CHECK(install_plan_make(NULL) != NULL);
    CHECK(install_plan_make(&g_plan) == NULL && g_plan.count > 20);
    for (uint32_t i = 0; i < g_plan.count; i++)
        for (int k = 0; k < N_PERSONAL; k++) CHECK(strcmp(g_plan.items[i].path, PERSONAL[k]) != 0);
}

/* Standard tools read the result. @file is the disk. */
static void test_tools(const char *file) {
    char cmd[1024];
    if (system("command -v sgdisk >/dev/null && command -v fsck.fat >/dev/null") != 0) {
        printf("  SKIPPED: sgdisk or fsck.fat is not installed\n");
        return;
    }
    msync(g_disk[TARGET].data, SECTORS * 512, MS_SYNC);
    snprintf(cmd, sizeof(cmd), "sgdisk -v '%s' > '%s.txt' 2>&1 && grep -q 'No problems found' '%s.txt' && sgdisk -p '%s'", file, file, file, file);
    CHECK(system(cmd) == 0);
    snprintf(cmd, sizeof(cmd), "dd if='%s' of='%s.efi' bs=1M skip=1 count=512 conv=sparse status=none && fsck.fat -n -v '%s.efi' > '%s.txt' 2>&1", file, file, file, file);
    int rc = system(cmd);
    CHECK(rc == 0);
    snprintf(cmd, sizeof(cmd), "grep -q '32 bits/entry\\|FAT32\\|32-bit\\|4 bytes per FAT\\|32 bit' '%s.txt' || true; tail -3 '%s.txt'; [ %d = 0 ] || cat '%s.txt'", file, file, rc, file);
    (void)!system(cmd);
    snprintf(cmd, sizeof(cmd), "rm -f '%s.efi' '%s.txt'", file, file);
    (void)!system(cmd);
}

static void test_install(const char *file) {
    printf("installing\n");
    int erased = 0;
    int64_t blocks = g_blocks;
    const char *why = go(&erased);
    if (why) printf("%s\n%s\n", why, g_log);
    CHECK(!why && erased && g_percent == 100);
    CHECK(g_blocks == blocks + 9);                  /* three mounts; the root nodes stay (nxfs_unmount) */
    CHECK(starts() == 1);
    test_tools(file);

    gpt_table_t t, again;
    CHECK(new_mount(&t) == 1);
    CHECK(t.part[0].first_lba == NEOLYX_ESP_FIRST_LBA && t.part[0].last_lba - t.part[0].first_lba + 1 == NEOLYX_ESP_SECTORS);
    CHECK(t.part[1].first_lba % NEOLYX_PART_ALIGN == 0 && t.part[1].last_lba == t.last_usable);
    for (int i = 0; i < N_PERSONAL; i++) {
        char p[256];
        snprintf(p, sizeof(p), "/new%s", PERSONAL[i]); CHECK(!exists(p));
        snprintf(p, sizeof(p), "/new-efi%s", PERSONAL[i]); CHECK(!exists(p));
    }
    CHECK(exists("/new/Users/Shared") && exists("/new/tmp") && exists("/new/EFI") && exists("/new/Library/Logs") && exists("/new/Applications"));
    CHECK(!exists("/new-efi/EFI/BOOT/BOOTX64.NEW") && !exists("/new/EFI/BOOT"));
    uint64_t n = 0;
    uint8_t *log = get_file("/new-efi/EFI/NEOLYX/boot.log", &n);
    CHECK(log && n == 65536 && log[0] == ' ' && log[65534] == ' ' && log[65535] == '\n');
    free(log);
    /* somebody uses it */
    CHECK(vfs_makedirs("/new/Users/bob/Documents", 0755) == VFS_OK && put_file("/new/Users/bob/Documents/old.txt", 5000));
    new_unmount();

    printf("again, over the first one\n");
    CHECK(go(&erased) == NULL && new_mount(&again) == 1);
    CHECK(!exists("/new/Users/bob") && complete());
    new_unmount();
    CHECK(memcmp(t.disk_guid, again.disk_guid, 16) && memcmp(t.part[0].guid, again.part[0].guid, 16) &&
          memcmp(t.part[1].guid, again.part[1].guid, 16) && memcmp(t.part[0].guid, t.part[1].guid, 16));
}

/* Places to stop at: all of the last ones, where the loader gets its name, and some of all others */
static uint64_t next_place(uint64_t at, uint64_t total) {
    if (at + 40 >= total) return at + 1;
    uint64_t n = at < 40 ? at + 1 + (uint64_t)rand() % 6 : at + 1 + (uint64_t)rand() % (total / 30);
    return n + 40 > total ? total - 40 : n;
}

static void test_trouble(void) {
    int erased;
    CHECK(go(&erased) == NULL);
    uint64_t total = g_writes;
    printf("%llu writes; stopping at some of them\n", (unsigned long long)total);
    int cuts = 0, late = 0, fails = 0;
    for (uint64_t at = 1; at <= total; at = next_place(at, total)) {
        g_cut_at = at;
        const char *why = go(&erased);
        g_cut_at = 0;
        g_cut = 0;                                  /* the power is back */
        int s = starts();
        if (s < 0 || !why) { printf("  power cut at write %llu: %s\n", (unsigned long long)at, why ? "half a system starts" : "not noticed"); }
        CHECK(why != NULL && s >= 0);
        late += s == 1;
        cuts++;
    }
    CHECK(late < 40);                               /* only at the very end */
    for (uint64_t at = 1; at <= total; at = next_place(at, total)) {
        g_fail_at = at;
        const char *why = go(&erased);
        g_fail_at = 0;
        fails++;
        /* Two writes do not count, and FAT says so in the log: the free count
         * is a hint, and a mark left after a finished move ends at the next use */
        if (!why && (strstr(g_log, "cannot store the free cluster count") || strstr(g_log, "Move mark left on an entry"))) {
            CHECK(starts() == 1);
            continue;
        }
        CHECK(why != NULL);
        if (at > 1 && starts() != 0) {              /* before the first write the old system is still there */ printf("  write %llu failed, but the disk starts\n", (unsigned long long)at); CHECK(0); }
    }
    printf("%d power cuts (%d after the disk was complete), %d failed writes\n", cuts, late, fails);

    printf("a disk that forgets\n");
    static const uint64_t places[] = { 0, 1, SECTORS - 1, NEOLYX_ESP_FIRST_LBA + 32 + 2048 + 8 * 200, NEOLYX_ESP_FIRST_LBA + 32 + 2048 + 8 * 40, NEOLYX_ESP_FIRST_LBA + NEOLYX_ESP_SECTORS };
    for (int i = 0; i < 6; i++) {
        g_bad_sector = places[i];
        const char *why = go(&erased);
        g_bad_sector = UINT64_MAX;
        CHECK(why != NULL);
        CHECK(starts() == 0);
    }
    CHECK(go(&erased) == NULL && starts() == 1);    /* and then it works */
}

/* Leaks are counted in test_install() */
const char *__asan_default_options(void) { return "detect_leaks=0"; }

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    char file[512];
    snprintf(file, sizeof(file), "%s/neolyx-install-XXXXXX", argc > 1 ? argv[1] : "/tmp");
    int fd = mkstemp(file);
    if (fd < 0 || ftruncate(fd, (off_t)(SECTORS * 512)) != 0) { perror(file); return 1; }
    g_disk[TARGET].data = mmap(NULL, SECTORS * 512, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    g_disk[SOURCE].data = calloc(SOURCE_SECTORS, 512);
    g_disk[OTHER].data = calloc(2048, 512);
    if (g_disk[TARGET].data == MAP_FAILED || !g_disk[SOURCE].data || !g_disk[OTHER].data) { unlink(file); return 1; }
    g_disk[TARGET].sectors = SECTORS;           g_disk[TARGET].model = "TEST DISK"; g_disk[TARGET].serial = "T-1";
    g_disk[SOURCE].sectors = SOURCE_SECTORS;    g_disk[SOURCE].model = "INSTALL";   g_disk[SOURCE].serial = "S-1";
    g_disk[OTHER].sectors = 2048;               g_disk[OTHER].model = "PHOTOS";     g_disk[OTHER].serial = "O-1";
    srand(695);

    vfs_init();
    fat_init();
    nxfs_init();
    ahci_block_init();
    if (make_source() != 0) { printf("cannot make the install disk\n%s\nRESULT: FAIL\n", g_log); unlink(file); return 1; }
    test_plan();
    test_refusals();
    test_install(file);
    test_trouble();
    install_plan_free(&g_plan);
    vfs_unmount("/");
    munmap(g_disk[TARGET].data, SECTORS * 512);
    close(fd);
    unlink(file);
    printf("%d checks, %d failed\nRESULT: %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
