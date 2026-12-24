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
 * Removing an app is cut the same way: the whole app is there or none of it,
 * and once it was reported removed it stays removed.
 * The recovery itself is cut at every write too, and disk errors (a write
 * or a flush that fails) are injected at every step.
 *
 * Built with POWERCUT_NXFS the same runs on NXFS (powercut_disk.h).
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
#include "powercut_disk.h"
#include "powercut_fs.h"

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

/* Does @path exist? Gives the lookup's node back (vfs_resolve's contract). */
static int path_exists(const char *path) {
    vfs_node_t *n = vfs_resolve(path);
    int found = n != NULL;
    vfs_node_put(n);
    return found;
}

/* What the app's name shows: 0 nothing, 1 old, 2 new, -1 a partial bundle */
static int app_state(void) {
    if (!path_exists(APP)) return 0;
    return is_version(&old_v) ? 1 : is_version(&new_v) ? 2 : -1;
}

static int leftovers(void) {
    char name[96];
    return cb_find(NULL, "/Applications", ".", 0, name, sizeof(name)) == 1 &&
           (strncmp(name, ".staging-", 9) == 0 || strncmp(name, ".previous-", 10) == 0 ||
            cb_find(NULL, "/Applications", ".removing-", 0, name, sizeof(name)) == 1 ||
            cb_find(NULL, "/Applications", ".staging-", 0, name, sizeof(name)) == 1 ||
            cb_find(NULL, "/Applications", ".previous-", 0, name, sizeof(name)) == 1);
}

static int others_intact(void) {
    return is_text("/Applications/Other.app/manifest.npa", "other app") &&
           is_text("/Library/keep.txt", "keep this file");
}

static int seen[3];

/* What a run does with the app; the callers' "updating" */
enum { FIRST = 0, UPDATE = 1, REMOVE = 2 };

static nxinstall_status_t act(int op, nxinstall_result_t *r, char *err) {
    if (op != REMOVE) return install(&new_v, r, err);
    memset(r, 0, sizeof(*r));
    return nxinstall_remove("/Applications", "Hello World", "com.example.hello", &FS, scratch, &r->changed, err);
}

static void check_after_cut(const char *what, uint32_t k, int mode, int updating, int before) {
    int s = app_state();
    CHECK(s >= 0, "%s, cut %u mode %d%s: a partial bundle has the app's name", what, k, mode, before ? ", before repair" : "");
    if (before) return;
    if (s >= 0) seen[s]++;
    if (updating == REMOVE) CHECK(s != 2 && (k != UINT32_MAX || s == 0), "%s, mode %d: unexpected version, or it is back", what, mode);
    else if (updating) CHECK(s != 0, "%s, cut %u mode %d: the app is gone", what, k, mode);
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
    CHECK(act(updating, &r, err) == NXINSTALL_OK && r.changed == 1, "%s: works: %s", what, err);
    recording = NULL;
    uint32_t ops = disk_ops;
    int after = updating == REMOVE ? 0 : 2;
    CHECK(app_state() == after && !leftovers() && volume_sound(), "%s: result", what);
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
            check_after_cut(what, k == main_log.n ? UINT32_MAX : k, mode, updating, 0);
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
    CHECK(seen[after] > 0 && seen[updating ? 1 : 0] > 0, "%s: both outcomes were seen", what);

    if (reordered) return;

    /* Disk errors: every operation fails once (count 1) or for good */
    int refused = 0;
    for (uint32_t n = 1; n <= ops; n++) {
        for (int forever = 0; forever < 2; forever++) {
            boot();
            disk_ops = 0;
            fail_from = n;
            fail_count = forever ? 0x7FFFFFFF : 1;
            nxinstall_status_t st = act(updating, &r, err);
            fail_from = 0;
            int s = app_state();
            CHECK(s >= 0, "%s, disk error at %u/%d: partial bundle", what, n, forever);
            if (st == NXINSTALL_OK) {
                CHECK(s == after, "%s, disk error at %u/%d: reported done but is not", what, n, forever);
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
    disk = calloc(SECTORS_MAX, UNIT);
    saved = calloc(SECTORS_MAX, UNIT);
    is_dirty = calloc(SECTORS_MAX, 1);
    main_log.w = malloc(sizeof(wr_t) * LOG_MAX);
    rec_log.w = malloc(sizeof(wr_t) * LOG_MAX);
    if (!arena || !disk || !saved || !is_dirty || !main_log.w || !rec_log.w) {
        printf("[POWERCUT] out of memory\nRESULT: FAIL\n");
        return 1;
    }
    make_version(&old_v, "1.0.0", 0x11);
    make_version(&new_v, "2.0.0", 0x22);
    static const uint32_t sizes[] = CLUSTER_SIZES;
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        spc = sizes[i];
        for (int reordered = 0; reordered < 2; reordered++) {
            run_cuts("first install", 0, reordered);
            run_cuts("update", 1, reordered);
            run_cuts("removal", REMOVE, reordered);
        }
    }
    printf("[POWERCUT] %d checks, %d failures\n", checks, failures);
    printf("RESULT: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
