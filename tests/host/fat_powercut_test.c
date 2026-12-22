/*
 * Host power-cut test for ordinary file work on FAT32: the real VFS and FAT
 * driver (kernel/src/fs/vfs.c, fat.c) on a simulated disk with a volatile
 * write cache (powercut_disk.h).
 *
 * Each case writes, resizes or moves files. Every sector write and cache
 * flush is recorded, then the power is cut after every single one, in order
 * and reordered, and the volume is mounted again. After each cut:
 *   shared   no file reaches a cluster the FAT lists as free or that another
 *            file owns (two names of one interrupted move are one file);
 *   short    no file is longer than its clusters;
 *   damage   what the user does next harms nothing: files written before the
 *            cut keep their bytes when a new file is written, the new file
 *            keeps its bytes when the interrupted one is written again, and
 *            deleting one of two names leaves the other whole.
 *
 * Build and run from the repository root:
 *   gcc -std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -idirafter kernel/include \
 *       -o /tmp/fat_powercut_test tests/host/fat_powercut_test.c \
 *       kernel/src/fs/fat.c kernel/src/fs/vfs.c
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include "fs/vfs.h"
#include "fs/fat.h"
#include "powercut_disk.h"

#define MODES 14                        /* 0 ordered, 1.. reordered */
#define FILE_MAX (64u * 4 * 512)

static uint32_t bpc;                    /* bytes per cluster */
static uint8_t io[FILE_MAX + 4096];

/* ============ Files with known bytes ============ */

/* Never 0, and different for every file (@id) */
static uint8_t pattern(int id, uint32_t pos) {
    return (uint8_t)(1 + (pos * 7u + (pos >> 8) * 13u + (uint32_t)id * 50u) % 251u);
}

/* Write @size pattern bytes at @at in calls of @chunk bytes */
static int put(const char *path, int id, uint32_t at, uint32_t size, uint32_t chunk, uint32_t mode) {
    vfs_file_t *f = vfs_open(path, VFS_O_WRONLY | VFS_O_CREATE | mode);
    if (!f) return -1;
    int ok = vfs_seek(f, at, VFS_SEEK_SET) == (int64_t)at;
    for (uint32_t done = 0; ok && done < size; ) {
        uint32_t n = size - done < chunk ? size - done : chunk;
        for (uint32_t i = 0; i < n; i++) io[i] = pattern(id, at + done + i);
        ok = vfs_write(f, io, n) == (int64_t)n;
        done += n;
    }
    vfs_close(f);
    return ok ? 0 : -1;
}

static int resize(const char *path, uint64_t size) {
    vfs_file_t *f = vfs_open(path, VFS_O_RDWR);
    if (!f) return -1;
    int rc = vfs_truncate(f, size);
    vfs_close(f);
    return rc == VFS_OK ? 0 : -1;
}

static int is_file(const char *path, int id, uint32_t size) {
    if (read_all(path, io, sizeof(io)) != (long)size) return 0;
    for (uint32_t i = 0; i < size; i++) if (io[i] != pattern(id, i)) return 0;
    return 1;
}

static int exists(const char *path) { return vfs_resolve(path) != NULL; }

/* ============ The volume after a cut ============ */

static uint32_t owner[70002];           /* first cluster of the file that owns it */
static int found_shared, found_short;

static void look(uint32_t first, int depth) {
    for (uint32_t c = first; depth < 8 && c >= 2 && c < clusters + 2; c = fat_entry(c)) {
        fat_dirent_t *de = (fat_dirent_t *)disk[data_start + (c - 2) * spc];
        for (uint32_t i = 0; i < spc * 16; i++) {
            uint8_t f = (uint8_t)de[i].name[0];
            if (f == 0 || f == 0xE5 || f == '.' || de[i].attr == FAT_ATTR_LFN) continue;
            uint32_t start = ((uint32_t)de[i].first_cluster_hi << 16) | de[i].first_cluster_lo;
            uint32_t n = 0;
            int twin = start >= 2 && start < clusters + 2 && owner[start] == start;
            for (uint32_t x = start; start && !twin; n++) {
                if (x < 2 || x >= clusters + 2 || owner[x] || fat_entry(x) == FAT32_FREE) { found_shared = 1; break; }
                owner[x] = start;
                x = fat_entry(x);
                if (x >= FAT32_EOC) { n++; break; }
            }
            if (twin) continue;
            if (de[i].attr & FAT_ATTR_DIRECTORY) look(start, depth + 1);
            else if (de[i].file_size > (uint64_t)n * bpc) found_short = 1;
        }
    }
}

