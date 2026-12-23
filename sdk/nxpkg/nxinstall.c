/*
 * NeolyxOS SDK - install an .nxpkg application package (see nxinstall.h)
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxinstall.h"
#include <nxcrypto/sha2.h>
#include <nxcrypto/common.h>

/* ============ Small string helpers (freestanding) ============ */

static size_t s_len(const char *s) {
    size_t n = 0;
    while (s[n] != '\0') n++;
    return n;
}

static int s_eq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

/* Append @src to @dst (capacity @cap). Returns 0, or -1 if it does not fit
 * (then @dst is left NUL-terminated but must not be used). */
static int s_cat(char *dst, size_t cap, const char *src) {
    size_t n = s_len(dst);
    size_t m = s_len(src);
    if (n + m + 1 > cap) return -1;
    for (size_t i = 0; i <= m; i++) dst[n + i] = src[i];
    return 0;
}

/* dst = a + b + c (any may be ""). Returns 0 or -1 when too long. */
static int s_join3(char *dst, size_t cap, const char *a, const char *b, const char *c) {
    if (cap == 0) return -1;
    dst[0] = '\0';
    return (s_cat(dst, cap, a) || s_cat(dst, cap, b) || s_cat(dst, cap, c)) ? -1 : 0;
}

/* ============ Logging ============ */

typedef struct {
    const nxinstall_fs_t *fs;
    char *error;
} ctx_t;

/* Log one line made of up to four parts and copy it to the error buffer
 * when @is_error. Parts may be NULL. */
static void report(ctx_t *c, int is_error, const char *a, const char *b,
                   const char *d, const char *e) {
    char line[NXINSTALL_LOG_MAX];
    line[0] = '\0';
    const char *parts[5] = { "nxinstall: ", a, b, d, e };
    for (int i = 0; i < 5; i++) {
        if (!parts[i]) continue;
        size_t n = s_len(line);
        for (size_t k = 0; parts[i][k] != '\0' && n < sizeof(line) - 1; k++) line[n++] = parts[i][k];
        line[n] = '\0';
    }
    if (c->fs->log) c->fs->log(c->fs->ctx, line);
    if (is_error && c->error) {
        const char *msg = line + 11;           /* without the "nxinstall: " prefix */
        size_t n = 0;
        for (; msg[n] != '\0' && n < NXAPP_ERROR_MAX - 1; n++) c->error[n] = msg[n];
        c->error[n] = '\0';
    }
}

