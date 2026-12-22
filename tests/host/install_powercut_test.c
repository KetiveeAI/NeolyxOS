/*
 * Host power-cut test for installing apps: the real install engine
 * (sdk/nxpkg/nxinstall.c) on the real VFS and FAT driver
 * (kernel/src/fs/vfs.c, fat.c) on a simulated disk with a volatile write
 * cache.
 *
 * One install is run and every sector write and cache flush is recorded.
 * Then the power is cut after every single write, in two ways:
 *   ordered    the disk holds exactly the writes up to the cut;
 *   reordered  the disk holds every write before the last flush, and an
 *              arbitrary part of the ones after it (what a drive with a
 *              write cache may do).
 * After each cut the volume is mounted again and checked:
 *   - before anything is repaired, the app's name shows the old version,
 *     the new version or nothing, never a partial bundle;
 *   - after nxinstall_recover() the same holds, an update never ends with
 *     no app, no staging or previous folder is left, other files are
 *     untouched and no two files share a cluster;
 *   - installing again works.
 * The recovery itself is cut at every write too, and disk errors (a write
 * or a flush that fails) are injected at every step.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/sip.h"
#include "nxpkg.h"
#include "nxinstall.h"
#include "nxsign.h"
#include <nxcrypto/curve25519.h>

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

#define SECTORS_MAX (4u * 70000 + 2000)
static uint8_t (*disk)[512];           /* what the driver reads: cache and media */
static uint8_t (*saved)[512];          /* sectors as they were at disk_mark() */
static uint8_t *is_dirty;
static uint32_t dirty[SECTORS_MAX];
static uint32_t dirty_count;

typedef struct { uint32_t sector; uint8_t data[512]; } wr_t;     /* sector 0xFFFFFFFF = flush */
#define FLUSH_MARK 0xFFFFFFFFu
#define LOG_MAX 20000
typedef struct { wr_t *w; uint32_t n; } wlog_t;
static wlog_t *recording;

static uint32_t disk_ops;              /* writes and flushes since the last reset */
static uint32_t fail_from, fail_count; /* these operations fail; 0 = none */

static void disk_put(uint32_t sector, const void *data) {
    if (!is_dirty[sector]) {
        is_dirty[sector] = 1;
        memcpy(saved[sector], disk[sector], 512);
        dirty[dirty_count++] = sector;
    }
    memcpy(disk[sector], data, 512);
}

/* The state disk_revert() goes back to is the one now on the disk */
static void disk_mark(void) {
    for (uint32_t i = 0; i < dirty_count; i++) is_dirty[dirty[i]] = 0;
    dirty_count = 0;
}

static void disk_revert(void) {
    for (uint32_t i = 0; i < dirty_count; i++) {
        memcpy(disk[dirty[i]], saved[dirty[i]], 512);
        is_dirty[dirty[i]] = 0;
    }
    dirty_count = 0;
}

static void record(uint32_t sector, const void *data) {
    if (!recording) return;
    if (recording->n >= LOG_MAX) { printf("[POWERCUT] write log full\nRESULT: FAIL\n"); exit(1); }
    wr_t *w = &recording->w[recording->n++];
    w->sector = sector;
    if (data) memcpy(w->data, data, 512);
}

static int op_fails(void) {
    disk_ops++;
    return fail_from && disk_ops >= fail_from && disk_ops - fail_from < fail_count;
}

int ahci_read(int port, uint64_t sector, uint32_t count, void *buffer) {
    (void)port;
    if (sector + count > SECTORS_MAX) return -1;
    memcpy(buffer, disk[sector], (size_t)count * 512);
    return 0;
}

int ahci_write(int port, uint64_t sector, uint32_t count, const void *buffer) {
    (void)port;
    if (sector + count > SECTORS_MAX) return -1;
    if (op_fails()) return -1;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *d = (const uint8_t *)buffer + (size_t)i * 512;
        record((uint32_t)sector + i, d);
        disk_put((uint32_t)sector + i, d);
    }
    return 0;
}

int ahci_flush(int port) {
    (void)port;
    if (op_fails()) return -1;
    record(FLUSH_MARK, NULL);
    return 0;
}

/* ============ Volume ============ */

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

