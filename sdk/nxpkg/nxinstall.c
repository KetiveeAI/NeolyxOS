/*
 * NeolyxOS SDK - install an .nxpkg application package (see nxinstall.h)
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxinstall.h"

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

/* ============ Main entry ============ */

nxinstall_status_t nxinstall_package(const uint8_t *buf, size_t len, const char *root,
                                     const nxsign_key_t *keys, size_t key_count,
                                     const nxinstall_fs_t *fs, uint8_t *scratch,
                                     nxinstall_result_t *out, char *error) {
    if (error) error[0] = '\0';
    if (!fs || !fs->kind || !fs->mkdir || !fs->write_file || !fs->read_file ||
        !fs->rename || !fs->remove_tree || !out || !scratch) {
        return NXINSTALL_ERR_ARG;
    }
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

    /* 2. Folder names */
    if (!nxinstall_name_ok(m->name)) {
        report(&c, 1, "refused: the app name cannot be a folder name: ", m->name, NULL, NULL);
        return NXINSTALL_ERR_NAME;
    }
    char final_path[NXINSTALL_PATH_MAX], staging[NXINSTALL_PATH_MAX], previous[NXINSTALL_PATH_MAX];
    char name_app[NXINSTALL_NAME_MAX + 8];
    if (s_join3(name_app, sizeof(name_app), m->name, ".app", "") != 0 ||
        s_join3(final_path, sizeof(final_path), root, "/", name_app) != 0 ||
        s_join3(staging, sizeof(staging), root, "/.staging-", name_app) != 0 ||
        s_join3(previous, sizeof(previous), root, "/.previous-", name_app) != 0) {
        report(&c, 1, "refused: install path too long for ", m->name, NULL, NULL);
        return NXINSTALL_ERR_NAME;
    }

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

    /* 4 (checked early, before writing): an existing bundle must be this app */
    k = fs->kind(fs->ctx, final_path);
    if (k < 0) {
        report(&c, 1, "cannot look at ", final_path, NULL, NULL);
        return NXINSTALL_ERR_IO;
    }
    int replacing = 0;
    if (k == NXINSTALL_KIND_FILE) {
        report(&c, 1, "refused: a file is in the way: ", final_path, NULL, NULL);
        return NXINSTALL_ERR_CONFLICT;
    }
    if (k == NXINSTALL_KIND_DIR) {
        char mpath[NXINSTALL_PATH_MAX];
        nxmanifest_t old;
        long n = -1;
        if (s_join3(mpath, sizeof(mpath), final_path, "/", NXPKG_MANIFEST_NAME) == 0) {
            n = fs->read_file(fs->ctx, mpath, scratch, NXINSTALL_MANIFEST_READ_MAX);
        }
        if (n <= 0 || nxmanifest_parse((const char *)scratch, (size_t)n, &old, NULL) != NXMANIFEST_OK) {
            report(&c, 1, "refused: ", final_path, " exists and has no valid manifest", NULL);
            return NXINSTALL_ERR_CONFLICT;
        }
        if (!s_eq(old.bundle_id, m->bundle_id)) {
            report(&c, 1, "refused: ", final_path, " belongs to another app: ", old.bundle_id);
            return NXINSTALL_ERR_CONFLICT;
        }
        replacing = 1;
    }

    /* Leftovers of an interrupted install */
    if (fs->remove_tree(fs->ctx, staging) != 0) {
        report(&c, 1, "cannot remove an old staging folder ", staging, NULL, NULL);
        return NXINSTALL_ERR_IO;
    }
    if (fs->kind(fs->ctx, previous) != NXINSTALL_KIND_NONE && fs->remove_tree(fs->ctx, previous) != 0) {
        report(&c, 1, "cannot remove an old previous copy ", previous, NULL, NULL);
        return NXINSTALL_ERR_IO;
    }

    /* 3. Write everything into the staging folder */
    if (write_staging(&c, &pkg, staging) != 0) {
        fs->remove_tree(fs->ctx, staging);
        return NXINSTALL_ERR_IO;
    }

    /* 4-5. Swap it in */
    if (replacing && fs->rename(fs->ctx, final_path, previous) != 0) {
        report(&c, 1, "cannot move the installed copy aside: ", final_path, NULL, NULL);
        fs->remove_tree(fs->ctx, staging);
        return NXINSTALL_ERR_IO;
    }
    if (fs->rename(fs->ctx, staging, final_path) != 0) {
        report(&c, 1, "cannot move the new copy into place: ", final_path, NULL, NULL);
        if (replacing && fs->rename(fs->ctx, previous, final_path) != 0) {
            report(&c, 0, "could not restore the previous copy; it is at ", previous, NULL, NULL);
        }
        fs->remove_tree(fs->ctx, staging);
        return NXINSTALL_ERR_IO;
    }

    /* 6. The old copy is no longer needed */
    if (replacing && fs->remove_tree(fs->ctx, previous) != 0) {
        report(&c, 0, "warning: could not remove ", previous, NULL, NULL);
    }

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
    }
    return "unknown error";
}