static void u32_to_dec(uint32_t v, char out[11]) {
    char tmp[11];
    int n = 0;
    do { tmp[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < 10);
    for (int i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
    out[n] = '\0';
}

/* ============ Checks ============ */

int nxinstall_name_ok(const char *name) {
    if (!name) return 0;
    size_t n = s_len(name);
    if (n == 0 || n > NXINSTALL_NAME_MAX) return 0;
    if (name[0] == '.' || name[0] == ' ') return 0;
    if (name[n - 1] == '.' || name[n - 1] == ' ') return 0;
    for (size_t i = 0; i < n; i++) {
        char ch = name[i];
        int ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                 ch == ' ' || ch == '.' || ch == '_' || ch == '-';
        if (!ok) return 0;
    }
    return 1;
}

/* Absolute, no trailing '/', no empty, "." or ".." component */
static int root_ok(const char *root) {
    if (!root || root[0] != '/') return 0;
    size_t n = s_len(root);
    if (n < 2 || n > NXINSTALL_PATH_MAX / 2 || root[n - 1] == '/') return 0;
    const char *p = root + 1;
    while (*p) {
        const char *s = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - s);
        if (len == 0) return 0;
        if (len == 1 && s[0] == '.') return 0;
        if (len == 2 && s[0] == '.' && s[1] == '.') return 0;
        if (*p == '/') p++;
    }
    return 1;
}

/* ============ Writing the staging folder ============ */

/*
 * Create every folder above @rel inside @base (base exists). @rel was
 * checked by nxpkg_open (relative, no "." / ".." parts, no backslash).
 */
static int make_parents(const nxinstall_fs_t *fs, const char *base, const char *rel) {
    char path[NXINSTALL_PATH_MAX];
    if (s_join3(path, sizeof(path), base, "/", "") != 0) return -1;
    size_t base_len = s_len(path);
    size_t rel_len = s_len(rel);
    if (base_len + rel_len + 1 > sizeof(path)) return -1;
    for (size_t i = 0; i < rel_len; i++) {
        if (rel[i] == '/') {
            path[base_len + i] = '\0';
            int k = fs->kind(fs->ctx, path);
            if (k == NXINSTALL_KIND_NONE) {
                if (fs->mkdir(fs->ctx, path) != 0) return -1;
            } else if (k != NXINSTALL_KIND_DIR) {
                return -1;
            }
        }
        path[base_len + i] = rel[i];
    }
    return 0;
}

static int write_staging(ctx_t *c, const nxpkg_t *pkg, const char *staging) {
    const nxinstall_fs_t *fs = c->fs;
    if (fs->mkdir(fs->ctx, staging) != 0) {
        report(c, 1, "cannot create the staging folder ", staging, NULL, NULL);
        return -1;
    }
    for (uint32_t i = 0; i < pkg->file_count; i++) {
        nxpkg_entry_t e;
        if (nxpkg_entry(pkg, i, &e) != NXPKG_OK) {
            report(c, 1, "cannot read a file entry of the package", NULL, NULL, NULL);
            return -1;
        }
        char path[NXINSTALL_PATH_MAX];
        if (s_join3(path, sizeof(path), staging, "/", e.path) != 0) {
            report(c, 1, "path too long: ", e.path, NULL, NULL);
            return -1;
        }
        if (make_parents(fs, staging, e.path) != 0) {
            report(c, 1, "cannot create the folders for ", e.path, NULL, NULL);
            return -1;
        }
        if (fs->write_file(fs->ctx, path, e.data, e.size, e.mode == NXPKG_MODE_EXEC) != 0) {
            report(c, 1, "cannot write ", path, NULL, NULL);
            return -1;
        }
    }
    return 0;
}

/* ============ Leftovers of an interrupted install ============ */

#define STAGING_PREFIX   ".staging-"
#define PREVIOUS_PREFIX  ".previous-"
#define REMOVING_PREFIX  ".removing-"

typedef struct {
    const char *root;
    char final[NXINSTALL_PATH_MAX];      /* <root>/<name>.app */
    char staging[NXINSTALL_PATH_MAX];
    char previous[NXINSTALL_PATH_MAX];
    char removing[NXINSTALL_PATH_MAX];
} paths_t;

/* @name_app is the bundle folder name with ".app". Returns 0 or -1. */
static int make_paths(paths_t *p, const char *root, const char *name_app) {
    p->root = root;
    return (s_join3(p->final, sizeof(p->final), root, "/", name_app) != 0 ||
            s_join3(p->staging, sizeof(p->staging), root, "/" STAGING_PREFIX, name_app) != 0 ||
            s_join3(p->previous, sizeof(p->previous), root, "/" PREVIOUS_PREFIX, name_app) != 0 ||
            s_join3(p->removing, sizeof(p->removing), root, "/" REMOVING_PREFIX, name_app) != 0) ? -1 : 0;
}

static int fs_ok(const nxinstall_fs_t *fs) {
    return fs && fs->kind && fs->mkdir && fs->write_file && fs->read_file &&
           fs->rename && fs->remove_tree && fs->flush && fs->find;
}

/* Read the manifest of the bundle at @bundle. 1 = valid, 0 = not. */
static int read_manifest(const nxinstall_fs_t *fs, const char *bundle, uint8_t *scratch, nxmanifest_t *m) {
    char path[NXINSTALL_PATH_MAX];
    if (s_join3(path, sizeof(path), bundle, "/", NXPKG_MANIFEST_NAME) != 0) return 0;
    long n = fs->read_file(fs->ctx, path, scratch, NXINSTALL_MANIFEST_READ_MAX);
    return n > 0 && nxmanifest_parse((const char *)scratch, (size_t)n, m, NULL) == NXMANIFEST_OK;
}

/*
 * Bring one app back to a whole state. The order of nxinstall_package
 * leaves only these cases, whatever step it was cut at:
 *
 *   final   previous  meaning                              action
 *   there   any       final is whole (a bundle gets that   remove the others
 *                     name only by a rename of a flushed
 *                     folder)
 *   absent  there     cut between the two renames          previous -> final
 *   absent  absent    a first install was cut              remove staging
 *
 * A cut inside a rename can leave both names on one folder. remove_tree
 * must then drop only the name (see nxinstall_fs_t).
 *
 * A folder nxinstall_remove was deleting is deleted in every case.
 *
 * The staging folder goes first and nothing is logged before the end: on
 * FAT the half-written files in it may use clusters the disk still lists as
 * free, so nothing may be written until they are gone.
 *
 * Returns 1 when something was repaired, 0 when there was nothing to do,
 * -1 on a failure (reported; nothing that may be the only good copy is
 * removed).
 */
static int recover_one(ctx_t *c, const paths_t *p, uint8_t *scratch) {
    const nxinstall_fs_t *fs = c->fs;
    int kf = fs->kind(fs->ctx, p->final);
    int ks = fs->kind(fs->ctx, p->staging);
    int kp = fs->kind(fs->ctx, p->previous);
    int kr = fs->kind(fs->ctx, p->removing);
    if (kf < 0 || ks < 0 || kp < 0 || kr < 0) {
        report(c, 1, "cannot look for an interrupted install of ", p->final, NULL, NULL);
        return -1;
    }
    if (ks == NXINSTALL_KIND_NONE && kp == NXINSTALL_KIND_NONE && kr == NXINSTALL_KIND_NONE) return 0;

    /* A failure here must not stop the previous copy from coming back */
    int staging_left = ks != NXINSTALL_KIND_NONE && fs->remove_tree(fs->ctx, p->staging) != 0;
    int removing_left = kr != NXINSTALL_KIND_NONE && fs->remove_tree(fs->ctx, p->removing) != 0;

    int restored = 0;
    if (kp != NXINSTALL_KIND_NONE) {
        nxmanifest_t m;
        if (kf != NXINSTALL_KIND_NONE) {
            if (!read_manifest(fs, p->final, scratch, &m)) {
                /* Not something this engine leaves; the previous copy may be
                 * the only good one, so keep both */
                report(c, 1, p->final, " has no valid manifest; its previous copy is kept at ", p->previous, NULL);
                return -1;
            }
        } else if (read_manifest(fs, p->previous, scratch, &m)) {
            /* fs->rename refuses an existing target, so a final that kind()
             * wrongly called missing is never overwritten */
            if (fs->rename(fs->ctx, p->previous, p->final) != 0) {
                report(c, 1, "cannot put the previous copy back: ", p->previous, NULL, NULL);
                return -1;
            }
            restored = 1;
        } else {
            /* Without a manifest it is a half-removed copy (step 7 of
             * nxinstall_package). With one that cannot be read it may be a
             * good copy on a failing disk: keep it. */
            char mp[NXINSTALL_PATH_MAX];
            if (s_join3(mp, sizeof(mp), p->previous, "/", NXPKG_MANIFEST_NAME) != 0 ||
                fs->kind(fs->ctx, mp) != NXINSTALL_KIND_NONE) {
                report(c, 1, "cannot read the previous copy, kept at ", p->previous, NULL, NULL);
                return -1;
            }
        }
        if (!restored && fs->remove_tree(fs->ctx, p->previous) != 0) {
            report(c, 1, "cannot remove an old previous copy ", p->previous, NULL, NULL);
            return -1;
        }
    }
    if (fs->flush(fs->ctx, p->root) != 0) {
        report(c, 1, "the disk could not save the cleanup of ", p->final, NULL, NULL);
        return -1;
    }
    if (staging_left) {
        report(c, 1, "cannot remove an old staging folder ", p->staging, NULL, NULL);
        return -1;
    }
    if (removing_left) {
        report(c, 1, "cannot delete the rest of a removed app ", p->removing, NULL, NULL);
        return -1;
    }
    if (ks == NXINSTALL_KIND_NONE && kp == NXINSTALL_KIND_NONE) {
        report(c, 0, "deleted the rest of a removed app: ", p->removing, NULL, NULL);
        return 1;
    }
    report(c, 0, "cleaned up an interrupted install of ", p->final,
           restored ? "; the previous version was put back" : NULL, NULL);
    return 1;
}

nxinstall_status_t nxinstall_recover(const char *root, const nxinstall_fs_t *fs, uint8_t *scratch,
                                     uint32_t *repaired, uint32_t *failed) {
    if (repaired) *repaired = 0;
    if (failed) *failed = 0;
    if (!fs_ok(fs) || !scratch || !root_ok(root)) return NXINSTALL_ERR_ARG;
    ctx_t c = { fs, NULL };
    int k = fs->kind(fs->ctx, root);
    if (k == NXINSTALL_KIND_NONE) return NXINSTALL_OK;
    if (k != NXINSTALL_KIND_DIR) {
        report(&c, 0, "cannot look for interrupted installs in ", root, NULL, NULL);
        if (failed) *failed = 1;
        return NXINSTALL_ERR_IO;
    }

    static const char *const prefixes[3] = { PREVIOUS_PREFIX, STAGING_PREFIX, REMOVING_PREFIX };
    int bad = 0;
    for (int i = 0; i < 3; i++) {
        uint32_t skip = 0;                 /* entries that could not be handled */
        for (uint32_t round = 0; round < NXINSTALL_RECOVER_MAX; round++) {
            char entry[NXINSTALL_NAME_MAX + 32];
            int r = fs->find(fs->ctx, root, prefixes[i], skip, entry, (uint32_t)sizeof(entry));
            if (r == 0) break;
            if (r < 0) {
                report(&c, 0, "cannot list ", root, NULL, NULL);
                if (failed) (*failed)++;
                bad = 1;
                break;
            }
            /* "<prefix><name>.app" with a name this engine would use */
            char name[NXINSTALL_NAME_MAX + 32];
            paths_t p;
            size_t plen = s_len(prefixes[i]);
            size_t n = s_len(entry);
            int ok = n > plen + 4 && s_eq(entry + n - 4, ".app") &&
                     s_join3(name, sizeof(name), entry + plen, "", "") == 0;
            if (ok) {
                name[n - plen - 4] = '\0';
                ok = nxinstall_name_ok(name) && make_paths(&p, root, entry + plen) == 0;
            }
            if (!ok) {                     /* not ours: leave it alone */
                skip++;
                continue;
            }
            if (recover_one(&c, &p, scratch) > 0) {
                if (repaired) (*repaired)++;
            } else {
                if (failed) (*failed)++;
                bad = 1;
                skip++;
            }
        }
    }
    return bad ? NXINSTALL_ERR_IO : NXINSTALL_OK;
}

/*
 * Undo the swap after a failure. @moved_old: the old copy is at
 * p->previous; @moved_new: the new copy is at p->final. Returns 1 when the
 * app is as it was before the install, 0 when it is not (reported; the next
 * start repairs it).
 */
static int undo_swap(ctx_t *c, const paths_t *p, int moved_old, int moved_new) {
    const nxinstall_fs_t *fs = c->fs;
    int ok = 1;
    if (moved_new && fs->rename(fs->ctx, p->final, p->staging) != 0) ok = 0;
    /* On a failing disk a rename can report an error and still have added
     * the new name, so look instead of trusting the results */
    if (ok && fs->kind(fs->ctx, p->final) != NXINSTALL_KIND_NONE) ok = 0;
    if (ok && moved_old && fs->rename(fs->ctx, p->previous, p->final) != 0) ok = 0;
    if (!ok) {
        report(c, 0, "could not undo the install of ", p->final, "; the next start repairs it", NULL);
        return 0;
    }
    if (fs->remove_tree(fs->ctx, p->staging) != 0) {
        report(c, 0, "warning: could not remove ", p->staging, "; the next start removes it", NULL);
    }
    return 1;
}

/* ============ What is installed already ============ */

/* Refuse when @have is a higher version of the same app than @m. @where is
 * the bundle @have was read from. */
static nxinstall_status_t check_version(ctx_t *c, const nxmanifest_t *have, const nxmanifest_t *m,
                                        const char *where) {
    int order = 0;
    if (nxmanifest_version_compare(m->version, have->version, &order) != 0) {
        report(c, 1, "refused: cannot compare the version with ", where, NULL, NULL);
        return NXINSTALL_ERR_CONFLICT;
    }
    if (order >= 0) return NXINSTALL_OK;
    char what[NXINSTALL_LOG_MAX];
    if (s_join3(what, sizeof(what), m->name, " ", m->version) != 0) what[0] = '\0';
    report(c, 1, "refused: ", what, " is older than the installed version ", have->version);
    return NXINSTALL_ERR_OLDER;
}

static nxinstall_status_t check_installed(ctx_t *c, const paths_t *p, const nxmanifest_t *m,
                                          uint8_t *scratch, nxmanifest_t *installed, int *replacing) {
    const nxinstall_fs_t *fs = c->fs;
    *replacing = 0;
    int k = fs->kind(fs->ctx, p->final);
    if (k < 0) {
        report(c, 1, "cannot look at ", p->final, NULL, NULL);
        return NXINSTALL_ERR_IO;
    }
    if (k == NXINSTALL_KIND_FILE) {
        report(c, 1, "refused: a file is in the way: ", p->final, NULL, NULL);
        return NXINSTALL_ERR_CONFLICT;
    }
    if (k == NXINSTALL_KIND_DIR) {
        if (!read_manifest(fs, p->final, scratch, installed)) {
            report(c, 1, "refused: ", p->final, " exists and has no valid manifest", NULL);
            return NXINSTALL_ERR_CONFLICT;
        }
        if (!s_eq(installed->bundle_id, m->bundle_id)) {
            report(c, 1, "refused: ", p->final, " belongs to another app: ", installed->bundle_id);
            return NXINSTALL_ERR_CONFLICT;
        }
        nxinstall_status_t st = check_version(c, installed, m, p->final);
        if (st != NXINSTALL_OK) return st;
        *replacing = 1;
    }

    /* The app may have been installed under another name: an old package
     * must not come in beside a newer version either */
    k = fs->kind(fs->ctx, p->root);
    if (k == NXINSTALL_KIND_NONE) return NXINSTALL_OK;
    for (uint32_t i = 0; i < NXINSTALL_APPS_MAX; i++) {
        char entry[NXINSTALL_NAME_MAX + 8];
        int r = k == NXINSTALL_KIND_DIR ? fs->find(fs->ctx, p->root, "", i, entry, (uint32_t)sizeof(entry)) : -1;
        if (r < 0) {
            report(c, 1, "cannot list ", p->root, NULL, NULL);
            return NXINSTALL_ERR_IO;
        }
        if (r == 0) return NXINSTALL_OK;
        size_t n = s_len(entry);
        char path[NXINSTALL_PATH_MAX];
        nxmanifest_t other;
        if (n <= 4 || entry[0] == '.' || !s_eq(entry + n - 4, ".app") ||
            s_join3(path, sizeof(path), p->root, "/", entry) != 0 ||
            !read_manifest(fs, path, scratch, &other) || !s_eq(other.bundle_id, m->bundle_id)) continue;
        nxinstall_status_t st = check_version(c, &other, m, path);
        if (st != NXINSTALL_OK) return st;
    }
    report(c, 1, "refused: too many entries in ", p->root, NULL, NULL);
    return NXINSTALL_ERR_IO;
}

/* The paths of the app called @name. Reported when it cannot be a folder. */
static nxinstall_status_t name_paths(ctx_t *c, paths_t *p, const char *root, const char *name) {
    if (!nxinstall_name_ok(name)) {
        report(c, 1, "refused: the app name cannot be a folder name: ", name, NULL, NULL);
        return NXINSTALL_ERR_NAME;
    }
    char name_app[NXINSTALL_NAME_MAX + 8];
    if (s_join3(name_app, sizeof(name_app), name, ".app", "") != 0 || make_paths(p, root, name_app) != 0) {
        report(c, 1, "refused: install path too long for ", name, NULL, NULL);
        return NXINSTALL_ERR_NAME;
    }
    return NXINSTALL_OK;
}

nxinstall_status_t nxinstall_check_installed(const char *root, const nxmanifest_t *m,
                                             const nxinstall_fs_t *fs, uint8_t *scratch,
                                             nxmanifest_t *installed, int *replacing, char *error) {
    if (error) error[0] = '\0';
    if (!fs_ok(fs) || !m || !scratch || !installed || !replacing || !root_ok(root)) return NXINSTALL_ERR_ARG;
    *replacing = 0;
    ctx_t c = { fs, error };
    paths_t p;
    nxinstall_status_t st = name_paths(&c, &p, root, m->name);
    return st != NXINSTALL_OK ? st : check_installed(&c, &p, m, scratch, installed, replacing);
}

/* ============ Removing an app ============ */

int nxinstall_is_gone(const char *root, const char *folder, const nxinstall_fs_t *fs) {
    paths_t p;
    if (!fs_ok(fs) || !folder || !root_ok(root) || make_paths(&p, root, folder) != 0) return -1;
    if (fs->kind(fs->ctx, root) != NXINSTALL_KIND_DIR) return -1;
    int kf = fs->kind(fs->ctx, p.final), kp = fs->kind(fs->ctx, p.previous);
    if (kf < 0 || kp < 0) return -1;
    return kf == NXINSTALL_KIND_NONE && kp == NXINSTALL_KIND_NONE;
}

nxinstall_status_t nxinstall_remove(const char *root, const char *name, const char *bundle_id,
                                    const nxinstall_fs_t *fs, uint8_t *scratch, int *changed, char *error) {
    if (error) error[0] = '\0';
    if (changed) *changed = 0;
    if (!fs_ok(fs) || !scratch || !changed || !bundle_id || !root_ok(root)) return NXINSTALL_ERR_ARG;
    ctx_t c = { fs, error };
    paths_t p;
    nxinstall_status_t st = name_paths(&c, &p, root, name);
    if (st != NXINSTALL_OK) return st;

    /* Nothing of an earlier install or removal may be left: a previous copy
     * without the app beside it is put back at the next start */
    if (recover_one(&c, &p, scratch) < 0) return NXINSTALL_ERR_IO;

    int k = fs->kind(fs->ctx, p.final);
    if (k < 0) {
        report(&c, 1, "cannot look at ", p.final, NULL, NULL);
        return NXINSTALL_ERR_IO;
    }
    if (k == NXINSTALL_KIND_NONE) {
        report(&c, 1, "not installed: ", p.final, NULL, NULL);
        return NXINSTALL_ERR_MISSING;
    }
    nxmanifest_t m;
    if (k != NXINSTALL_KIND_DIR || !read_manifest(fs, p.final, scratch, &m)) {
        report(&c, 1, "refused: ", p.final, " has no valid manifest", NULL);
        return NXINSTALL_ERR_CONFLICT;
    }
    if (!s_eq(m.bundle_id, bundle_id)) {
        report(&c, 1, "refused: ", p.final, " belongs to another app: ", m.bundle_id);
        return NXINSTALL_ERR_CONFLICT;
    }

    if (fs->rename(fs->ctx, p.final, p.removing) != 0) {
        /* A failing disk can report an error and still have moved it */
        *changed = fs->kind(fs->ctx, p.final) != NXINSTALL_KIND_DIR;
        report(&c, 1, "cannot remove ", p.final, NULL, NULL);
        return NXINSTALL_ERR_IO;
    }
    if (fs->flush(fs->ctx, root) != 0) {
        *changed = fs->rename(fs->ctx, p.removing, p.final) != 0 || fs->kind(fs->ctx, p.final) != NXINSTALL_KIND_DIR;
        report(&c, 1, "the disk could not save the removal of ", p.final, NULL, NULL);
        return NXINSTALL_ERR_IO;
    }
    *changed = 1;
    if (fs->remove_tree(fs->ctx, p.removing) != 0) {
        report(&c, 0, "warning: could not delete ", p.removing, "; the next start does", NULL);
    } else if (fs->flush(fs->ctx, root) != 0) {
        report(&c, 0, "warning: the disk could not save the deletion of ", p.removing, NULL, NULL);
    }
    report(&c, 0, "removed ", p.final, " version ", m.version);
    return NXINSTALL_OK;
}

/* ============ Main entry ============ */

nxinstall_status_t nxinstall_package(const uint8_t *buf, size_t len, const char *root,
                                     const nxsign_key_t *keys, size_t key_count,
                                     const nxinstall_fs_t *fs, uint8_t *scratch,
                                     nxinstall_result_t *out, char *error) {
    return nxinstall_package_with(buf, len, root, keys, key_count, 0, fs, scratch, out, error);
}

nxinstall_status_t nxinstall_package_with(const uint8_t *buf, size_t len, const char *root,
                                          const nxsign_key_t *keys, size_t key_count,
                                          const nxinstall_policy_t *policy,
                                          const nxinstall_fs_t *fs, uint8_t *scratch,
                                          nxinstall_result_t *out, char *error) {
    if (error) error[0] = '\0';
    if (!fs_ok(fs) || !out || !scratch) return NXINSTALL_ERR_ARG;
    ctx_t c = { fs, error };
    for (size_t i = 0; i < sizeof(*out); i++) ((uint8_t *)out)[i] = 0;

    if (!buf || len == 0 || !root_ok(root)) {
        report(&c, 1, "refused: no package or bad install folder", NULL, NULL, NULL);
        return NXINSTALL_ERR_ARG;
    }

    /* 1. Verify everything before writing anything */
    nxpkg_t pkg;
    char why[NXAPP_ERROR_MAX];
    if (nxapp_check_package(buf, len, &pkg, &out->manifest, why) != NXAPP_OK) {
        report(&c, 1, "refused: ", why, NULL, NULL);
        return NXINSTALL_ERR_INVALID;
    }
    const nxmanifest_t *m = &out->manifest;
    out->file_count = pkg.file_count;
    out->total_size = pkg.total_size;

    size_t signer = 0;
    nxsign_status_t sst = (key_count > 0 && keys) ? nxsign_verify(&pkg, keys, key_count, &signer)
                                                  : NXSIGN_ERR_UNKNOWN_KEY;
    if (sst != NXSIGN_OK) {
        report(&c, 1, "refused: ", m->bundle_id, ": ", nxsign_strerror(sst));
        return NXINSTALL_ERR_SIGNATURE;
    }
    s_join3(out->signer, sizeof(out->signer), keys[signer].name, "", "");
    if (policy) {
        uint8_t sha[32];
        why[0] = '\0';
        if (!policy->allow || nxc_sha256(buf, len, sha) != NXC_OK ||
            policy->allow(policy->ctx, m, keys[signer].id, sha, why) != 1) {
            report(&c, 1, "refused: ", m->bundle_id, ": ", why[0] ? why : "not allowed");
            return NXINSTALL_ERR_POLICY;
        }
    }

    /* 2. Folder names */
    paths_t p;
    const char *final_path = p.final;
    nxinstall_status_t nst = name_paths(&c, &p, root, m->name);
    if (nst != NXINSTALL_OK) return nst;

    /* The install folder itself */
    int k = fs->kind(fs->ctx, root);
    if (k == NXINSTALL_KIND_NONE) {
        if (fs->mkdir(fs->ctx, root) != 0) {
            report(&c, 1, "cannot create ", root, NULL, NULL);
            return NXINSTALL_ERR_IO;
        }
    } else if (k != NXINSTALL_KIND_DIR) {
        report(&c, 1, "the install folder is not a folder: ", root, NULL, NULL);
        return NXINSTALL_ERR_IO;
    }

    /* 3. Repair what an interrupted install of this app left, so that
     * below only a whole bundle can be at final_path */
    if (recover_one(&c, &p, scratch) < 0) return NXINSTALL_ERR_IO;

    /* 5 (checked early, before writing): an existing bundle must be this
     * app and not a newer version of it */
    nxmanifest_t installed;
    int replacing = 0;
    nxinstall_status_t cst = check_installed(&c, &p, m, scratch, &installed, &replacing);
    if (cst != NXINSTALL_OK) return cst;

    /* 4. Write everything into the staging folder, then flush: the folder
     * must be whole on the disk before it can get the app's name */
    if (write_staging(&c, &pkg, p.staging) != 0) {
        fs->remove_tree(fs->ctx, p.staging);
        return NXINSTALL_ERR_IO;
    }
    if (fs->flush(fs->ctx, p.staging) != 0) {
        report(&c, 1, "the disk could not save the files of ", m->name, NULL, NULL);
        fs->remove_tree(fs->ctx, p.staging);
        return NXINSTALL_ERR_IO;
    }

    /* 5. Move the old copy aside. Flushed before the next rename, so the
     * disk never holds the new name without the old one being out of the way */
    if (replacing) {
        if (fs->rename(fs->ctx, final_path, p.previous) != 0) {
            report(&c, 1, "cannot move the installed copy aside: ", final_path, NULL, NULL);
            fs->remove_tree(fs->ctx, p.staging);
            return NXINSTALL_ERR_IO;
        }
        if (fs->flush(fs->ctx, p.previous) != 0) {
            report(&c, 1, "the disk could not save moving the installed copy aside: ", final_path, NULL, NULL);
            out->changed = !undo_swap(&c, &p, 1, 0);
            return NXINSTALL_ERR_IO;
        }
    }

    /* 6. Move the new copy in. The flush is the point where the install is done */
    if (fs->rename(fs->ctx, p.staging, final_path) != 0) {
        report(&c, 1, "cannot move the new copy into place: ", final_path, NULL, NULL);
        out->changed = !undo_swap(&c, &p, replacing, 0);
        return NXINSTALL_ERR_IO;
    }
    if (fs->flush(fs->ctx, final_path) != 0) {
        report(&c, 1, "the disk could not save the installed app: ", final_path, NULL, NULL);
        out->changed = !undo_swap(&c, &p, replacing, 1);
        return NXINSTALL_ERR_IO;
    }

    /* 7. The old copy is no longer needed. The new one is safely on the
     * disk, so a failure here is a warning; the next start tries again.
     * Its manifest goes first: a half-removed copy must never look whole. */
    if (replacing) {
        char old_manifest[NXINSTALL_PATH_MAX];
        if (s_join3(old_manifest, sizeof(old_manifest), p.previous, "/", NXPKG_MANIFEST_NAME) != 0 ||
            fs->remove_tree(fs->ctx, old_manifest) != 0 ||
            fs->remove_tree(fs->ctx, p.previous) != 0) {
            report(&c, 0, "warning: could not remove ", p.previous, "; the next start removes it", NULL);
        } else if (fs->flush(fs->ctx, root) != 0) {
            report(&c, 0, "warning: the disk could not save the removal of ", p.previous, NULL, NULL);
        }
    }

    out->changed = 1;
    out->replaced = replacing;
    s_join3(out->bundle_path, sizeof(out->bundle_path), final_path, "", "");
    char files[11], bytes[11];
    u32_to_dec(pkg.file_count, files);
    u32_to_dec(pkg.total_size, bytes);
    char detail[NXINSTALL_LOG_MAX];
    if (s_join3(detail, sizeof(detail), m->bundle_id, " ", m->version) != 0 ||
        s_cat(detail, sizeof(detail), ", ") || s_cat(detail, sizeof(detail), files) ||
        s_cat(detail, sizeof(detail), " files, ") || s_cat(detail, sizeof(detail), bytes) ||
        s_cat(detail, sizeof(detail), " bytes, signed by ") ||
        s_cat(detail, sizeof(detail), out->signer[0] ? out->signer : "?") ||
        s_cat(detail, sizeof(detail), ")")) {
        detail[0] = '\0';
    }
    report(&c, 0, replacing ? "updated " : "installed ", final_path, " (", detail);
    return NXINSTALL_OK;
}

const char *nxinstall_strerror(nxinstall_status_t status) {
    switch (status) {
    case NXINSTALL_OK:           return "installed";
    case NXINSTALL_ERR_ARG:      return "invalid argument";
    case NXINSTALL_ERR_INVALID:  return "the package failed verification";
    case NXINSTALL_ERR_SIGNATURE: return "the package is not signed by a trusted key";
    case NXINSTALL_ERR_NAME:     return "the app name cannot be used as a folder name";
    case NXINSTALL_ERR_CONFLICT: return "another app is installed under that name";
    case NXINSTALL_ERR_IO:       return "a file could not be written";
    case NXINSTALL_ERR_OLDER:    return "a newer version is installed";
    case NXINSTALL_ERR_MISSING:  return "the app is not installed";
    case NXINSTALL_ERR_POLICY:   return "the package may not be installed on this system";
    }
    return "unknown error";
}