static void examine(void) {
    memset(owner, 0, sizeof(owner));
    found_shared = found_short = 0;
    look(2, 0);
}

/* ============ Cases ============ */

#define F_ID 1
#define KEEP_ID 2
#define NEXT_ID 3
#define KEEP_SIZE (3 * bpc + 100)

/* Use up clusters until the next one taken is @cluster. FAT entries 128 and
 * up are in the next FAT sector, which the drive can write on its own. */
static void fill_up_to(uint32_t cluster) {
    uint32_t next = 2;
    while (fat_entry(next) != FAT32_FREE) next++;
    if (next < cluster) CHECK(resize("/fill.bin", (uint64_t)(cluster - next) * bpc) == 0, "setup: filler");
}

static void setup_none(void) { }
static void setup_near_edge(void) { put("/d1/f.bin", F_ID, 0, 2 * bpc, bpc, 0); fill_up_to(126); }
static void setup_file(void) { put("/d1/f.bin", F_ID, 0, 8 * bpc, bpc, 0); }
static void setup_file_edge(void) { fill_up_to(124); put("/d1/f.bin", F_ID, 0, 8 * bpc, bpc, 0); }
static void setup_dir(void) {
    vfs_create("/d1/sub", VFS_DIRECTORY, 0755);
    put("/d1/sub/f.bin", F_ID, 0, 2 * bpc, bpc, 0);
}

static int op_create(void) { return put("/d1/f.bin", F_ID, 0, 6 * bpc, bpc, 0); }
static int op_create_small(void) { return put("/d1/f.bin", F_ID, 0, 6 * bpc, bpc / 3, 0); }
static int op_append(void) { return put("/d1/f.bin", F_ID, 2 * bpc, 5 * bpc, bpc, 0); }
static int op_one_write(void) { return put("/d1/f.bin", F_ID, 2 * bpc, 6 * bpc + 10, FILE_MAX, 0); }
static int op_sparse(void) { return put("/d1/f.bin", F_ID, 6 * bpc, bpc, bpc, 0); }
static int op_rewrite(void) { return put("/d1/f.bin", F_ID, 0, 5 * bpc, bpc, VFS_O_TRUNC); }
static int op_shrink(void) { return resize("/d1/f.bin", 2 * bpc + 50); }
static int op_empty(void) { return resize("/d1/f.bin", 0); }
static int op_grow(void) { return resize("/d1/f.bin", 7 * bpc); }
static int op_move(void) { return vfs_rename("/d1/f.bin", "/d2/f.bin") == VFS_OK ? 0 : -1; }
static int op_move_dir(void) { return vfs_rename("/d1/sub", "/d2/sub") == VFS_OK ? 0 : -1; }

static int op_rename(void) { return vfs_rename("/d1/f.bin", "/d1/g.bin") == VFS_OK ? 0 : -1; }

/* What a move works on: the old and the new name, and the file reached by them */
typedef struct { const char *name[2], *file[2]; uint32_t clusters; int is_dir; } move_t;
static const move_t MOVE_FILE = { { "/d1/f.bin", "/d2/f.bin" }, { "/d1/f.bin", "/d2/f.bin" }, 8, 0 };
static const move_t MOVE_DIR = { { "/d1/sub", "/d2/sub" }, { "/d1/sub/f.bin", "/d2/sub/f.bin" }, 2, 1 };
static const move_t RENAME = { { "/d1/f.bin", "/d1/g.bin" }, { "/d1/f.bin", "/d1/g.bin" }, 8, 0 };

