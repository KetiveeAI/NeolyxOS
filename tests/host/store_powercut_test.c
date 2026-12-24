/*
 * Host power-cut test for the store's lists: the real code
 * (sdk/nxpkg/nxstore.c) on the real VFS and FAT driver, on a simulated disk
 * with a volatile write cache (powercut_disk.h).
 *
 * The desktop takes a key list that revokes a key, then a catalogue. The
 * power is cut after every write, ordered and reordered. After each cut the
 * next start must find:
 *   - the old or the new key list and catalogue, never none and never a mix
 *     the desktop cannot use;
 *   - a new list whenever the call had said it was saved;
 *   - no leftovers, a sound volume, other files untouched;
 *   - that the newer files are accepted, and older ones refused.
 * The same for the way back from a stolen catalogue key: its catalogue with
 * the highest serial and a late date is there, then come the key list that
 * revokes the key and an honest catalogue.
 * The start itself is cut at every write as well.
 *
 * Built with POWERCUT_NXFS the same runs on NXFS (powercut_disk.h).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include <stdint.h>
#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/sip.h"
#include "store_fixture.h"
#include "powercut_disk.h"
#include "powercut_fs.h"

static nxstore_t st;
static char err[NXCAT_ERROR_MAX];
static blob_t keys1, keys2, cat1, cat2;
static uint64_t serial1, serial2;      /* of the catalogues */
static int stolen;                     /* cat1 is a thief's, keys2 revokes its key */

static void *t_alloc(size_t n) { return malloc(n); }

static void start(void) {
    nxstore_close(&st);
    (void)nxstore_load(&st, &FS, t_alloc, free, NXSTORE_ROOTS_DIR, NXSTORE_IMAGE_DIR, NXSTORE_LIBRARY_DIR, 1, T0);
}

/* Does @path exist? Gives the lookup's node back (vfs_resolve's contract). */
static int path_exists(const char *path) {
    vfs_node_t *n = vfs_resolve(path);
    int found = n != NULL;
    vfs_node_put(n);
    return found;
}

/* fsync the volume @path lives on */
static void sync_path(const char *path) {
    vfs_node_t *n = vfs_resolve(path);
    vfs_sync_node(n);
    vfs_node_put(n);
}

static int leftovers(void) {
    static const char *const names[3] = { NXSTORE_KEYS_NAME, NXSTORE_CATALOGUE_NAME, NXSTORE_STATE_NAME };
    char p[128];
    for (int i = 0; i < 3; i++) {
        snprintf(p, sizeof(p), "%s/%s.new", NXSTORE_LIBRARY_DIR, names[i]);
        if (path_exists(p)) return 1;
        snprintf(p, sizeof(p), "%s/%s.old", NXSTORE_LIBRARY_DIR, names[i]);
        if (path_exists(p)) return 1;
    }
    return 0;
}

static int seen[3];

/* @first: there was no list before. @saved: 0, 1 keys, 2 both reported saved */
static void check(const char *what, uint32_t k, int mode, int first, int saved) {
    uint64_t ks = st.keys_len ? st.keys.serial : 0, cs = !st.catalogue_file ? 0 : st.catalogue.serial == serial2 ? 2 : st.catalogue.serial == serial1 ? 1 : 9;
    uint64_t least = first ? 0 : 1;
    CHECK(ks == 2 || ks == least, "%s, cut %u mode %d: key list %d", what, k, mode, (int)ks);
    if (stolen && ks == 2) {
        CHECK(cs != 1, "%s, cut %u mode %d: the thief's catalogue is still used", what, k, mode);
        CHECK(nxstore_now(&st, T0) == T0 + 1, "%s, cut %u mode %d: the thief's time still counts", what, k, mode);
        least = 0;
    }
    CHECK(cs == 2 || cs == least, "%s, cut %u mode %d: catalogue %d", what, k, mode, (int)cs);
    CHECK(cs != 2 || ks == 2, "%s, cut %u mode %d: the catalogue is newer than its keys", what, k, mode);
    if (saved >= 1) CHECK(ks == 2, "%s, cut %u mode %d: the saved key list is gone", what, k, mode);
    if (saved >= 2) CHECK(cs == 2, "%s, cut %u mode %d: the saved catalogue is gone", what, k, mode);
    CHECK((ks == 2) == nxstore_is_revoked(&st, key_of(PKG2, "").id), "%s, cut %u mode %d: revocation and list differ", what, k, mode);
    CHECK(!leftovers(), "%s, cut %u mode %d: leftovers", what, k, mode);
    CHECK(is_text("/Library/keep.txt", "keep this file"), "%s, cut %u mode %d: another file was damaged", what, k, mode);
    CHECK(volume_sound(), "%s, cut %u mode %d: the volume is damaged", what, k, mode);
    seen[ks == 2 ? (cs == 2 ? 2 : 1) : 0]++;
}

static wlog_t main_log, rec_log;

