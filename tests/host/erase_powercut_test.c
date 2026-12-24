/*
 * Host test: does Erase and Start Over (desktop/shell/erase.c) leave anything
 * of an old file on the disk? The real VFS and file system (FAT32, or NXFS
 * with POWERCUT_NXFS) on the simulated disk of powercut_disk.h.
 *
 * A private file is written, shortened or deleted, and the power is cut in the
 * middle, which can leave blocks that are in use and belong to no file. After
 * the next start everything is erased, and then the whole disk is searched for
 * the bytes of the file. The same is done without freeing lost space first:
 * that must find some, or the test would prove nothing.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include "fs/vfs.h"
#include "fs/fat.h"
#include "powercut_disk.h"
#include "erase.h"

#define SECRET "Patient 4711: private. "        /* 23 bytes: every sector holds it whole */
#define SECRET_SIZE (40u * 4096)

static uint8_t io[ERASE_CHUNK];

/* ============ The file calls of erase_fs.c, on the VFS ============ */

static int result(int rc) { return rc == VFS_OK ? ERASE_OK : rc == VFS_ERR_NOT_FOUND ? ERASE_NONE : ERASE_FAIL; }

static int f_list(void *c, const char *dir, erase_entry_t *e, int max) {
    (void)c;
    static vfs_dirent_t d[ERASE_BATCH];
    uint32_t n = 0;
    int rc = vfs_readdir(dir, d, (uint32_t)max, &n);
    if (rc != VFS_OK) return result(rc);
    for (uint32_t i = 0; i < n; i++) {
        snprintf(e[i].name, sizeof(e[i].name), "%.255s", d[i].name);
        e[i].dir = d[i].type == VFS_DIRECTORY;
        e[i].size = d[i].size;
    }
    return (int)n;
}
static int f_remove(void *c, const char *path) { (void)c; return result(vfs_unlink(path)); }
static int f_mkdir(void *c, const char *path) {
    (void)c;
    int rc = vfs_create(path, VFS_DIRECTORY, 0755);
    return rc == VFS_ERR_EXIST ? ERASE_OK : result(rc);
}
static int f_zero(void *c, const char *path, uint64_t at, uint32_t size, int create) {
    (void)c;
    int err = VFS_OK;
    vfs_file_t *f = vfs_open_ex(path, VFS_O_WRONLY | (create ? VFS_O_CREATE : 0), &err);
    if (!f) return err == VFS_ERR_NO_SPACE ? ERASE_FULL : ERASE_FAIL;
    memset(io, 0, size);
    int rc = vfs_seek(f, (int64_t)at, VFS_SEEK_SET) == (int64_t)at ? ERASE_OK : ERASE_FAIL;
    for (uint32_t done = 0; rc == ERASE_OK && done < size; ) {
        int64_t n = vfs_write(f, io, size - done);
        if (n == VFS_ERR_NO_SPACE) rc = ERASE_FULL;
        else if (n <= 0) rc = ERASE_FAIL;
        else done += (uint32_t)n;
    }
    vfs_close(f);
    return rc;
}
static int f_flush(void *c) { (void)c; return vfs_sync_all(NULL) == VFS_OK ? ERASE_OK : ERASE_FAIL; }
static int f_reclaim(void *c, uint64_t *at) {
    (void)c;
    vfs_reclaim_t r;
    if (vfs_reclaim("/", *at, &r) != VFS_OK) return ERASE_FAIL;
    *at = r.next;
    return ERASE_OK;
}
static int f_no_reclaim(void *c, uint64_t *at) { (void)c; *at = 0; return ERASE_OK; }

/* ============ The file ============ */

static uint32_t find_secret(void) {
    uint32_t n = 0;
    for (uint32_t s = 0; s < SECTORS_MAX; s++) n += memmem(disk[s], UNIT, SECRET, sizeof(SECRET) - 1) != NULL;
    return n;
}

static int put_secret(void) {
    static uint8_t text[SECRET_SIZE];
    for (uint32_t i = 0; i < SECRET_SIZE; i++) text[i] = (uint8_t)SECRET[i % (sizeof(SECRET) - 1)];
    return write_all("/Users/ana/file.txt", text, SECRET_SIZE, 0);
}
static int op_write(void) { return put_secret(); }
static int op_delete(void) { return vfs_unlink("/Users/ana/file.txt") == VFS_OK ? 0 : -1; }
static int op_empty(void) { return write_all("/Users/ana/file.txt", "", 0, VFS_O_TRUNC); }