static int volume_sound(void) {
    memset(used, 0, sizeof(used));
    return claim(2) > 0 && sound_dir(2, 0);
}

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

static int write_all(const char *path, const void *data, uint32_t size, uint32_t mode) {
    vfs_file_t *f = vfs_open(path, VFS_O_WRONLY | VFS_O_CREATE | mode);
    if (!f) return -1;
    int ok = size == 0 || vfs_write(f, data, size) == (int64_t)size;
    vfs_close(f);
    return ok ? 0 : -1;
}

static int is_text(const char *path, const char *text) {
    uint8_t b[256];
    long n = read_all(path, b, sizeof(b));
    return n == (long)strlen(text) && memcmp(b, text, (size_t)n) == 0;
}

/* ============ Engine callbacks: as in desktop/shell/app_install.c ============ */

static int cb_kind(void *ctx, const char *path) {
    (void)ctx;
    vfs_node_t *n = vfs_resolve(path);
    return !n ? NXINSTALL_KIND_NONE : n->type == VFS_DIRECTORY ? NXINSTALL_KIND_DIR : NXINSTALL_KIND_FILE;
}
static int cb_mkdir(void *ctx, const char *path) {
    (void)ctx;
    return vfs_create(path, VFS_DIRECTORY, 0755) == VFS_OK ? 0 : -1;
}
static int cb_write(void *ctx, const char *path, const uint8_t *data, uint32_t size, int exec) {
    (void)ctx; (void)exec;
    if (write_all(path, data, size, VFS_O_EXCL) == 0) return 0;
    (void)vfs_unlink(path);
    return -1;
}
static long cb_read(void *ctx, const char *path, uint8_t *buf, uint32_t cap) {
    (void)ctx;
    return read_all(path, buf, cap);
}
static int cb_rename(void *ctx, const char *from, const char *to) {
    (void)ctx;
    return vfs_rename(from, to) == VFS_OK ? 0 : -1;
}
static int cb_remove_tree(void *ctx, const char *path) {
    vfs_node_t *n = vfs_resolve(path);
    if (!n) return 0;
    int r = vfs_unlink(path);
    if (r == VFS_OK) return 0;
    if (n->type != VFS_DIRECTORY || r != VFS_ERR_NOT_EMPTY) return -1;
    for (;;) {
        static vfs_dirent_t e[64];
        uint32_t count = 0;
        int removed = 0;
        if (vfs_readdir(path, e, 64, &count) != VFS_OK) return -1;
        char names[64][VFS_NAME_MAX + 1];
        for (uint32_t i = 0; i < count; i++) memcpy(names[i], e[i].name, sizeof(names[i]));
        for (uint32_t i = 0; i < count; i++) {
            if (!strcmp(names[i], ".") || !strcmp(names[i], "..")) continue;
            char child[NXINSTALL_PATH_MAX];
            if (snprintf(child, sizeof(child), "%s/%s", path, names[i]) >= (int)sizeof(child)) return -1;
            if (cb_remove_tree(ctx, child) != 0) return -1;
            removed++;
        }
        if (!removed) break;
    }
    return vfs_unlink(path) == VFS_OK ? 0 : -1;
}
static int cb_flush(void *ctx, const char *path) {
    (void)ctx;
    vfs_file_t *f = vfs_open(path, VFS_O_RDONLY);
    if (!f) return -1;
    int r = vfs_sync_node(f->node);
    vfs_close(f);
    return r == VFS_OK ? 0 : -1;
}
static int cb_find(void *ctx, const char *dir, const char *prefix, uint32_t skip, char *name, uint32_t cap) {
    (void)ctx;
    static vfs_dirent_t e[256];
    uint32_t count = 0;
    if (vfs_readdir(dir, e, 256, &count) != VFS_OK) return -1;
    for (uint32_t i = 0; i < count; i++) {
        if (strncmp(e[i].name, prefix, strlen(prefix)) != 0 || strlen(e[i].name) >= cap) continue;
        if (skip) { skip--; continue; }
        strcpy(name, e[i].name);
        return 1;
    }
    return 0;
}
/*
 * The desktop appends each line to a file on the same volume. That file is
 * not flushed: with a reordering disk its own last lines, like any file
 * being written at a power cut, can be left pointing at free clusters (FAT
 * has no journal). That is not about installs, so the reordered cuts run
 * without the log file and the ordered ones with it.
 */