static void run(const char *what, int first, int reordered) {
    serial1 = stolen ? ~0ull : 1;
    serial2 = 2;
    keys1 = make_keys(1, T0, NXKEYS_ACTIVE, stolen ? NXKEYS_ACTIVE : 0, NXKEYS_ACTIVE, NXKEYS_ACTIVE);
    keys2 = make_keys(2, T0 + 1, stolen ? NXKEYS_REVOKED : NXKEYS_ACTIVE, stolen ? NXKEYS_ACTIVE : 0, NXKEYS_ACTIVE, NXKEYS_REVOKED);
    cat1 = make_cat(serial1, stolen ? T0 + 90 * DAY : T0, 1, CAT, "0.0.0", PKG, 0, 1);
    cat2 = make_cat(serial2, T0 + 1, 2, stolen ? CAT2 : CAT, "1.0.0", PKG, 0, 2);
    log_file = !reordered;
    make_volume(spc);
    boot();
    vfs_create("/Library", VFS_DIRECTORY, 0755);
    vfs_create("/System", VFS_DIRECTORY, 0755);
    vfs_create("/System/Library", VFS_DIRECTORY, 0755);
    vfs_create("/System/Library/Keys", VFS_DIRECTORY, 0755);
    vfs_create(NXSTORE_ROOTS_DIR, VFS_DIRECTORY, 0755);
    write_all(NXSTORE_ROOTS_DIR "/test.pub", root_text(), (uint32_t)strlen(root_text()), 0);
    write_all("/Library/keep.txt", "keep this file", 14, 0);
    start();
    CHECK(st.root_count == 1, "%s: root key", what);
    if (!first) {
        CHECK(nxstore_accept_keys(&st, keys1.b, keys1.len, T0, err) == NXSTORE_OK &&
              nxstore_accept_catalogue(&st, cat1.b, cat1.len, T0, err) == NXSTORE_OK, "%s: first lists: %s", what, err);
    }
    sync_path("/Library");
    disk_mark();

    main_log.n = 0;
    recording = &main_log;
    CHECK(nxstore_accept_keys(&st, keys2.b, keys2.len, T0, err) == NXSTORE_OK, "%s: keys: %s", what, err);
    uint32_t after_keys = main_log.n;
    CHECK(nxstore_accept_catalogue(&st, cat2.b, cat2.len, T0, err) == NXSTORE_OK, "%s: catalogue: %s", what, err);
    recording = NULL;
    CHECK(!leftovers() && volume_sound(), "%s: result", what);
    disk_revert();

    memset(seen, 0, sizeof(seen));
    uint32_t again = 0;
    for (uint32_t k = 0; k <= main_log.n; k++) {
        int saved = k == main_log.n ? 2 : k >= after_keys ? 1 : 0;
        for (int mode = reordered; mode < (reordered ? 8 : 1); mode++) {
            uint32_t rng_cut = rng;
            cut(&main_log, k, mode);
            boot();
            rec_log.n = 0;
            recording = &rec_log;
            start();
            recording = NULL;
            check(what, k, mode, first, saved);
            if (mode == 0 || mode == 3) {
                nxstore_result_t r = nxstore_accept_keys(&st, keys2.b, keys2.len, T0, err);
                CHECK(r == NXSTORE_OK || r == NXSTORE_SAME, "%s, cut %u mode %d: newer keys: %s", what, k, mode, err);
                r = nxstore_accept_catalogue(&st, cat2.b, cat2.len, T0, err);
                CHECK(r == NXSTORE_OK || r == NXSTORE_SAME, "%s, cut %u mode %d: newer catalogue: %s", what, k, mode, err);
                CHECK(nxstore_accept_keys(&st, keys1.b, keys1.len, T0, err) == NXSTORE_ERR_OLD, "%s, cut %u: rollback", what, k);
                boot();
                start();
                check(what, k, mode, first, 2);
            }
            disk_revert();
            if ((mode == 0 || mode == 3) && k % 3 == 0) {
                for (uint32_t j = 0; j <= rec_log.n; j++) {
                    rng = rng_cut;
                    cut(&main_log, k, mode);
                    cut(&rec_log, j, mode);
                    boot();
                    start();
                    check("start cut", j, mode, first, saved);
                    disk_revert();
                    again++;
                }
            }
        }
    }
    printf("[POWERCUT] %s, %u-sector clusters, %s: %u disk operations, %u cuts of the start; old lists %d, new keys %d, both new %d\n",
           what, spc, reordered ? "reordered" : "ordered", main_log.n, again, seen[0], seen[1], seen[2]);
    CHECK(seen[0] && seen[1] && seen[2], "%s: every outcome was seen", what);
}

int main(int argc, char **argv) {
    verbose = argc > 1 && strcmp(argv[1], "-v") == 0;
    arena = malloc(ARENA_SIZE);
    disk = calloc(SECTORS_MAX, UNIT);
    saved = calloc(SECTORS_MAX, UNIT);
    is_dirty = calloc(SECTORS_MAX, 1);
    main_log.w = malloc(sizeof(wr_t) * LOG_MAX);
    rec_log.w = malloc(sizeof(wr_t) * LOG_MAX);
    if (!arena || !disk || !saved || !is_dirty || !main_log.w || !rec_log.w) {
        printf("[POWERCUT] out of memory\nRESULT: FAIL\n");
        return 1;
    }
    static const uint32_t sizes[] = CLUSTER_SIZES;
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        spc = sizes[i];
        for (int reordered = 0; reordered < 2; reordered++) {
            run("first lists", 1, reordered);
            run("newer lists", 0, reordered);
            stolen = 1;
            run("after a stolen key", 0, reordered);
            stolen = 0;
        }
    }
    printf("[POWERCUT] %d checks, %d failures\n", checks, failures);
    printf("RESULT: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
