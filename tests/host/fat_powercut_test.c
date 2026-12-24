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
 *            keeps its bytes when the interrupted one is written again;
 *   moves    a moved file is there, whole, under exactly one name, whichever
 *            name is used first, also when the power goes again while the
 *            driver ends the interrupted move. "two names" counts the cuts
 *            that left both on the disk.
 * Then each case runs again with every single disk operation failing, and
 * with all of them failing from there on, once with the failed writes missing
 * and once with them on the disk after all: no file may be damaged either.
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

/* Does @path exist? Gives the lookup's node back (vfs_resolve's contract). */
static int exists(const char *path) {
    vfs_node_t *n = vfs_resolve(path);
    int found = n != NULL;
    vfs_node_put(n);
    return found;
}

/* ============ The volume after a cut ============ */

static uint32_t owner[70002];           /* first cluster of the file that owns it */
static int found_shared, found_short, found_two;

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
            if (twin) { found_two = 1; continue; }
            if (de[i].attr & FAT_ATTR_DIRECTORY) look(start, depth + 1);
            else if (de[i].file_size > (uint64_t)n * bpc) found_short = 1;
        }
    }
}

static void examine(void) {
    memset(owner, 0, sizeof(owner));
    found_shared = found_short = found_two = 0;
    look(2, 0);
}

/* Free all lost space; then every cluster in use must have an owner */
static int reclaim(void) {
    vfs_reclaim_t r = { 0, 0, 0 };
    do if (vfs_reclaim("/", r.next, &r) != VFS_OK) return -1; while (r.next);
    return 0;
}

static uint32_t count_lost(void) {
    examine();
    for (uint32_t c = 2; c < FAT32_EOC; c = fat_entry(c)) owner[c] = 2;     /* the root */
    uint32_t n = 0;
    for (uint32_t c = 2; c < clusters + 2; c++) n += !owner[c] && fat_entry(c) != FAT32_FREE && fat_entry(c) != FAT32_BAD;
    return n;
}

static int both_fats_same(void) { return !memcmp(disk[RESERVED], disk[RESERVED + fat_size], (size_t)fat_size * 512); }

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

static uint32_t n_lost_all;
static int details;                     /* -v: say where damage was found */
static wlog_t op_log;
static uint32_t n_cuts, n_shared, n_short, n_damage, n_two, n_lost;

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

/* How often @name is listed in the folder of @path */
static int listed(const char *path) {
    static vfs_dirent_t list[64];
    char dir[64];
    snprintf(dir, sizeof(dir), "%s", path);
    char *name = strrchr(dir, '/');
    *name++ = 0;
    uint32_t count = 0;
    int n = 0;
    if (vfs_readdir(dir, list, 64, &count) != VFS_OK) return -1;
    for (uint32_t i = 0; i < count; i++) n += strcmp(list[i].name, name) == 0;
    return n;
}

/* The moved file is there, whole, under one name only (@from: name to try first) */
static int one_name(const move_t *m, int from) {
    int there[2];
    there[from] = exists(m->file[from]);
    there[!from] = exists(m->file[!from]);
    if (there[0] + there[1] != 1) return 0;
    if (exists(m->name[0]) != there[0] || exists(m->name[1]) != there[1]) return 0;
    return is_file(m->file[there[1]], F_ID, m->clusters * bpc);
}

/*
 * What the user does after a cut move (@how): list both folders, look for the
 * file by either name, or delete or empty it by either name without looking
 * at the other one first. A name that is gone by then is fine; what is
 * reached through the other name must be whole, and no file may take clusters
 * another one still uses.
 */
#define HOWS 7
static int harmless_move(const move_t *m, int how) {
    int used = how & 1, other = !used;
    if (how < 2) {
        if (!one_name(m, used)) return 0;
    } else if (how == 6) {
        if (listed(m->name[0]) + listed(m->name[1]) != 1 || !one_name(m, 0)) return 0;
    } else if (exists(m->name[used])) {
        if (how < 4 && delete_name(m->name[used], m->file[used], m->is_dir) != 0) return 0;
        if (how >= 4 && resize(m->file[used], 0) != 0) return 0;
    } else if (!exists(m->file[other])) {
        return 0;                       /* neither name: lost */
    }
    if (put("/next.bin", NEXT_ID, 0, 12 * bpc, bpc, 0) != 0 || !next_file_ok() || !keep_ok()) return 0;
    if (exists(m->file[other]) && !is_file(m->file[other], F_ID, m->clusters * bpc)) return 0;
    examine();
    return !found_shared && !found_short && !found_two;
}