static void prepare(int with_file) {
    static const char *dirs[] = { "/tmp", "/Users", "/Users/ana", "/System", "/System/Config", "/System/Security", "/Library", "/Applications" };
    make_volume(1);
    boot();
    for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) CHECK(vfs_create(dirs[i], VFS_DIRECTORY, 0755) == VFS_OK, "setup: %s", dirs[i]);
    CHECK(write_all("/System/kernel.bin", "the system stays", 16, 0) == 0 && write_all(ERASE_MARKER, "done", 4, 0) == 0 &&
          write_all("/System/Security/accounts.nlc", "ana", 3, 0) == 0, "setup");
    if (with_file) CHECK(put_secret() == 0 && find_secret() > 30, "setup: the private file");
    disk_mark();
}

static uint32_t erase_all(int (*reclaim)(void *, uint64_t *)) {
    const erase_fs_t fs = { 0, f_list, f_remove, f_mkdir, f_zero, f_flush, reclaim, 0 };
    static erase_t e;
    static erase_entry_t scratch[ERASE_BATCH];
    boot();
    erase_init(&e);
    for (int i = 0; i < 1000 && erase_step(&e, &fs, scratch) == ERASE_WORKING; i++) { }
    CHECK(e.state == ERASE_DONE && !e.fill_incomplete, "the erase did not finish (%d, phase %d)", (int)e.state, e.phase);
    CHECK(is_text("/System/kernel.bin", "the system stays"), "the system was damaged");
    CHECK(volume_sound(), "the volume is not sound");
    vfs_dirent_t d[4];
    uint32_t n = 0;
    CHECK(vfs_readdir("/System/Security", d, 4, &n) == VFS_OK && vfs_resolve("/Users/ana") == NULL, "accounts or files are left");
    return find_secret();
}

static void cuts(const char *name, int (*op)(void), int with_file) {
    static wlog_t log;
    if (!log.w) log.w = malloc(sizeof(wr_t) * LOG_MAX);
    if (!log.w) { printf("[POWERCUT] out of memory\nRESULT: FAIL\n"); exit(1); }
    prepare(with_file);
    log.n = 0;
    recording = &log;
    CHECK(op() == 0, "%s: works without a cut", name);
    recording = NULL;
    disk_revert();
    uint32_t tried = 0, without = 0;
    /* Every cut on NXFS. A FAT volume is larger: about 14, and both ends. */
    uint32_t step = UNIT > 512 ? 1 : log.n / 12 + 1;
    for (uint32_t k = 0; k <= log.n; k += k < log.n && k + step > log.n ? log.n - k : step) {
        int mode = (int)(tried % 4);
        uint32_t seed = rng;
        for (int with = 0; with < 2; with++) {
            rng = seed;
            cut(&log, k, mode);
            uint32_t left = erase_all(with ? f_reclaim : f_no_reclaim);
            if (with) CHECK(left == 0, "%s, cut %u of %u, mode %d: %u sectors of the old file are left", name, k, log.n, mode, left);
            else without += left > 0;
            disk_revert();
        }
        tried++;
    }
    printf("[POWERCUT] %-8s %u cuts: old contents on the disk after 0 of them, %u if lost space is not freed\n", name, tried, without);
    CHECK(without > 0, "%s: no cut lost space with old contents, the test proves nothing", name);
}

int main(void) {
    arena = malloc(ARENA_SIZE);
    disk = calloc(SECTORS_MAX, UNIT);
    saved = calloc(SECTORS_MAX, UNIT);
    is_dirty = calloc(SECTORS_MAX, 1);
    if (!arena || !disk || !saved || !is_dirty) { printf("[POWERCUT] out of memory\nRESULT: FAIL\n"); return 1; }
    cuts("write", op_write, 0);
    cuts("delete", op_delete, 1);
    cuts("empty", op_empty, 1);
    printf("[POWERCUT] %d checks, %d failures\nRESULT: %s\n", checks, failures, failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