static int log_file;
static void cb_log(void *ctx, const char *line) {
    (void)ctx;
    if (!log_file) return;
    if (verbose) printf("  %s\n", line);
    (void)write_all("/Library/install.log", line, (uint32_t)strlen(line), VFS_O_APPEND);
}

static const nxinstall_fs_t FS = {
    NULL, cb_kind, cb_mkdir, cb_write, cb_read, cb_rename, cb_remove_tree, cb_flush, cb_find, cb_log
};

/* ============ Packages: two versions of one app ============ */

#define PROG_SIZE 3000
#define APP "/Applications/Hello World.app"
typedef struct {
    char manifest[512];
    uint8_t prog[PROG_SIZE];
    uint8_t data[1500];
    uint8_t pkg[16384];
    size_t len;
} version_t;
static version_t old_v, new_v;
static nxsign_key_t key;
static uint8_t scratch[NXINSTALL_MANIFEST_READ_MAX];

static void make_version(version_t *v, const char *version, uint8_t fill) {
    static const uint8_t seed[32] = { 1, 2, 3 };         /* a test key nobody trusts */
    static const uint8_t icon[] = { 'N', 'X', 'I', 'B', 1, 2, 3 };
    snprintf(v->manifest, sizeof(v->manifest),
             "{\n  \"name\": \"Hello World\",\n  \"version\": \"%s\",\n  \"bundle_id\": \"com.example.hello\",\n"
             "  \"category\": \"Utilities\",\n  \"binary\": \"bin/hello\",\n"
             "  \"icon\": \"resources/hello.nxi\",\n  \"permissions\": []\n}\n", version);
    uint8_t *p = v->prog;
    memset(p, fill, PROG_SIZE);
    memset(p, 0, 120);
    memcpy(p, "\177ELF\2\1\1", 7);
    p[16] = 2; p[18] = 62; p[20] = 1;
    p[26] = 0x40;                      /* entry 0x400000 */
    p[32] = 64; p[52] = 64; p[54] = 56; p[56] = 1;
    p[64] = 1; p[68] = 5; p[82] = 0x40;
    p[96] = PROG_SIZE & 0xFF; p[97] = PROG_SIZE >> 8;
    p[104] = p[96]; p[105] = p[97];
    memset(v->data, fill ^ 0x55, sizeof(v->data));
    const nxpkg_input_t files[] = {
        { "bin/hello", v->prog, PROG_SIZE, NXPKG_MODE_EXEC },
        { "manifest.npa", (const uint8_t *)v->manifest, (uint32_t)strlen(v->manifest), NXPKG_MODE_FILE },
        { "resources/a long resource name.dat", v->data, sizeof(v->data), NXPKG_MODE_FILE },
        { "resources/hello.nxi", icon, sizeof(icon), NXPKG_MODE_FILE },
    };
    static uint8_t tmp[16384];
    size_t n = 0;
    if (nxpkg_write((const uint8_t *)v->manifest, (uint32_t)strlen(v->manifest), files, 4, tmp, sizeof(tmp), &n) != NXPKG_OK ||
        nxsign_sign(tmp, n, seed, v->pkg, sizeof(v->pkg), &v->len) != NXSIGN_OK) {
        printf("[POWERCUT] cannot build the test package\nRESULT: FAIL\n");
        exit(1);
    }
    uint8_t pub[32];
    nxc_ed25519_public(pub, seed);
    nxsign_key_init(&key, pub, "test");
}

static nxinstall_status_t install(const version_t *v, nxinstall_result_t *r, char *err) {
    return nxinstall_package(v->pkg, v->len, "/Applications", &key, 1, &FS, scratch, r, err);
}

static int is_version(const version_t *v) {
    static uint8_t b[8192];
    return read_all(APP "/manifest.npa", b, sizeof(b)) == (long)strlen(v->manifest) &&
           memcmp(b, v->manifest, strlen(v->manifest)) == 0 &&
           read_all(APP "/bin/hello", b, sizeof(b)) == PROG_SIZE && memcmp(b, v->prog, PROG_SIZE) == 0 &&
           read_all(APP "/resources/a long resource name.dat", b, sizeof(b)) == (long)sizeof(v->data) &&
           memcmp(b, v->data, sizeof(v->data)) == 0 &&
           read_all(APP "/resources/hello.nxi", b, sizeof(b)) == 7;
}

