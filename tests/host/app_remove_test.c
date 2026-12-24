/*
 * Host test for removing an app together with its permissions: the real
 * code (desktop/shell/app_remove.c, desktop/lib/nxpolicy.c,
 * sdk/nxpkg/nxinstall.c) on the real VFS and FAT driver, on a simulated disk
 * with a volatile write cache (powercut_disk.h).
 *   - the power is cut after every write of a removal, ordered and reordered:
 *     an app that is still there has every rule the user set, and one that is
 *     gone leaves none to the next app of that name;
 *   - the same when any write or flush fails;
 *   - a full disk, and a rule file that cannot be saved, do not block a
 *     removal; a new app is not installed while old rules may still be there;
 *   - rules of other apps, and of one an update may bring back, stay.
 *
 * Built with POWERCUT_NXFS the same runs on NXFS (powercut_disk.h).
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/sip.h"
#include "nxinstall.h"
#include "nxpolicy.h"
#include "nxsec_platform.h"
#include "app_remove.h"
#include "powercut_disk.h"
#include "powercut_fs.h"

#define ROOT_DIR "/Applications"
#define PAINT    ROOT_DIR "/Paint.app"
#define PAINT_ID PAINT "/bin/paint"
#define OTHER_ID ROOT_DIR "/Other.app/bin/other"

static uint8_t scratch[NXINSTALL_MANIFEST_READ_MAX];
static char err[NXAPP_ERROR_MAX];

/* ============ The rule file: the steps of desktop/lib/nxsec_platform.c ============ */

static int save_fails;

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

int nxsec_file_read(const char *path, void *buf, size_t cap, size_t *len) {
    char np[128];
    *len = 0;
    snprintf(np, sizeof(np), "%s.new", path);
    const char *p = path_exists(path) ? path : np;
    if (!path_exists(p)) return NXSEC_IO_NOT_FOUND;
    long n = read_all(p, buf, (uint32_t)cap);
    if (n < 0) return NXSEC_IO_ERROR;
    *len = (size_t)n;
    return NXSEC_IO_OK;
}

int nxsec_file_write(const char *path, const void *buf, size_t len) {
    char np[128];
    snprintf(np, sizeof(np), "%s.new", path);
    if (save_fails) return NXSEC_IO_ERROR;
    if (!path_exists(path) && path_exists(np) && cb_rename(NULL, np, path) != 0) return NXSEC_IO_ERROR;
    if (cb_remove_tree(NULL, np) != 0) return NXSEC_IO_ERROR;
    if (write_all(np, buf, (uint32_t)len, 0) != 0 || cb_flush(NULL, np) != 0) {
        (void)cb_remove_tree(NULL, np);
        return NXSEC_IO_ERROR;
    }
    if (cb_remove_tree(NULL, path) != 0 || cb_rename(NULL, np, path) != 0 || cb_flush(NULL, path) != 0) return NXSEC_IO_ERROR;
    return NXSEC_IO_OK;
}

void nxsec_log(const char *line) { if (verbose) printf("  %s\n", line); }
uint64_t nxsec_uptime_ms(void) { return 1; }

/* ============ A machine ============ */

static void make_app(const char *name, const char *id, const char *program) {
    char p[128], m[512];
    snprintf(p, sizeof(p), ROOT_DIR "/%s.app", name);
    vfs_create(p, VFS_DIRECTORY, 0755);
    snprintf(p, sizeof(p), ROOT_DIR "/%s.app/bin", name);
    vfs_create(p, VFS_DIRECTORY, 0755);
    snprintf(p, sizeof(p), ROOT_DIR "/%s.app/bin/%s", name, program);
    write_all(p, "program", 7, 0);
    snprintf(m, sizeof(m), "{\n  \"name\": \"%s\",\n  \"version\": \"1.0.0\",\n  \"bundle_id\": \"%s\",\n  \"category\": \"Utilities\",\n"
             "  \"binary\": \"bin/%s\",\n  \"icon\": \"resources/p.nxi\",\n  \"permissions\": []\n}\n", name, id, program);
    snprintf(p, sizeof(p), ROOT_DIR "/%s.app/manifest.npa", name);
    write_all(p, m, (uint32_t)strlen(m), 0);
}

static void load_rules(void) {
    nxpolicy_reset_store();
    (void)nxpolicy_load();
}

/* What the desktop does at its start */
static void start(void) {
    CHECK(nxinstall_recover(ROOT_DIR, &FS, scratch, NULL, NULL) == NXINSTALL_OK, "recover");
    load_rules();
    (void)app_permissions_tidy(ROOT_DIR, &FS);
}