typedef struct { const char *name; void (*setup)(void); int (*op)(void); const move_t *move; } case_t;
static const case_t CASES[] = {
    { "write a new file",               setup_none,      op_create,       NULL },
    { "small writes to a new file",     setup_none,      op_create_small, NULL },
    { "append, new FAT sector",         setup_near_edge, op_append,       NULL },
    { "append in one call",             setup_near_edge, op_one_write,    NULL },
    { "write past the end",             setup_near_edge, op_sparse,       NULL },
    { "save over a file (O_TRUNC)",     setup_file,      op_rewrite,      NULL },
    { "shorten a file",                 setup_file,      op_shrink,       NULL },
    { "shorten, two FAT sectors",       setup_file_edge, op_shrink,       NULL },
    { "empty a file",                   setup_file,      op_empty,        NULL },
    { "lengthen a file",                setup_near_edge, op_grow,         NULL },
    { "move a file to another folder",  setup_file,      op_move,         &MOVE_FILE },
    { "move a folder to another folder", setup_dir,      op_move_dir,     &MOVE_DIR },
    { "rename a file in its folder",    setup_file,      op_rename,       &RENAME },
};

static int details;                     /* -v: say where damage was found */
static wlog_t op_log;
static uint32_t n_cuts, n_shared, n_short, n_damage, n_two;

/* A new file that takes the first free clusters. Its bytes are the measure
 * of damage, and so are those of the file that was there all along. */
static int next_file_ok(void) { return is_file("/next.bin", NEXT_ID, 12 * bpc); }
static int keep_ok(void) { return is_file("/keep.bin", KEEP_ID, KEEP_SIZE); }

static int harmless_write(void) {
    if (put("/next.bin", NEXT_ID, 0, 12 * bpc, bpc, 0) != 0 || !next_file_ok()) return 0;
    if (exists("/d1/f.bin")) {
        /* No byte of the new file may show up in the interrupted one */
        long n = read_all("/d1/f.bin", io, sizeof(io));
        for (long i = 0; i + 16 <= n; i++) {
            int same = 1;
            for (uint32_t j = 0; j < 16 && same; j++) same = io[i + j] == pattern(NEXT_ID, (uint32_t)i % bpc + j);
            if (same) return 0;
        }
        /* and the interrupted file can be written again without harm */
        if (put("/d1/f.bin", F_ID, 0, 9 * bpc, bpc, 0) != 0 || !next_file_ok()) return 0;
        if (vfs_unlink("/d1/f.bin") != VFS_OK) return 0;
        if (put("/last.bin", F_ID, 0, 12 * bpc, bpc, 0) != 0 || !next_file_ok()) return 0;
    }
    return keep_ok() && is_file("/last.bin", F_ID, exists("/last.bin") ? 12 * bpc : (uint32_t)-1) == exists("/last.bin");
}

/* Delete a file, or a folder and the one file in it, as a user does */
static int delete_name(const char *name, const char *file, int is_dir) {
    if (is_dir && exists(file) && vfs_unlink(file) != VFS_OK) return -1;
    return vfs_unlink(name) == VFS_OK ? 0 : -1;
}

/*
 * After a cut move the file is there, whole, under one name or both. Then
 * (@how) the user deletes the first or the second name, or empties the file
 * through one of them. A name that is already gone by then is fine; what is
 * reached through the other name must stay whole, or be the same emptied
 * file, and no file may take clusters another one still uses.
 */
#define HOWS 4
static int harmless_move(const move_t *m, int how) {
    int a = exists(m->file[0]), b = exists(m->file[1]);
    if (!a && !b) return 0;
    if ((a && !is_file(m->file[0], F_ID, m->clusters * bpc)) ||
        (b && !is_file(m->file[1], F_ID, m->clusters * bpc))) return 0;
    if (how == 0 && exists(m->name[0]) && exists(m->name[1])) n_two++;
    int used = how & 1, other = !used;
    /* Only one name left, which is the one used here: nothing to compare */
    int had_other = exists(m->name[other]) && exists(m->name[used]);
    int emptied = how >= 2;
    if (exists(m->name[used]) && had_other) {
        if (!emptied && delete_name(m->name[used], m->file[used], m->is_dir) != 0) return 0;
        if (emptied && resize(m->file[used], 0) != 0) return 0;
    }
    if (put("/next.bin", NEXT_ID, 0, 12 * bpc, bpc, 0) != 0 || !next_file_ok() || !keep_ok()) return 0;
    if (!had_other) return 1;
    if (exists(m->file[other])) {
        return is_file(m->file[other], F_ID, m->clusters * bpc) || (emptied && is_file(m->file[other], F_ID, 0));
    }
    return emptied && is_file(m->file[used], F_ID, 0);
}