/* The power goes again while the interrupted move of cut @k, @mode is ended */
static int harmless_second_cut(const move_t *m, uint32_t k, int mode, uint32_t rng_cut) {
    static wr_t again_w[64];
    wlog_t again = { again_w, 0 };
    for (int from = 0; from < 2; from++) {
        rng = rng_cut;
        cut(&op_log, k, mode);
        boot();
        again.n = 0;
        recording = &again;
        (void)exists(m->file[from]);
        recording = NULL;
        disk_revert();
        for (uint32_t j = 1; j < again.n; j++) {
            for (int second = 0; second < 6; second++) {
                rng = rng_cut;
                cut(&op_log, k, mode);
                rng = rng_cut + j * 64 + (uint32_t)second;
                cut(&again, j, second);
                boot();
                int ok = one_name(m, (int)(rnd() & 1)) && keep_ok();
                examine();
                disk_revert();
                if (!ok || found_shared || found_short || found_two) return 0;
            }
        }
    }
    return 1;
}

/* Run the operation of @t with disk operations failing: each one alone, then
 * all from there on. It may report an error, never damage a file. */
static void run_failures(const case_t *t) {
    uint32_t bad = 0, unreported = 0, runs = 0;
    for (int kind = 0; kind < 4; kind++) {
        int lasting = kind & 1;
        fail_lands = kind >> 1;
        for (uint32_t from = 1; from <= op_log.n; from++) {
            for (int fresh = 0; fresh < 3; fresh++) {   /* go on, start again first, or reclaim and go on */
                boot();
                disk_ops = 0;
                fail_from = from;
                fail_count = lasting ? 0x7FFFFFFF : 1;
                int rc = t->op();
                fail_from = 0;
                runs++;
                if (fresh == 1) boot();
                if (fresh == 2) (void)reclaim();        /* may refuse, must not harm */
                examine();
                int ok = !found_shared && !found_short && keep_ok();
                if (ok && !t->move && rc == 0 && !exists("/d1/f.bin")) unreported++;
                if (ok) ok = t->move ? one_name(t->move, (int)(from & 1)) : harmless_write();
                if (ok && t->move) ok = harmless_move(t->move, 2 + (int)(from & 3));
                if (!ok) {
                    if (details && bad < 3) printf("  damage: %s, operation %u fails, lasting %d, lands %d, fresh %d\n", t->name, from, lasting, fail_lands, fresh);
                    bad++;
                }
                disk_revert();
            }
        }
    }
    fail_lands = 0;
    CHECK(bad == 0 && unreported == 0, "%s: damage after %u of %u runs with disk errors", t->name, bad, runs);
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

    n_cuts = n_shared = n_short = n_damage = n_two = n_lost = 0;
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
                    n_two += found_two;
                }
                if (!keep_ok() || !(t->move ? harmless_move(t->move, how) : harmless_write())) {
                    if (details && !damaged && n_damage < 3) printf("  damage: %s, cut %u mode %d how %d\n", t->name, k, mode, how);
                    damaged = 1;
                }
                disk_revert();
            }
            /* The same cut, and then lost space is freed */
            rng = rng_cut;
            cut(&op_log, k, mode);
            boot();
            n_lost += count_lost() > 0;
            int freed = reclaim() == 0 && count_lost() == 0;
            if (!freed || found_shared || found_short || found_two || !keep_ok() ||
                !(t->move ? harmless_move(t->move, (int)(k % HOWS)) : harmless_write())) {
                if (details && !damaged && n_damage < 3) printf("  damage: %s, cut %u mode %d, reclaim (%d)\n", t->name, k, mode, freed);
                damaged = 1;
            }
            disk_revert();
            if (t->move && !harmless_second_cut(t->move, k, mode, rng_cut)) {
                if (details && !damaged && n_damage < 3) printf("  damage: %s, cut %u mode %d, cut again\n", t->name, k, mode);
                damaged = 1;
            }
            n_damage += (uint32_t)damaged;
        }
    }
    printf("[POWERCUT] %-32s %u KB clusters: %4u writes %3u flushes, %5u cuts: shared %u, short %u, damage %u, two names %u, lost space %u\n",
           t->name, bpc / 1024, op_log.n - flushes, flushes, n_cuts, n_shared, n_short, n_damage, n_two, n_lost);
    n_lost_all += n_lost;
    CHECK(n_shared == 0, "%s: %u cuts left a file on free or shared clusters", t->name, n_shared);
    CHECK(n_short == 0, "%s: %u cuts left a file longer than its clusters", t->name, n_short);
    CHECK(n_damage == 0, "%s: a file was damaged after %u cuts", t->name, n_damage);
    run_failures(t);
}

static void set_fat(uint32_t c, uint32_t v) {
    for (uint32_t i = 0; i < 2; i++) ((uint32_t *)disk[RESERVED + i * fat_size + c * 4 / 512])[c % 128] = v;
}

