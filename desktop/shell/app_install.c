/*
 * NeolyxOS Desktop - installing application packages (see app_install.h)
 *
 * All format, signature and install logic is in sdk/nxpkg (nxapp, nxsign,
 * nxinstall), shared with the host tool and its tests. This file only adds
 * the desktop's side: reading the file, the trusted keys, the file system
 * callbacks, the confirm dialog and the install log.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include "../include/app_install.h"
#include "../include/app_install_text.h"
#include "../include/store_state.h"
#include "../include/app_drawer.h"
#include "../include/nxsyscall.h"
#include "../include/nxglass.h"
#include "../include/nxicons.h"
#include "../include/nxpath_relay.h"
#include "../include/app_remove.h"
#include "../include/notification_center.h"
#include "../include/desktop_shell.h"
#include "nxapp.h"
#include "nxsign.h"
#include "nxinstall.h"

extern void serial_puts(const char *s);

/* VFS open flags (kernel/include/fs/vfs.h); O_EXCL is not in nxsyscall.h */
#define AI_O_EXCL   0x0800

#define AI_ERR_BUSY    (-16)
#define AI_ERR_INVAL   (-22)
#define AI_ERR_NOENT   (-2)
#define AI_ERR_PERM    (-1)
#define AI_ERR_NOMEM   (-12)
#define AI_ERR_TOOBIG  (-27)

#define AI_TEXT_MAX    APP_INSTALL_TEXT_MAX
#define AI_TREE_DEPTH  16          /* deepest folder remove_tree walks */
#define AI_DIR_BATCH   32
#define AI_FIND_MAX    256         /* entries of /Applications looked at for leftovers */

typedef enum { AI_IDLE = 0, AI_CONFIRM, AI_REMOVE, AI_RESULT } ai_state_t;

static struct {
    ai_state_t state;
    uint8_t *buf;                       /* the package, read once */
    uint32_t len;
    nxmanifest_t manifest;
    char signer[NXSIGN_NAME_MAX];
    char source[NXRELAY_PATH_MAX];
    char requester[64];
    char title[96];
    char message[AI_TEXT_MAX];
    int hovered;
    int pressed;
    nxsign_key_t image_keys[NXSIGN_MAX_KEYS];
    nxsign_key_t keys[NXSTORE_PACKAGE_KEYS_MAX];   /* those and the store's, without revoked ones */
    uint32_t key_count;
} g_ai;

/* The manifest of an installed copy is read here (nxinstall's scratch) */
static uint8_t g_ai_scratch[NXINSTALL_MANIFEST_READ_MAX];

static const char *const k_confirm_buttons[] = { "Cancel", "Install" };
static const char *const k_remove_buttons[] = { "Cancel", "Remove" };
static const char *const k_result_buttons[] = { "OK" };
#define AI_BTN_CANCEL  0
#define AI_BTN_INSTALL 1

/* ============ Small string helpers ============ */

