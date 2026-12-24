/*
 * NeolyxOS - Erase and Start Over: file calls. See erase.h.
 *
 * The desktop process may change these folders under System Integrity
 * Protection; other programs may not (kernel/src/fs/sip.c).
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include "../include/erase_fs.h"
#include "../include/nxsyscall.h"

extern void serial_puts(const char *s);

#define NX_E_NOSPC     28       /* kernel/include/core/syscall.h */
#define SYS_STATFS_NR  37
#define SYS_FS_RECLAIM_NR 104   /* docs/kernel/proposals/fs-reclaim.md */

/* kernel/include/core/nx_file.h, nx_statfs_t version 1 */
typedef struct {
    uint32_t size, version, block_size, flags;
    uint64_t total_blocks, free_blocks;
    char     fs_type[16], mount_path[64];
} statfs_t;
_Static_assert(sizeof(statfs_t) == 112, "nx_statfs_t v1 is 112 bytes");

static uint8_t       g_zeros[ERASE_CHUNK];
static nx_dirent_t   g_dir[ERASE_BATCH];
static erase_entry_t g_scratch[ERASE_BATCH];

static int fs_list(void *ctx, const char *dir, erase_entry_t *e, int max) {
    (void)ctx;
    uint32_t count = 0;
    if (max > ERASE_BATCH) max = ERASE_BATCH;
    int rc = nx_readdir(dir, g_dir, (uint32_t)max, &count);
    if (rc == -NX_E_NOENT) return ERASE_NONE;
    if (rc != 0) return ERASE_FAIL;
    if (count > (uint32_t)max) count = (uint32_t)max;
    for (uint32_t i = 0; i < count; i++) {
        int k = 0;
        for (; k < ERASE_NAME_MAX - 1 && g_dir[i].name[k]; k++) e[i].name[k] = g_dir[i].name[k];
        e[i].name[k] = '\0';
        e[i].dir = g_dir[i].type == NX_DIRENT_DIR;
        e[i].size = g_dir[i].size;
    }
    return (int)count;
}

static int fs_remove(void *ctx, const char *path) {
    (void)ctx;
    int rc = nx_remove(path);
    return rc == NX_FS_OK ? ERASE_OK : rc == NX_FS_NOT_FOUND ? ERASE_NONE : ERASE_FAIL;
}

static int fs_mkdir(void *ctx, const char *path) {
    (void)ctx;
    int rc = nx_mkdir(path);
    return rc == NX_FS_OK || rc == NX_FS_EXISTS ? ERASE_OK : ERASE_FAIL;
}

static int fs_zero(void *ctx, const char *path, uint64_t offset, uint32_t size, int create) {
    (void)ctx;
    if (size > sizeof(g_zeros)) return ERASE_FAIL;
    int64_t fd = nx_open(path, O_WRONLY | (create ? O_CREAT : 0));
    if (fd < 0) return fd == -NX_E_NOSPC ? ERASE_FULL : ERASE_FAIL;
    int rc = nx_seek((int)fd, (int64_t)offset, 0) == (int64_t)offset ? ERASE_OK : ERASE_FAIL;
    for (uint32_t done = 0; rc == ERASE_OK && done < size; ) {
        int64_t n = nx_write((int)fd, g_zeros, size - done);
        if (n == -NX_E_NOSPC) rc = ERASE_FULL;
        else if (n <= 0) rc = ERASE_FAIL;
        else done += (uint32_t)n;
    }
    if (nx_close((int)fd) != 0 && rc == ERASE_OK) rc = ERASE_FAIL;
    return rc;
}

/* fsync writes out the whole volume; "/" is on it whichever disk layout this
 * computer has */
static int fs_flush(void *ctx) {
    (void)ctx;
    int fd = nx_open("/", O_RDONLY);
    if (fd < 0) return ERASE_FAIL;
    int rc = nx_fsync(fd);
    if (nx_close(fd) != 0) rc = -1;
    return rc == 0 ? ERASE_OK : ERASE_FAIL;
}

/* The volume of "/": it has the filler files too */
static int fs_reclaim(void *ctx, uint64_t *at) {
    (void)ctx;
    int64_t next = syscall2(SYS_FS_RECLAIM_NR, (int64_t)"/", (int64_t)*at);
    if (next < 0 || (next > 0 && (uint64_t)next <= *at)) {
        serial_puts("[ERASE] WARNING: lost space could not be freed\n");
        return ERASE_FAIL;
    }
    *at = (uint64_t)next;
    return ERASE_OK;
}

static uint64_t fs_free(void *ctx) {
    (void)ctx;
    static statfs_t s;
    s.size = sizeof(s);
    if (syscall2(SYS_STATFS_NR, (int64_t)"/", (int64_t)&s) < 0 || s.free_blocks == ~0ull) return 0;
    return s.free_blocks * s.block_size;
}

const erase_fs_t *erase_fs(void) {
    static const erase_fs_t fs = { 0, fs_list, fs_remove, fs_mkdir, fs_zero, fs_flush, fs_reclaim, fs_free };
    return &fs;
}

erase_entry_t *erase_scratch(void) { return g_scratch; }