static void machine(void) {
    save_fails = 0;
    make_volume(spc);
    boot();
    vfs_create(ROOT_DIR, VFS_DIRECTORY, 0755);
    vfs_create("/Library", VFS_DIRECTORY, 0755);
    vfs_create("/System", VFS_DIRECTORY, 0755);
    vfs_create("/System/Config", VFS_DIRECTORY, 0755);
    make_app("Paint", "org.test.paint", "paint");
    make_app("Other", "org.test.other", "other");
    load_rules();
    CHECK(nxpolicy_set(PAINT_ID, NXPERM_FILES, NXPOLICY_DENY) == NXPOLICY_OK &&
          nxpolicy_set(PAINT_ID, NXPERM_NETWORK, NXPOLICY_ALLOW) == NXPOLICY_OK &&
          nxpolicy_set(OTHER_ID, NXPERM_FILES, NXPOLICY_DENY) == NXPOLICY_OK, "rules set");
    sync_path(ROOT_DIR);
}

static int overrides(const char *id) {
    nxpolicy_app_info_t a;
    for (int i = 0; nxpolicy_app_at(i, &a) == NXPOLICY_OK; i++) if (!strcmp(a.id, id)) return a.overrides;
    return 0;
}
static int there(void) { return path_exists(PAINT); }

static nxinstall_status_t removal(int *changed) {
    return app_remove_run(ROOT_DIR, "Paint", "org.test.paint", &FS, scratch, changed, err);
}

static int seen_app[2];

static void check(const char *what, uint32_t k, int mode) {
    int here = there();
    seen_app[here]++;
    CHECK(overrides(PAINT_ID) == (here ? 2 : 0), "%s, %u/%d: the app is %s and has %d of 2 rules", what, k, mode,
          here ? "there" : "gone", overrides(PAINT_ID));
    CHECK(overrides(OTHER_ID) == 1, "%s, %u/%d: another app lost its rule", what, k, mode);
    CHECK(volume_sound(), "%s, %u/%d: the volume is damaged", what, k, mode);
}

static wlog_t main_log;

static void test_cuts(int reordered) {
    int changed;
    log_file = !reordered;
    machine();
    disk_mark();
    main_log.n = 0;
    recording = &main_log;
    disk_ops = 0;
    CHECK(removal(&changed) == NXINSTALL_OK && changed == 1 && !there() && overrides(PAINT_ID) == 0, "removed: %s", err);
    recording = NULL;
    uint32_t ops = disk_ops;
    disk_revert();
    memset(seen_app, 0, sizeof(seen_app));
    for (uint32_t k = 0; k <= main_log.n; k++) {
        for (int mode = reordered; mode < (reordered ? 8 : 1); mode++) {
            cut(&main_log, k, mode);
            boot();
            start();
            check("cut", k, mode);
            boot();                       /* and it is on the disk */
            load_rules();
            check("cut, next start", k, mode);
            disk_revert();
        }
    }
    CHECK(seen_app[0] && seen_app[1], "both outcomes were seen");
    printf("[REMOVE] %u-sector clusters, %s: %u disk operations, app there after %d cuts, gone after %d\n", spc,
           reordered ? "reordered" : "ordered", main_log.n, seen_app[1] / 2, seen_app[0] / 2);
    if (reordered) return;

    int failed = 0;
    for (uint32_t n = 1; n <= ops; n++) {
        for (int forever = 0; forever < 2; forever++) {
            boot();
            load_rules();
            disk_ops = 0;
            fail_from = n;
            fail_count = forever ? 0x7FFFFFFF : 1;
            nxinstall_status_t st = removal(&changed);
            fail_from = 0;
            if (st != NXINSTALL_OK) {
                failed++;
                if (!changed) CHECK(there() && overrides(PAINT_ID) == 2, "disk error %u/%d: not removed, but rules are gone", n, forever);
            } else {
                CHECK(!there() && overrides(PAINT_ID) == 0, "disk error %u/%d: removed", n, forever);
                /* A new Paint only when nothing of the old one is left */
                if (app_permissions_ready(ROOT_DIR, "Paint", &FS) == 0) {
                    load_rules();
                    CHECK(overrides(PAINT_ID) == 0, "disk error %u/%d: a new app gets old rules", n, forever);
                }
            }
            boot();
            start();
            check("disk error", n, forever);
            disk_revert();
        }
    }
    CHECK(failed > 0, "failed removals were seen");
}