/* What the app's name shows: 0 nothing, 1 old, 2 new, -1 a partial bundle */
static int app_state(void) {
    if (!vfs_resolve(APP)) return 0;
    return is_version(&old_v) ? 1 : is_version(&new_v) ? 2 : -1;
}

static int leftovers(void) {
    char name[96];
    return cb_find(NULL, "/Applications", ".", 0, name, sizeof(name)) == 1 &&
           (strncmp(name, ".staging-", 9) == 0 || strncmp(name, ".previous-", 10) == 0 ||
            cb_find(NULL, "/Applications", ".staging-", 0, name, sizeof(name)) == 1 ||
            cb_find(NULL, "/Applications", ".previous-", 0, name, sizeof(name)) == 1);
}

static int others_intact(void) {
    return is_text("/Applications/Other.app/manifest.npa", "other app") &&
           is_text("/Library/keep.txt", "keep this file");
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

static int seen[3];

static void check_after_cut(const char *what, uint32_t k, int mode, int updating, int before) {
    int s = app_state();
    CHECK(s >= 0, "%s, cut %u mode %d%s: a partial bundle has the app's name", what, k, mode, before ? ", before repair" : "");
    if (before) return;
    if (s >= 0) seen[s]++;
    if (updating) CHECK(s != 0, "%s, cut %u mode %d: the app is gone", what, k, mode);
    else CHECK(s != 1, "%s, cut %u mode %d: unexpected version", what, k, mode);
    CHECK(!leftovers(), "%s, cut %u mode %d: leftovers after repair", what, k, mode);
    CHECK(others_intact(), "%s, cut %u mode %d: another file was damaged", what, k, mode);
    CHECK(volume_sound(), "%s, cut %u mode %d: the volume is damaged", what, k, mode);
}

static wlog_t main_log, rec_log;

static void run_cuts(const char *what, int updating, int reordered) {
    log_file = !reordered;
    /* The volume before the install */
    make_volume(spc);
    boot();
    nxinstall_result_t r;
    char err[NXAPP_ERROR_MAX];
    vfs_create("/Applications", VFS_DIRECTORY, 0755);
    vfs_create("/Library", VFS_DIRECTORY, 0755);
    vfs_create("/Applications/Other.app", VFS_DIRECTORY, 0755);
    write_all("/Applications/Other.app/manifest.npa", "other app", 9, 0);
    write_all("/Library/keep.txt", "keep this file", 14, 0);
    if (updating) CHECK(install(&old_v, &r, err) == NXINSTALL_OK, "%s: first version installs: %s", what, err);
    CHECK(volume_sound(), "%s: volume sound before", what);
    disk_mark();

    /* Record one whole install */
    main_log.n = 0;
    recording = &main_log;
    disk_ops = 0;
    CHECK(install(&new_v, &r, err) == NXINSTALL_OK && r.changed == 1, "%s: installs: %s", what, err);
    recording = NULL;
    uint32_t ops = disk_ops;
    CHECK(app_state() == 2 && !leftovers() && volume_sound(), "%s: result", what);
    disk_revert();

    memset(seen, 0, sizeof(seen));
    uint32_t rec_cuts = 0;
    for (uint32_t k = 0; k <= main_log.n; k++) {
        for (int mode = reordered; mode < (reordered ? 10 : 1); mode++) {
            uint32_t rng_cut = rng;
            cut(&main_log, k, mode);
            boot();
            check_after_cut(what, k, mode, updating, 1);
            if (mode == 0) {
                /* Other programs write before the desktop repairs */
                write_all("/Library/boot.txt", "written at boot", 15, 0);
            }
            rec_log.n = 0;
            recording = &rec_log;
            uint32_t failed = 0;
            CHECK(nxinstall_recover("/Applications", &FS, scratch, NULL, &failed) == NXINSTALL_OK && failed == 0,
                  "%s, cut %u mode %d: repair reported a failure", what, k, mode);
            recording = NULL;
            check_after_cut(what, k, mode, updating, 0);
            if (mode == 0) CHECK(is_text("/Library/boot.txt", "written at boot"), "%s, cut %u: boot file damaged", what, k);

            if (mode == 0 || mode == 3) {
                CHECK(install(&new_v, &r, err) == NXINSTALL_OK && app_state() == 2 && volume_sound(),
                      "%s, cut %u mode %d: cannot install afterwards: %s", what, k, mode, err);
            }
            disk_revert();

            /* The power goes again while repairing */
            if ((mode == 0 || mode == 3) && k % 5 == 0) {
                for (uint32_t j = 0; j <= rec_log.n; j++) {
                    rng = rng_cut;     /* the same disk the repair started from */
                    cut(&main_log, k, mode);
                    boot();
                    if (mode == 0) write_all("/Library/boot.txt", "written at boot", 15, 0);
                    cut(&rec_log, j, mode);
                    boot();
                    check_after_cut("repair cut", j, mode, updating, 1);
                    CHECK(nxinstall_recover("/Applications", &FS, scratch, NULL, NULL) == NXINSTALL_OK,
                          "repair cut %u mode %d: second repair", j, mode);
                    check_after_cut("repair cut", j, mode, updating, 0);
                    disk_revert();
                    rec_cuts++;
                }
            }
        }
    }
    printf("[POWERCUT] %s, %u-sector clusters, %s: %u disk operations, %d power cuts (%u of them in the repair): "
           "no app %d, old %d, new %d\n", what, spc, reordered ? "reordered" : "ordered", main_log.n,
           seen[0] + seen[1] + seen[2], rec_cuts, seen[0], seen[1], seen[2]);
    CHECK(seen[2] > 0 && seen[updating ? 1 : 0] > 0, "%s: both outcomes were seen", what);

    if (reordered) return;

    /* Disk errors: every operation fails once (count 1) or for good */
    int refused = 0;
    for (uint32_t n = 1; n <= ops; n++) {
        for (int forever = 0; forever < 2; forever++) {
            boot();
            disk_ops = 0;
            fail_from = n;
            fail_count = forever ? 0x7FFFFFFF : 1;
            nxinstall_status_t st = install(&new_v, &r, err);
            fail_from = 0;
            int s = app_state();
            CHECK(s >= 0, "%s, disk error at %u/%d: partial bundle", what, n, forever);
            if (st == NXINSTALL_OK) {
                CHECK(s == 2, "%s, disk error at %u/%d: reported installed but is not", what, n, forever);
            } else {
                refused++;
                CHECK(err[0] != '\0', "%s, disk error at %u/%d: no message", what, n, forever);
                if (!r.changed) CHECK(s == (updating ? 1 : 0), "%s, disk error at %u/%d: says unchanged but is not", what, n, forever);
            }
            boot();
            CHECK(nxinstall_recover("/Applications", &FS, scratch, NULL, NULL) == NXINSTALL_OK, "%s, disk error at %u/%d: repair", what, n, forever);
            check_after_cut("disk error", n, forever, updating, 0);
            disk_revert();
        }
    }
    CHECK(refused > 0, "%s: disk errors were reported", what);
}

int main(int argc, char **argv) {
    verbose = argc > 1 && strcmp(argv[1], "-v") == 0;
    arena = malloc(ARENA_SIZE);
    disk = calloc(SECTORS_MAX, 512);
    saved = calloc(SECTORS_MAX, 512);
    is_dirty = calloc(SECTORS_MAX, 1);
    main_log.w = malloc(sizeof(wr_t) * LOG_MAX);
    rec_log.w = malloc(sizeof(wr_t) * LOG_MAX);
    if (!arena || !disk || !saved || !is_dirty || !main_log.w || !rec_log.w) {
        printf("[POWERCUT] out of memory\nRESULT: FAIL\n");
        return 1;
    }
    make_version(&old_v, "1.0.0", 0x11);
    make_version(&new_v, "2.0.0", 0x22);
    static const uint32_t sizes[2] = { 1, 4 };
    for (int i = 0; i < 2; i++) {
        spc = sizes[i];
        for (int reordered = 0; reordered < 2; reordered++) {
            run_cuts("first install", 0, reordered);
            run_cuts("update", 1, reordered);
        }
    }
    printf("[POWERCUT] %d checks, %d failures\n", checks, failures);
    printf("RESULT: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