/* Damage, bad clusters, and a folder of a volume */
static void lost_space(void) {
    make_volume(2);
    bpc = 1024;
    boot();
    vfs_create("/d1", VFS_DIRECTORY, 0755);
    vfs_create("/EFI", VFS_DIRECTORY, 0755);
    CHECK(put("/d1/f.bin", F_ID, 0, 8 * bpc, bpc, 0) == 0 && put("/EFI/k.bin", F_ID, 0, 3 * bpc, bpc, 0) == 0, "setup");
    set_fat(40000, 40001);
    set_fat(40001, 0x0FFFFFFF);
    set_fat(50000, 40001);                  /* a lost chain that joins another */
    set_fat(clusters + 1, 0xF0000003);      /* the last one, into a file; reserved bits stay */
    set_fat(60000, FAT32_BAD);
    static uint32_t dir[1], file[1];
    vfs_node_t *d = vfs_resolve("/d1"), *f = vfs_resolve("/d1/f.bin");
    dir[0] = (uint32_t)(uintptr_t)d->private_data;
    file[0] = (uint32_t)(uintptr_t)f->private_data;
    CHECK(count_lost() == 4, "test: %u lost", count_lost());
    uint8_t *whole = malloc((size_t)SECTORS_MAX * 512), *before = malloc((size_t)SECTORS_MAX * 512);
    if (!whole || !before) { printf("[POWERCUT] out of memory\nRESULT: FAIL\n"); exit(1); }
    memcpy(whole, disk, (size_t)SECTORS_MAX * 512);

    vfs_reclaim_t r;
    vfs_statfs_t s, after;
    boot();
    CHECK(vfs_statfs("/", &s) == VFS_OK && vfs_reclaim("/", 0, &r) == VFS_OK && r.blocks == 4 && r.next == 0, "freed %u", (unsigned)r.blocks);
    CHECK(count_lost() == 0 && fat_entry(60000) == FAT32_BAD && both_fats_same(), "after reclaim");
    CHECK(((uint32_t *)disk[RESERVED + (clusters + 1) * 4 / 512])[(clusters + 1) % 128] == 0xF0000000, "reserved bits");
    CHECK(vfs_statfs("/", &after) == VFS_OK && after.free_blocks == s.free_blocks + 4, "free count");
    CHECK(is_file("/d1/f.bin", F_ID, 8 * bpc), "a file was changed");
    CHECK(vfs_reclaim("/", 1, &r) == VFS_ERR_INVALID && vfs_reclaim("/", clusters + 2, &r) == VFS_ERR_INVALID, "a wrong start");

    /* The mount of one folder does not see who owns the rest */
    vfs_unmount("/");
    CHECK(vfs_mount("/", &dev, "fat32-efi", 0) == VFS_OK, "mount the EFI folder");
    CHECK(vfs_reclaim("/", 0, &r) == VFS_ERR_INVALID, "reclaim on the mount of a folder");

    for (int kind = 0; kind < 9; kind++) {
        memcpy(disk, whole, (size_t)SECTORS_MAX * 512);
        boot();
        fat_dirent_t *e = (fat_dirent_t *)disk[data_start + (dir[0] - 2) * spc];    /* ., .., long name, F.BIN */
        CHECK(e[3].first_cluster_lo == file[0], "test: the entry is not where it is changed");
        if (kind == 0) set_fat(file[0], 0);
        if (kind == 1) set_fat(file[0], file[0]);
        if (kind == 2) set_fat(file[0], clusters + 2);
        if (kind == 3) set_fat(file[0], FAT32_BAD);
        if (kind == 4) set_fat(file[0], dir[0]);
        if (kind == 5) e[0].first_cluster_lo++;
        if (kind == 6) memset(e, 0, 512);
        if (kind == 7) e[3].first_cluster_hi = 0x7FFF;
        if (kind == 8) { e[3].attr = FAT_ATTR_DIRECTORY; e[3].first_cluster_lo = (uint16_t)dir[0]; }    /* in itself */
        memcpy(before, disk, (size_t)SECTORS_MAX * 512);
        CHECK(vfs_reclaim("/", 0, &r) == VFS_ERR_IO, "damage %d was not noticed", kind);
        CHECK(!memcmp(before, disk, (size_t)SECTORS_MAX * 512), "damage %d: the disk was changed", kind);
    }
    free(whole);
    free(before);
    dirty_count = 0;
}

int main(int argc, char **argv) {
    details = argc > 1 && strcmp(argv[1], "-v") == 0;
    arena = malloc(ARENA_SIZE);
    disk = calloc(SECTORS_MAX, UNIT);
    saved = calloc(SECTORS_MAX, UNIT);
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
    CHECK(n_lost_all > 0, "no cut lost space: the test proves nothing about reclaim");
    lost_space();
    printf("[POWERCUT] %d checks, %d failures\n", checks, failures);
    printf("RESULT: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