static void run_case(const case_t *t) {
    make_volume(spc);
    boot();
    vfs_create("/d1", VFS_DIRECTORY, 0755);
    vfs_create("/d2", VFS_DIRECTORY, 0755);
    CHECK(put("/keep.bin", KEEP_ID, 0, KEEP_SIZE, bpc, 0) == 0 && put("/fill.bin", 9, 0, 1, 1, 0) == 0, "setup");
    t->setup();
    examine();
    CHECK(!found_shared && !found_short, "%s: volume sound before", t->name);
    disk_mark();

    boot();
    op_log.n = 0;
    recording = &op_log;
    CHECK(t->op() == 0, "%s: works without a cut", t->name);
    recording = NULL;
    examine();
    CHECK(!found_shared && !found_short, "%s: volume sound after", t->name);
    uint32_t flushes = 0;
    for (uint32_t i = 0; i < op_log.n; i++) flushes += op_log.w[i].sector == FLUSH_MARK;
    disk_revert();

    n_cuts = n_shared = n_short = n_damage = n_two = 0;
    for (uint32_t k = 0; k <= op_log.n; k++) {
        for (int mode = 0; mode < MODES; mode++) {
            uint32_t rng_cut = rng;
            int damaged = 0;
            for (int how = 0; how < (t->move ? HOWS : 1); how++) {
                rng = rng_cut;          /* the same disk each time */
                cut(&op_log, k, mode);
                boot();
                if (how == 0) {
                    examine();
                    n_cuts++;
                    n_shared += found_shared;
                    n_short += found_short;
                }
                if (!keep_ok() || !(t->move ? harmless_move(t->move, how) : harmless_write())) {
                    if (details && !damaged && n_damage < 3) printf("  damage: %s, cut %u mode %d how %d\n", t->name, k, mode, how);
                    damaged = 1;
                }
                disk_revert();
            }
            n_damage += (uint32_t)damaged;
        }
    }
    printf("[POWERCUT] %-32s %u KB clusters: %4u writes %3u flushes, %5u cuts: shared %u, short %u, damage %u, two names %u\n",
           t->name, bpc / 1024, op_log.n - flushes, flushes, n_cuts, n_shared, n_short, n_damage, n_two);
    CHECK(n_shared == 0, "%s: %u cuts left a file on free or shared clusters", t->name, n_shared);
    CHECK(n_short == 0, "%s: %u cuts left a file longer than its clusters", t->name, n_short);
    CHECK(n_damage == 0, "%s: a file was damaged after %u cuts", t->name, n_damage);
}

int main(int argc, char **argv) {
    details = argc > 1 && strcmp(argv[1], "-v") == 0;
    arena = malloc(ARENA_SIZE);
    disk = calloc(SECTORS_MAX, 512);
    saved = calloc(SECTORS_MAX, 512);
    is_dirty = calloc(SECTORS_MAX, 1);
    op_log.w = malloc(sizeof(wr_t) * LOG_MAX);
    if (!arena || !disk || !saved || !is_dirty || !op_log.w) {
        printf("[POWERCUT] out of memory\nRESULT: FAIL\n");
        return 1;
    }
    static const uint32_t sizes[2] = { 2, 4 };
    for (int i = 0; i < 2; i++) {
        spc = sizes[i];
        bpc = spc * 512;
        for (size_t c = 0; c < sizeof(CASES) / sizeof(CASES[0]); c++) run_case(&CASES[c]);
    }
    printf("[POWERCUT] %d checks, %d failures\n", checks, failures);
    printf("RESULT: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