static int ai_len(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

/* Append @s to @dst (capacity @cap); truncates, always NUL-terminates */
static void ai_cat(char *dst, int cap, const char *s) {
    int n = ai_len(dst);
    for (int i = 0; s && s[i] && n < cap - 1; i++) dst[n++] = s[i];
    dst[n] = '\0';
}

static void ai_copy(char *dst, int cap, const char *s) {
    if (cap <= 0) return;
    dst[0] = '\0';
    ai_cat(dst, cap, s);
}

static int ai_ends_with_ci(const char *s, const char *suffix) {
    int n = ai_len(s), m = ai_len(suffix);
    if (n < m) return 0;
    for (int i = 0; i < m; i++) {
        char a = s[n - m + i], b = suffix[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (a != b) return 0;
    }
    return 1;
}

/* ============ Log ============ */

/* One line to the serial log and to /Library/Logs/install.log */
static void ai_log(const char *line) {
    serial_puts("[INSTALL] ");
    serial_puts(line);
    serial_puts("\n");

    nxrelay_kind_t kind;
    if (nxrelay_stat("/Library", &kind, 0) != NXRELAY_OK) (void)nx_mkdir("/Library");
    if (nxrelay_stat(APP_INSTALL_LOG_DIR, &kind, 0) != NXRELAY_OK) (void)nx_mkdir(APP_INSTALL_LOG_DIR);
    int fd = nx_open(APP_INSTALL_LOG, O_WRONLY | O_CREAT | O_APPEND);
    if (fd < 0) {
        serial_puts("[INSTALL] warning: cannot open " APP_INSTALL_LOG "\n");
        return;
    }
    char stamp[24];
    uint64_t ms = nx_gettime();
    int n = 0;
    char tmp[21];
    int t = 0;
    do { tmp[t++] = (char)('0' + ms % 10); ms /= 10; } while (ms && t < 20);
    stamp[n++] = '[';
    while (t) stamp[n++] = tmp[--t];
    stamp[n++] = ' '; stamp[n++] = 'm'; stamp[n++] = 's'; stamp[n++] = ']'; stamp[n++] = ' ';
    int ok = nx_write(fd, stamp, (uint64_t)n) == n &&
             nx_write(fd, line, (uint64_t)ai_len(line)) == ai_len(line) &&
             nx_write(fd, "\n", 1) == 1;
    (void)nx_close(fd);
    if (!ok) serial_puts("[INSTALL] warning: short write to " APP_INSTALL_LOG "\n");
}

static void ai_log2(const char *a, const char *b) {
    char line[NXINSTALL_LOG_MAX];
    line[0] = '\0';
    ai_cat(line, (int)sizeof(line), a);
    ai_cat(line, (int)sizeof(line), b);
    ai_log(line);
}

/* ============ File system callbacks for nxinstall ============ */

static int fs_kind(void *ctx, const char *path) {
    (void)ctx;
    nxrelay_kind_t kind;
    int r = nxrelay_stat(path, &kind, 0);
    if (r == NXRELAY_ERR_NOT_FOUND) return NXINSTALL_KIND_NONE;
    if (r != NXRELAY_OK) return -1;
    return kind == NXRELAY_KIND_FOLDER ? NXINSTALL_KIND_DIR : NXINSTALL_KIND_FILE;
}

static int fs_mkdir(void *ctx, const char *path) {
    (void)ctx;
    return nx_mkdir(path) == 0 ? 0 : -1;
}

/* Delete one file. The kernel's "unlink" (27) takes files only; nx_remove
 * (32, "rmdir") now takes empty folders only. 0 or a negative code. */
#define AI_SYS_UNLINK 27
static int ai_unlink(const char *path) {
    return (int)syscall1(AI_SYS_UNLINK, (int64_t)path);
}

static int fs_write(void *ctx, const char *path, const uint8_t *data, uint32_t size, int executable) {
    (void)ctx; (void)executable;   /* FAT has no executable bit, and the kernel uses none on NXFS */
    int fd = nx_open(path, O_WRONLY | O_CREAT | AI_O_EXCL);
    if (fd < 0) return -1;
    uint32_t done = 0;
    int ok = 1;
    while (done < size) {
        uint32_t chunk = size - done > 65536u ? 65536u : size - done;
        int64_t w = nx_write(fd, data + done, chunk);
        if (w <= 0) { ok = 0; break; }
        done += (uint32_t)w;
    }
    if (nx_close(fd) != 0) ok = 0;
    if (!ok) (void)ai_unlink(path);
    return ok ? 0 : -1;
}

static long fs_read(void *ctx, const char *path, uint8_t *buf, uint32_t cap) {
    (void)ctx;
    int fd = nx_open(path, O_RDONLY);
    if (fd < 0) return -1;
    uint32_t got = 0;
    long rc = 0;
    for (;;) {
        if (got == cap) {
            uint8_t extra;
            if (nx_read(fd, &extra, 1) != 0) rc = -1;   /* larger than cap */
            break;
        }
        int64_t r = nx_read(fd, buf + got, cap - got);
        if (r < 0) { rc = -1; break; }
        if (r == 0) break;
        got += (uint32_t)r;
    }
    (void)nx_close(fd);
    return rc < 0 ? -1 : (long)got;
}

static int fs_rename(void *ctx, const char *from, const char *to) {
    (void)ctx;
    return nx_rename(from, to) == NX_FS_OK ? 0 : -1;
}

/*
 * Remove a folder tree (depth-first, bounded) or a file. Missing is fine.
 * rmdir comes first and only "not empty" leads to emptying the folder: the
 * second name an interrupted rename leaves is removed by the kernel's rmdir
 * even though the folder has content, because that belongs to the other
 * name (kernel/src/fs/fat.c, fat_vfs_unlink). Emptying it would empty the
 * installed app.
 */
static int ai_remove(const char *path, int depth) {
    nxrelay_kind_t kind;
    int r = nxrelay_stat(path, &kind, 0);
    if (r == NXRELAY_ERR_NOT_FOUND) return 0;
    if (r != NXRELAY_OK) return -1;
    r = nx_remove(path);
    if (r == NX_FS_OK) return 0;
    if (kind != NXRELAY_KIND_FOLDER || r != NX_FS_NOT_EMPTY) return -1;
    if (depth >= AI_TREE_DEPTH) return -1;
    static nx_dirent_t ents[AI_TREE_DEPTH][AI_DIR_BATCH];
    /* Children are removed in batches until the folder is empty */
    for (int round = 0; round < 4096; round++) {
        uint32_t count = 0;
        if (nx_readdir(path, ents[depth], AI_DIR_BATCH, &count) != 0) return -1;
        int removed = 0;
        for (uint32_t i = 0; i < count && i < AI_DIR_BATCH; i++) {
            nx_dirent_t *e = &ents[depth][i];
            e->name[NX_DIRENT_NAME_MAX] = '\0';
            if (e->name[0] == '\0' || (e->name[0] == '.' && (e->name[1] == '\0' ||
                (e->name[1] == '.' && e->name[2] == '\0')))) continue;
            char child[NXINSTALL_PATH_MAX];
            child[0] = '\0';
            ai_cat(child, (int)sizeof(child), path);
            ai_cat(child, (int)sizeof(child), "/");
            ai_cat(child, (int)sizeof(child), e->name);
            if (ai_len(child) >= (int)sizeof(child) - 1) return -1;
            if (ai_remove(child, depth + 1) != 0) return -1;
            removed++;
        }
        if (removed == 0) break;
    }
    return nx_remove(path) == NX_FS_OK ? 0 : -1;
}

static int fs_remove_tree(void *ctx, const char *path) {
    (void)ctx;
    return ai_remove(path, 0);
}

/* fsync flushes the whole volume, so any file or folder on it will do */
static int fs_flush(void *ctx, const char *path) {
    (void)ctx;
    int fd = nx_open(path, O_RDONLY);
    if (fd < 0) return -1;
    int rc = nx_fsync(fd);
    if (nx_close(fd) != 0) rc = -1;
    return rc == 0 ? 0 : -1;
}

static int fs_find(void *ctx, const char *dir, const char *prefix, uint32_t skip, char *name, uint32_t cap) {
    (void)ctx;
    static nx_dirent_t ents[AI_FIND_MAX];
    uint32_t count = 0;
    if (nx_readdir(dir, ents, AI_FIND_MAX, &count) != 0) return -1;
    if (count > AI_FIND_MAX) count = AI_FIND_MAX;
    int cut = count == AI_FIND_MAX;    /* there may be entries that were not returned */
    for (uint32_t i = 0; i < count; i++) {
        nx_dirent_t *e = &ents[i];
        e->name[NX_DIRENT_NAME_MAX] = '\0';
        int k = 0;
        while (prefix[k] && e->name[k] == prefix[k]) k++;
        if (prefix[k] || (uint32_t)ai_len(e->name) >= cap) continue;
        if (skip > 0) { skip--; continue; }
        ai_copy(name, (int)cap, e->name);
        return 1;
    }
    return cut ? -1 : 0;
}

static void fs_log(void *ctx, const char *line) {
    (void)ctx;
    ai_log(line);
}

static const nxinstall_fs_t k_fs = {
    0, fs_kind, fs_mkdir, fs_write, fs_read, fs_rename, fs_remove_tree, fs_flush, fs_find, fs_log
};

const nxinstall_fs_t *app_install_fs(void) { return &k_fs; }

void app_install_recover(void) {
    uint32_t repaired = 0, failed = 0;
    nxinstall_status_t st = nxinstall_recover(APP_INSTALL_ROOT, &k_fs, g_ai_scratch, &repaired, &failed);
    if (st != NXINSTALL_OK) {
        ai_log("warning: an interrupted install could not be cleaned up; the next start tries again");
    } else if (repaired) {
        ai_log("interrupted installs cleaned up");
    } else {
        serial_puts("[INSTALL] no interrupted installs\n");
    }
}

void app_install_tidy_permissions(void) {
    if (app_permissions_tidy(APP_INSTALL_ROOT, &k_fs) != 0)
        ai_log("warning: the permissions of a removed app could not be cleared; the next start tries again");
}

/* ============ Trusted keys ============ */

/* Load /System/Library/Keys/packages/<name>.pub (read-only under SIP) */
static void ai_load_keys(void) {
    static nx_dirent_t ents[NXSIGN_MAX_KEYS + 8];
    uint32_t found = 0;
    g_ai.key_count = 0;
    uint32_t count = 0;
    if (nx_readdir(APP_INSTALL_KEYS_DIR, ents, NXSIGN_MAX_KEYS + 8, &count) != 0) {
        ai_log("no trusted package keys: " APP_INSTALL_KEYS_DIR " is missing");
        count = 0;                         /* the store's keys may still do */
    }
    if (count > NXSIGN_MAX_KEYS + 8) count = NXSIGN_MAX_KEYS + 8;
    for (uint32_t i = 0; i < count && found < NXSIGN_MAX_KEYS; i++) {
        nx_dirent_t *e = &ents[i];
        e->name[NX_DIRENT_NAME_MAX] = '\0';
        if (e->type != NX_DIRENT_FILE || e->name[0] == '.' || !ai_ends_with_ci(e->name, ".pub")) continue;
        char path[NXRELAY_PATH_MAX];
        path[0] = '\0';
        ai_cat(path, (int)sizeof(path), APP_INSTALL_KEYS_DIR "/");
        ai_cat(path, (int)sizeof(path), e->name);
        char text[NXSIGN_KEY_TEXT_MAX];
        long n = fs_read(0, path, (uint8_t *)text, sizeof(text));
        uint8_t pub[NXSIGN_KEY_LEN];
        /* The key's name, as the dialog and the log show it: the file name
         * without ".pub" */
        char name[NXSIGN_NAME_MAX];
        ai_copy(name, (int)sizeof(name), e->name);
        int nl = ai_len(name);
        if (nl > 4 && ai_ends_with_ci(name, ".pub")) name[nl - 4] = '\0';
        if (n <= 0 || nxsign_parse_public(text, (size_t)n, pub) != NXSIGN_OK ||
            nxsign_key_init(&g_ai.image_keys[found], pub, name) != NXSIGN_OK) {
            ai_log2("ignored a malformed key file: ", path);
            continue;
        }
        found++;
    }
    g_ai.key_count = (uint32_t)nxstore_package_keys(store_state(), g_ai.image_keys, found, g_ai.keys);
}

/* The store's rules about the key that signed a package. Asked at the
 * request and again at the install, when a list may have come in between */
static int ai_allow(void *ctx, const nxmanifest_t *m, const uint8_t key_id[NXSIGN_ID_LEN], const uint8_t sha[32], char *why) {
    (void)ctx;
    return nxstore_allow(store_state(), m, key_id, sha, nx_rtc_unix(), why);
}
static const nxinstall_policy_t k_policy = { 0, ai_allow };

/* ============ Dialog state ============ */

static void ai_free(void) {
    if (g_ai.buf) nx_mfree(g_ai.buf);
    g_ai.buf = 0;
    g_ai.len = 0;
}

static void ai_show_result(const char *title, const char *message) {
    ai_free();
    ai_copy(g_ai.title, (int)sizeof(g_ai.title), title);
    ai_copy(g_ai.message, (int)sizeof(g_ai.message), message);
    g_ai.state = AI_RESULT;
    g_ai.hovered = -1;
    g_ai.pressed = -1;
}

int app_install_active(void) {
    return g_ai.state != AI_IDLE;
}

int app_install_request(const char *path, const char *requester) {
    if (g_ai.state != AI_IDLE) return AI_ERR_BUSY;
    if (!path || path[0] != '/' || !ai_ends_with_ci(path, ".nxpkg")) return AI_ERR_INVAL;

    char canon[NXRELAY_PATH_MAX];
    if (nxrelay_normalize(path, canon, (int)sizeof(canon)) != NXRELAY_OK) return AI_ERR_INVAL;
    ai_copy(g_ai.source, (int)sizeof(g_ai.source), canon);
    ai_copy(g_ai.requester, (int)sizeof(g_ai.requester), (requester && requester[0]) ? requester : "an unidentified app");
    ai_log2("request to install ", canon);
    ai_log2("  asked by ", g_ai.requester);

    nxrelay_kind_t kind;
    uint64_t size = 0;
    if (nxrelay_stat(canon, &kind, &size) != NXRELAY_OK || kind != NXRELAY_KIND_FILE) {
        ai_log("refused: the package file does not exist");
        return AI_ERR_NOENT;
    }
    if (size == 0 || size > APP_INSTALL_MAX_BYTES) {
        ai_log("refused: the package is empty or larger than 32 MB");
        ai_show_result("Cannot Install", "The package is empty or larger than 32 MB.");
        return AI_ERR_TOOBIG;
    }
    g_ai.buf = (uint8_t *)nx_malloc(size);
    if (!g_ai.buf) {
        ai_log("refused: out of memory");
        return AI_ERR_NOMEM;
    }
    /* Read exactly the size stat reported; a file that grows or shrinks
     * meanwhile fails the length check in nxapp_check_package */
    long got = fs_read(0, canon, g_ai.buf, (uint32_t)size);
    if (got < 0) {
        ai_log("refused: the package could not be read (or changed while reading)");
        ai_show_result("Cannot Install", "The package could not be read.");
        return AI_ERR_INVAL;
    }
    g_ai.len = (uint32_t)got;

    nxpkg_t pkg;
    char why[NXAPP_ERROR_MAX];
    if (nxapp_check_package(g_ai.buf, g_ai.len, &pkg, &g_ai.manifest, why) != NXAPP_OK) {
        ai_log2("refused: ", why);
        char msg[AI_TEXT_MAX];
        ai_copy(msg, (int)sizeof(msg), "This package is damaged or not a NeolyxOS app, so it was not installed (");
        ai_cat(msg, (int)sizeof(msg), why);
        ai_cat(msg, (int)sizeof(msg), ").");
        ai_show_result("Cannot Install", msg);
        return AI_ERR_PERM;
    }
    ai_load_keys();
    size_t which = 0;
    nxsign_status_t sst = nxsign_verify(&pkg, g_ai.keys, g_ai.key_count, &which);
    if (sst != NXSIGN_OK) {
        ai_log2("refused: ", nxsign_strerror(sst));
        char msg[AI_TEXT_MAX];
        ai_copy(msg, (int)sizeof(msg), g_ai.manifest.name);
        ai_cat(msg, (int)sizeof(msg), " was not installed: ");
        ai_cat(msg, (int)sizeof(msg), nxsign_strerror(sst));
        ai_cat(msg, (int)sizeof(msg), ". Only apps signed by a trusted developer can be installed.");
        ai_show_result("Cannot Install", msg);
        return AI_ERR_PERM;
    }
    ai_copy(g_ai.signer, (int)sizeof(g_ai.signer), g_ai.keys[which].name);
    uint8_t sha[NXCAT_HASH_LEN];
    why[0] = '\0';
    if (nxstore_hash(g_ai.buf, g_ai.len, sha) != 0 || !ai_allow(0, &g_ai.manifest, g_ai.keys[which].id, sha, why)) {
        ai_log2("refused: ", why);
        char msg[AI_TEXT_MAX];
        ai_copy(msg, (int)sizeof(msg), g_ai.manifest.name);
        ai_cat(msg, (int)sizeof(msg), " was not installed: ");
        ai_cat(msg, (int)sizeof(msg), why[0] ? why : "it could not be checked");
        ai_cat(msg, (int)sizeof(msg), ".");
        ai_show_result("Cannot Install", msg);
        return AI_ERR_PERM;
    }

    /* What is installed: refuse an older version now, with a reason the user
     * can act on. nxinstall_package applies the same rules again. */
    nxmanifest_t installed;
    int replacing = 0;
    char bad[NXAPP_ERROR_MAX];
    nxinstall_status_t ist = nxinstall_check_installed(APP_INSTALL_ROOT, &g_ai.manifest, &k_fs, g_ai_scratch,
                                                       &installed, &replacing, bad);
    if (ist != NXINSTALL_OK) {
        char msg[AI_TEXT_MAX];
        ai_copy(msg, (int)sizeof(msg), "Nothing was changed. ");
        ai_cat(msg, (int)sizeof(msg), bad[0] ? bad : nxinstall_strerror(ist));
        ai_cat(msg, (int)sizeof(msg), ".");
        ai_show_result(ist == NXINSTALL_ERR_OLDER ? "A Newer Version Is Installed" : "Cannot Install", msg);
        return AI_ERR_PERM;
    }

    /* Ask the user */
    const nxmanifest_t *old = replacing ? &installed : 0;
    app_install_title(g_ai.title, (int)sizeof(g_ai.title), &g_ai.manifest, old);
    g_ai.message[0] = '\0';
    if (nxstore_withdrawn(store_state(), g_ai.manifest.bundle_id, g_ai.manifest.version))
        ai_copy(g_ai.message, (int)sizeof(g_ai.message), "Warning: the store no longer offers this app. ");
    int lead = ai_len(g_ai.message);
    app_install_describe(g_ai.message + lead, (int)sizeof(g_ai.message) - lead, &g_ai.manifest, old, g_ai.signer, g_ai.requester);
    g_ai.state = AI_CONFIRM;
    g_ai.hovered = -1;
    g_ai.pressed = -1;
    ai_log2("waiting for the user to confirm ", g_ai.manifest.bundle_id);
    return 0;
}

static void ai_do_install(void) {
    nxinstall_result_t res;
    char err[NXAPP_ERROR_MAX];
    if (app_permissions_ready(APP_INSTALL_ROOT, g_ai.manifest.name, &k_fs) != 0) {
        ai_log2("not installed, the permissions of an earlier app could not be cleared: ", g_ai.manifest.bundle_id);
        ai_show_result("Install Failed", "Nothing was changed. The disk could not clear the permissions of an app that was removed.");
        return;
    }
    nxinstall_status_t st = nxinstall_package_with(g_ai.buf, g_ai.len, APP_INSTALL_ROOT, g_ai.keys,
                                                   g_ai.key_count, &k_policy, &k_fs, g_ai_scratch, &res, err);
    char msg[AI_TEXT_MAX];
    if (st == NXINSTALL_OK) {
        ai_copy(msg, (int)sizeof(msg), res.manifest.name);
        ai_cat(msg, (int)sizeof(msg), res.replaced ? " was updated in " : " was installed in ");
        ai_cat(msg, (int)sizeof(msg), res.bundle_path);
        ai_cat(msg, (int)sizeof(msg), ". Find it in the app drawer.");
        app_drawer_scan_apps();
        ai_show_result(res.replaced ? "App Updated" : "App Installed", msg);
    } else {
        ai_copy(msg, (int)sizeof(msg), res.changed
                ? "The disk reported an error. Restart NeolyxOS to repair the app. "
                : "Nothing was changed. ");
        if (res.changed) app_drawer_scan_apps();
        ai_cat(msg, (int)sizeof(msg), err[0] ? err : nxinstall_strerror(st));
        ai_show_result("Install Failed", msg);
    }
}

/* ============ Removing ============ */

/* Read <APP_INSTALL_ROOT>/<folder>/manifest.npa. 0 or -1 */
static int ai_installed_manifest(const char *bundle, nxmanifest_t *m) {
    char path[NXRELAY_PATH_MAX];
    path[0] = '\0';
    ai_cat(path, (int)sizeof(path), bundle);
    ai_cat(path, (int)sizeof(path), "/" NXPKG_MANIFEST_NAME);
    if (ai_len(path) >= (int)sizeof(path) - 1) return -1;
    long n = fs_read(0, path, g_ai_scratch, sizeof(g_ai_scratch));
    return n > 0 && nxmanifest_parse((const char *)g_ai_scratch, (size_t)n, m, 0) == NXMANIFEST_OK ? 0 : -1;
}

int app_remove_request(const char *bundle) {
    if (g_ai.state != AI_IDLE) return AI_ERR_BUSY;
    static const char root[] = APP_INSTALL_ROOT "/";
    if (!bundle) return AI_ERR_INVAL;
    for (int i = 0; root[i]; i++) if (bundle[i] != root[i]) return AI_ERR_INVAL;
    if (ai_installed_manifest(bundle, &g_ai.manifest) != 0) {
        ai_log2("cannot remove, no valid manifest: ", bundle);
        ai_show_result("Cannot Remove", "The app's description cannot be read. Restart NeolyxOS and try again.");
        return AI_ERR_NOENT;
    }
    if (desktop_app_runs_under(bundle)) {
        char msg[AI_TEXT_MAX];
        ai_copy(msg, (int)sizeof(msg), g_ai.manifest.name);
        ai_cat(msg, (int)sizeof(msg), " is open. Close it, then remove it.");
        ai_show_result("Cannot Remove", msg);
        return AI_ERR_BUSY;
    }
    ai_copy(g_ai.source, (int)sizeof(g_ai.source), bundle);
    app_remove_title(g_ai.title, (int)sizeof(g_ai.title), &g_ai.manifest);
    app_remove_describe(g_ai.message, (int)sizeof(g_ai.message), &g_ai.manifest,
                        nxstore_withdrawn(store_state(), g_ai.manifest.bundle_id, g_ai.manifest.version));
    g_ai.state = AI_REMOVE;
    g_ai.hovered = -1;
    g_ai.pressed = -1;
    ai_log2("waiting for the user to confirm the removal of ", g_ai.manifest.bundle_id);
    return 0;
}

static void ai_do_remove(void) {
    char err[NXAPP_ERROR_MAX], msg[AI_TEXT_MAX];
    if (desktop_app_runs_under(g_ai.source)) {
        ai_show_result("Cannot Remove", "The app was opened again. Close it, then remove it.");
        return;
    }
    int changed = 0;
    nxinstall_status_t st = app_remove_run(APP_INSTALL_ROOT, g_ai.manifest.name, g_ai.manifest.bundle_id, &k_fs,
                                           g_ai_scratch, &changed, err);
    app_drawer_scan_apps();
    if (st == NXINSTALL_OK) {
        ai_copy(msg, (int)sizeof(msg), g_ai.manifest.name);
        ai_cat(msg, (int)sizeof(msg), " was removed.");
        ai_show_result("App Removed", msg);
        return;
    }
    ai_copy(msg, (int)sizeof(msg), changed ? "The disk reported an error. Restart NeolyxOS to repair the app. "
                                           : "The app is still installed. ");
    ai_cat(msg, (int)sizeof(msg), err[0] ? err : nxinstall_strerror(st));
    ai_show_result("Remove Failed", msg);
}

void app_install_warn_withdrawn(void) {
    static nxmanifest_t m;
    if (nxstore_status(store_state(), nx_rtc_unix()) <= NXSTORE_NO_KEYS) return;
    for (uint32_t i = 0; i < AI_FIND_MAX; i++) {
        char name[NXINSTALL_NAME_MAX + 8], path[NXRELAY_PATH_MAX], text[160];
        if (fs_find(0, APP_INSTALL_ROOT, "", i, name, sizeof(name)) != 1) return;
        if (name[0] == '.' || !ai_ends_with_ci(name, ".app")) continue;
        ai_copy(path, (int)sizeof(path), APP_INSTALL_ROOT "/");
        ai_cat(path, (int)sizeof(path), name);
        if (ai_installed_manifest(path, &m) != 0 || !nxstore_withdrawn(store_state(), m.bundle_id, m.version)) continue;
        ai_log2("installed, but withdrawn by the store: ", m.bundle_id);
        ai_copy(text, (int)sizeof(text), "The store withdrew version ");
        ai_cat(text, (int)sizeof(text), m.version);
        ai_cat(text, (int)sizeof(text), ". To remove it, right-click it in the app drawer.");
        notification_push(m.name, "App withdrawn", text, 0xFFFF9F0A);
    }
}

static void ai_cancel(void) {
    if (g_ai.state == AI_REMOVE) ai_log2("removal cancelled by the user: ", g_ai.manifest.bundle_id);
    if (g_ai.state == AI_CONFIRM) ai_log2("cancelled by the user: ", g_ai.manifest.bundle_id);
    ai_free();
    g_ai.state = AI_IDLE;
}

/* ============ Drawing and input ============ */

static nxc_rect_t g_ai_rect;
static int g_ai_screen_w = 0, g_ai_screen_h = 0;

void app_install_render(nxc_canvas_t *c) {
    if (g_ai.state == AI_IDLE || !c || !c->target) return;
    g_ai_screen_w = c->target->width;
    g_ai_screen_h = c->target->height;
    float w = (float)g_ai_screen_w, h = (float)g_ai_screen_h;
    (void)nxglass_scrim(c, nxc_rect(0, 0, w, h), 0.45f);
    g_ai_rect = nxglass_dialog_rect(w * 0.5f, h * 0.45f, g_ai.message);
    if (g_ai.state == AI_CONFIRM) {
        (void)nxglass_dialog(c, g_ai_rect, NXSYM_SHIELD, g_ai.title, g_ai.message, k_confirm_buttons, 2,
                             AI_BTN_CANCEL, g_ai.hovered, g_ai.pressed);
    } else if (g_ai.state == AI_REMOVE) {
        (void)nxglass_dialog(c, g_ai_rect, NXSYM_INFO, g_ai.title, g_ai.message, k_remove_buttons, 2,
                             AI_BTN_CANCEL, g_ai.hovered, g_ai.pressed);
    } else {
        (void)nxglass_dialog(c, g_ai_rect, NXSYM_INFO, g_ai.title, g_ai.message, k_result_buttons, 1,
                             0, g_ai.hovered, g_ai.pressed);
    }
}

int app_install_handle_mouse(int32_t x, int32_t y, uint8_t buttons, uint8_t prev_buttons) {
    if (g_ai.state == AI_IDLE) return 0;
    if (g_ai_screen_w == 0) return 1;          /* not drawn yet: nothing to click */
    const char *const *b = g_ai.state == AI_CONFIRM ? k_confirm_buttons
                         : g_ai.state == AI_REMOVE ? k_remove_buttons : k_result_buttons;
    int count = g_ai.state == AI_RESULT ? 1 : 2;
    int at = nxglass_dialog_button_at(g_ai_rect, b, count, x, y);
    g_ai.hovered = at;
    int down = (buttons & 1) != 0, was_down = (prev_buttons & 1) != 0;
    if (down && !was_down) g_ai.pressed = at;
    if (!down && was_down) {
        int clicked = (at >= 0 && at == g_ai.pressed) ? at : -1;
        g_ai.pressed = -1;
        if (clicked >= 0) {
            if (g_ai.state == AI_RESULT) {
                g_ai.state = AI_IDLE;
            } else if (clicked == AI_BTN_INSTALL) {
                ai_log2("confirmed by the user: ", g_ai.manifest.bundle_id);
                if (g_ai.state == AI_REMOVE) ai_do_remove();
                else ai_do_install();
            } else {
                ai_cancel();
            }
        }
    }
    return 1;
}

int app_install_handle_key(uint8_t scancode, uint8_t pressed) {
    if (g_ai.state == AI_IDLE) return 0;
    if (!pressed) return 1;
    /* Esc (0x01) and Enter (0x1C) never install or remove: that needs a click */
    if (scancode == 0x01 || scancode == 0x1C) {
        if (g_ai.state == AI_RESULT) g_ai.state = AI_IDLE;
        else ai_cancel();
    }
    return 1;
}