static void test_full_disk(void) {
    static uint8_t block[64 * 1024];
    static const uint32_t sizes[2] = { sizeof(block), 512 };
    int changed, files = 0;
    log_file = 1;
    machine();
    for (int s = 0; s < 2; s++)
        for (;; files++) {
            char p[64];
            snprintf(p, sizeof(p), "/fill%d", files);
            if (write_all(p, block, sizes[s], 0) != 0) break;
        }
    CHECK(nxpolicy_set(OTHER_ID, NXPERM_NETWORK, NXPOLICY_ALLOW) == NXPOLICY_ERR_IO, "the disk is full (%d files)", files);
    CHECK(nxpolicy_set(OTHER_ID, NXPERM_NETWORK, NXPOLICY_ASK) != NXPOLICY_ERR_ARG, "undone");
    CHECK(removal(&changed) == NXINSTALL_OK && !there() && overrides(PAINT_ID) == 0, "a full disk does not block a removal: %s", err);
    boot();
    start();
    CHECK(!there() && overrides(PAINT_ID) == 0 && overrides(OTHER_ID) == 1, "after a restart");
}

static void test_rules_not_saved(void) {
    int changed;
    machine();
    save_fails = 1;
    CHECK(removal(&changed) == NXINSTALL_OK && !there(), "the app goes even when its rules cannot be saved");
    CHECK(app_permissions_ready(ROOT_DIR, "Paint", &FS) == -1, "no new app while the old rules are on the disk");
    CHECK(app_permissions_ready(ROOT_DIR, "Other", &FS) == 0, "an update of another app is not held up");
    save_fails = 0;
    CHECK(app_permissions_ready(ROOT_DIR, "Paint", &FS) == 0, "the disk works again");
    load_rules();
    CHECK(overrides(PAINT_ID) == 0 && overrides(OTHER_ID) == 1, "forgotten on the disk");

    /* Cut before it was saved */
    machine();
    save_fails = 1;
    CHECK(removal(&changed) == NXINSTALL_OK, "removed");
    save_fails = 0;
    load_rules();
    CHECK(overrides(PAINT_ID) == 2, "the old rules are still on the disk");
    start();
    CHECK(overrides(PAINT_ID) == 0 && overrides(OTHER_ID) == 1, "the next start forgets them");
}

static void test_what_stays(void) {
    static const char *const ids[] = { "/apps/Path", ROOT_DIR "/loose", ROOT_DIR "/Folder/bin/x", "/ApplicationsX/Paint.app/bin/x",
                                       ROOT_DIR "/.app/bin/x" };
    machine();
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++)
        CHECK(nxpolicy_set(ids[i], NXPERM_FILES, NXPOLICY_DENY) == NXPOLICY_OK ||
              nxpolicy_set(ids[i], NXPERM_NETWORK, NXPOLICY_DENY) == NXPOLICY_OK, "rule for %s", ids[i]);
    start();
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) CHECK(overrides(ids[i]) >= 1, "%s is not ours to judge", ids[i]);

    /* The copy an update put aside comes back at the next start */
    CHECK(cb_rename(NULL, PAINT, ROOT_DIR "/.previous-Paint.app") == 0 && app_permissions_tidy(ROOT_DIR, &FS) == 0 &&
          overrides(PAINT_ID) == 2, "an app that may come back keeps its rules");
    /* No folder at all: the disk, not the user */
    CHECK(cb_rename(NULL, ROOT_DIR, "/Elsewhere") == 0 && app_permissions_tidy(ROOT_DIR, &FS) == 0 && overrides(PAINT_ID) == 2 &&
          overrides(OTHER_ID) == 1, "without " ROOT_DIR " nothing is forgotten");
    CHECK(app_permissions_tidy(NULL, &FS) == -1 && app_permissions_tidy(ROOT_DIR, NULL) == -1 &&
          app_permissions_ready(ROOT_DIR, NULL, &FS) == -1 && nxpolicy_forget_apps(NULL, NULL) == NXPOLICY_ERR_ARG, "NULL");
}

int main(int argc, char **argv) {
    verbose = argc > 1 && strcmp(argv[1], "-v") == 0;
    arena = malloc(ARENA_SIZE);
    disk = calloc(SECTORS_MAX, UNIT);
    saved = calloc(SECTORS_MAX, UNIT);
    is_dirty = calloc(SECTORS_MAX, 1);
    main_log.w = malloc(sizeof(wr_t) * LOG_MAX);
    if (!arena || !disk || !saved || !is_dirty || !main_log.w) {
        printf("[REMOVE] out of memory\nRESULT: FAIL\n");
        return 1;
    }
    static const uint32_t sizes[] = CLUSTER_SIZES;
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        spc = sizes[i];
        test_cuts(0);
        test_cuts(1);
    }
    spc = 1;
    test_full_disk();
    test_rules_not_saved();
    test_what_stays();
    printf("[REMOVE] %d checks, %d failures\n", checks, failures);
    printf("RESULT: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
