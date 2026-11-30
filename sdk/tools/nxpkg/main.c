/*
 * NeolyxOS SDK - nxpkg: check, build and inspect application packages
 *
 * Host tool (runs on the development machine). The format logic lives in
 * sdk/nxpkg/ and is shared with NeolyxOS; this file only adds file access.
 *
 *   nxpkg check  Name.app                 check a bundle folder
 *   nxpkg pack   Name.app -o file.nxpkg   check, then build a package
 *   nxpkg verify file.nxpkg               check a package completely
 *   nxpkg info   file.nxpkg               print the manifest fields
 *   nxpkg list   file.nxpkg               print the files it carries
 *   nxpkg unpack file.nxpkg -d DIR        verify, then write DIR/Name.app/
 *
 * What goes into a package: manifest.npa, the program named by "binary",
 * the icon named by "icon", everything under resources/ and lib/, and
 * LICENSE and README.md when present. Sources, build output and tests stay
 * out. Hidden files are skipped; symbolic links are refused.
 *
 * Exit status: 0 success, 1 the bundle or package is not valid, 2 usage or
 * I/O error.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <dirent.h>
#include <sys/stat.h>

#include "nxpkg.h"
#include "nxmanifest.h"

#define EXIT_INVALID 1
#define EXIT_USAGE   2
#define MAX_FILE_BYTES (256u * 1024u * 1024u)   /* one file; the format allows 4 GB in total */

typedef struct {
    char *path;         /* path inside the bundle */
    uint8_t *data;
    uint32_t size;
    uint16_t mode;
} file_t;

typedef struct {
    file_t *items;
    size_t count;
    size_t cap;
} file_list_t;

/* ============ Small helpers ============ */

static void usage(FILE *to) {
    fputs(
        "Usage:\n"
        "  nxpkg check  Name.app                 check a bundle folder\n"
        "  nxpkg pack   Name.app -o file.nxpkg   check, then build a package\n"
        "  nxpkg verify file.nxpkg               check a package completely\n"
        "  nxpkg info   file.nxpkg               print the manifest fields\n"
        "  nxpkg list   file.nxpkg               print the files it carries\n"
        "  nxpkg unpack file.nxpkg -d DIR        verify, then write DIR/Name.app/\n",
        to);
}

/* Read a whole regular file. Returns 0 on success; the caller frees *out. */
static int read_file(const char *path, uint8_t **out, size_t *out_len) {
    struct stat st;
    if (lstat(path, &st) != 0) {
        fprintf(stderr, "nxpkg: cannot read '%s': %s\n", path, strerror(errno));
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        fprintf(stderr, "nxpkg: '%s' is not a regular file\n", path);
        return -1;
    }
    if ((uint64_t)st.st_size > MAX_FILE_BYTES) {
        fprintf(stderr, "nxpkg: '%s' is larger than %u MB\n", path, MAX_FILE_BYTES / (1024u * 1024u));
        return -1;
    }
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "nxpkg: cannot open '%s': %s\n", path, strerror(errno));
        return -1;
    }
    size_t len = (size_t)st.st_size;
    uint8_t *buf = malloc(len ? len : 1);
    if (!buf) {
        fprintf(stderr, "nxpkg: out of memory reading '%s'\n", path);
        fclose(fp);
        return -1;
    }
    size_t got = fread(buf, 1, len, fp);
    int bad = ferror(fp) || got != len;
    fclose(fp);
    if (bad) {
        fprintf(stderr, "nxpkg: short read on '%s'\n", path);
        free(buf);
        return -1;
    }
    *out = buf;
    *out_len = len;
    return 0;
}

static int write_file(const char *path, const uint8_t *data, size_t len, int executable) {
    FILE *fp = fopen(path, "wbx");      /* never overwrite */
    if (!fp) {
        fprintf(stderr, "nxpkg: cannot create '%s': %s\n", path, strerror(errno));
        return -1;
    }
    size_t put = len ? fwrite(data, 1, len, fp) : 0;
    int bad = (put != len);
    if (fclose(fp) != 0) bad = 1;
    if (bad) {
        fprintf(stderr, "nxpkg: write failed on '%s'\n", path);
        return -1;
    }
    if (chmod(path, executable ? 0755 : 0644) != 0) {
        fprintf(stderr, "nxpkg: cannot set the mode of '%s': %s\n", path, strerror(errno));
        return -1;
    }
    return 0;
}

static char *join(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    char *out = malloc(la + lb + 2);
    if (!out) return NULL;
    memcpy(out, a, la);
    out[la] = '/';
    memcpy(out + la + 1, b, lb + 1);
    return out;
}

static void list_free(file_list_t *list) {
    for (size_t i = 0; i < list->count; i++) {
        free(list->items[i].path);
        free(list->items[i].data);
    }
    free(list->items);
    list->items = NULL;
    list->count = list->cap = 0;
}

/* Add bundle file @rel (read from @root/@rel). Returns 0 on success. */
static int list_add(file_list_t *list, const char *root, const char *rel, uint16_t mode) {
    for (size_t i = 0; i < list->count; i++) {
        if (strcmp(list->items[i].path, rel) == 0) {
            if (mode == NXPKG_MODE_EXEC) list->items[i].mode = mode;
            return 0;                       /* already listed */
        }
    }
    if (!nxpkg_path_is_safe(rel)) {
        fprintf(stderr, "nxpkg: '%s' cannot be stored in a package (unsafe or too long path)\n", rel);
        return -1;
    }
    if (list->count >= NXPKG_MAX_FILES) {
        fprintf(stderr, "nxpkg: more than %d files in the bundle\n", NXPKG_MAX_FILES);
        return -1;
    }
    if (list->count == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 32;
        file_t *grown = realloc(list->items, cap * sizeof(file_t));
        if (!grown) {
            fprintf(stderr, "nxpkg: out of memory\n");
            return -1;
        }
        list->items = grown;
        list->cap = cap;
    }
    char *full = join(root, rel);
    char *copy = strdup(rel);
    uint8_t *data = NULL;
    size_t len = 0;
    if (!full || !copy || read_file(full, &data, &len) != 0) {
        free(full);
        free(copy);
        return -1;
    }
    free(full);
    list->items[list->count].path = copy;
    list->items[list->count].data = data;
    list->items[list->count].size = (uint32_t)len;
    list->items[list->count].mode = mode;
    list->count++;
    return 0;
}

/* Add every regular file under @root/@rel_dir. A missing folder is fine. */
static int list_add_tree(file_list_t *list, const char *root, const char *rel_dir, int depth) {
    if (depth > 16) {
        fprintf(stderr, "nxpkg: '%s' is nested too deeply\n", rel_dir);
        return -1;
    }
    char *full = join(root, rel_dir);
    if (!full) return -1;
    DIR *dir = opendir(full);
    if (!dir) {
        int missing = (errno == ENOENT);
        if (!missing) fprintf(stderr, "nxpkg: cannot open '%s': %s\n", full, strerror(errno));
        free(full);
        return missing ? 0 : -1;
    }
    int rc = 0;
    struct dirent *de;
    while (rc == 0 && (de = readdir(dir)) != NULL) {
        if (de->d_name[0] == '.') continue;             /* ".", ".." and hidden files */
        char *rel = join(rel_dir, de->d_name);
        char *path = rel ? join(root, rel) : NULL;
        struct stat st;
        if (!rel || !path) {
            fprintf(stderr, "nxpkg: out of memory\n");
            rc = -1;
        } else if (lstat(path, &st) != 0) {
            fprintf(stderr, "nxpkg: cannot read '%s': %s\n", path, strerror(errno));
            rc = -1;
        } else if (S_ISLNK(st.st_mode)) {
            fprintf(stderr, "nxpkg: '%s' is a symbolic link; packages carry real files only\n", path);
            rc = -1;
        } else if (S_ISDIR(st.st_mode)) {
            rc = list_add_tree(list, root, rel, depth + 1);
        } else if (S_ISREG(st.st_mode)) {
            rc = list_add(list, root, rel, NXPKG_MODE_FILE);
        }
        free(rel);
        free(path);
    }
    closedir(dir);
    free(full);
    return rc;
}

static int by_path(const void *a, const void *b) {
    return strcmp(((const file_t *)a)->path, ((const file_t *)b)->path);
}

static int is_regular(const char *root, const char *rel) {
    char *full = join(root, rel);
    if (!full) return 0;
    struct stat st;
    int ok = (lstat(full, &st) == 0 && S_ISREG(st.st_mode));
    free(full);
    return ok;
}

/* ============ Bundle (folder) ============ */

/*
 * Check the bundle folder @app and, with @list, collect its package files
 * (sorted). The manifest text is returned in *manifest_out (caller frees).
 * Returns 0 valid, EXIT_INVALID or EXIT_USAGE.
 */
static int load_bundle(const char *app, nxmanifest_t *m, uint8_t **manifest_out,
                       size_t *manifest_len, file_list_t *list) {
    struct stat st;
    if (stat(app, &st) != 0 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "nxpkg: '%s' is not a folder\n", app);
        return EXIT_USAGE;
    }
    char *mpath = join(app, NXPKG_MANIFEST_NAME);
    if (!mpath) return EXIT_USAGE;
    uint8_t *text = NULL;
    size_t len = 0;
    int rc = read_file(mpath, &text, &len);
    free(mpath);
    if (rc != 0) return EXIT_INVALID;

    char error[NXMANIFEST_ERROR_MAX];
    if (nxmanifest_parse((const char *)text, len, m, error) != NXMANIFEST_OK) {
        fprintf(stderr, "nxpkg: %s/%s: %s\n", app, NXPKG_MANIFEST_NAME, error);
        free(text);
        return EXIT_INVALID;
    }
    if (!is_regular(app, m->binary)) {
        fprintf(stderr, "nxpkg: %s: the program '%s' named by \"binary\" does not exist (build the app first)\n",
                app, m->binary);
        free(text);
        return EXIT_INVALID;
    }
    if (m->icon[0] != '\0' && !is_regular(app, m->icon)) {
        fprintf(stderr, "nxpkg: %s: the icon '%s' named by \"icon\" does not exist\n", app, m->icon);
        free(text);
        return EXIT_INVALID;
    }

    if (list) {
        int bad = list_add(list, app, NXPKG_MANIFEST_NAME, NXPKG_MODE_FILE) ||
                  list_add(list, app, m->binary, NXPKG_MODE_EXEC) ||
                  (m->icon[0] != '\0' && list_add(list, app, m->icon, NXPKG_MODE_FILE)) ||
                  list_add_tree(list, app, "resources", 0) ||
                  list_add_tree(list, app, "lib", 0) ||
                  (is_regular(app, "LICENSE") && list_add(list, app, "LICENSE", NXPKG_MODE_FILE)) ||
                  (is_regular(app, "README.md") && list_add(list, app, "README.md", NXPKG_MODE_FILE));
        if (bad) {
            free(text);
            return EXIT_INVALID;
        }
        qsort(list->items, list->count, sizeof(file_t), by_path);
    }
    *manifest_out = text;
    *manifest_len = len;
    return 0;
}

static int cmd_check(const char *app) {
    nxmanifest_t m;
    uint8_t *text = NULL;
    size_t len = 0;
    int rc = load_bundle(app, &m, &text, &len, NULL);
    if (rc != 0) return rc;
    printf("%s: ok (%s %s, %s, %u permission%s)\n", app, m.name, m.version, m.bundle_id,
           m.permission_count, m.permission_count == 1 ? "" : "s");
    free(text);
    return 0;
}

static int cmd_pack(const char *app, const char *out_path) {
    nxmanifest_t m;
    uint8_t *text = NULL;
    size_t text_len = 0;
    file_list_t list = { NULL, 0, 0 };
    int rc = load_bundle(app, &m, &text, &text_len, &list);
    if (rc != 0) {
        list_free(&list);
        return rc;
    }

    nxpkg_input_t *inputs = calloc(list.count ? list.count : 1, sizeof(nxpkg_input_t));
    size_t total = 0;
    uint8_t *out = NULL;
    rc = EXIT_USAGE;
    if (!inputs) {
        fprintf(stderr, "nxpkg: out of memory\n");
        goto done;
    }
    for (size_t i = 0; i < list.count; i++) {
        inputs[i].path = list.items[i].path;
        inputs[i].data = list.items[i].data;
        inputs[i].size = list.items[i].size;
        inputs[i].mode = list.items[i].mode;
    }
    total = nxpkg_write_size((uint32_t)text_len, inputs, (uint32_t)list.count);
    if (total == 0) {
        fprintf(stderr, "nxpkg: %s is too large for one package\n", app);
        rc = EXIT_INVALID;
        goto done;
    }
    out = malloc(total);
    if (!out) {
        fprintf(stderr, "nxpkg: out of memory\n");
        goto done;
    }
    size_t written = 0;
    nxpkg_status_t st = nxpkg_write(text, (uint32_t)text_len, inputs, (uint32_t)list.count,
                                    out, total, &written);
    if (st != NXPKG_OK) {
        fprintf(stderr, "nxpkg: cannot build the package: %s\n", nxpkg_strerror(st));
        rc = EXIT_INVALID;
        goto done;
    }
    /* Read back what was just built before it leaves this process */
    nxpkg_t pkg;
    st = nxpkg_open(out, written, &pkg);
    if (st == NXPKG_OK) st = nxpkg_verify(&pkg);
    if (st != NXPKG_OK) {
        fprintf(stderr, "nxpkg: the built package failed its own check: %s\n", nxpkg_strerror(st));
        goto done;
    }
    FILE *fp = fopen(out_path, "wb");
    if (!fp) {
        fprintf(stderr, "nxpkg: cannot create '%s': %s\n", out_path, strerror(errno));
        goto done;
    }
    size_t put = fwrite(out, 1, written, fp);
    if (fclose(fp) != 0 || put != written) {
        fprintf(stderr, "nxpkg: write failed on '%s'\n", out_path);
        remove(out_path);
        goto done;
    }
    printf("%s: %s %s, %zu files, %zu bytes\n", out_path, m.name, m.version, list.count, written);
    rc = 0;

done:
    free(out);
    free(inputs);
    free(text);
    list_free(&list);
    return rc;
}

/* ============ Package (file) ============ */

/*
 * Read and fully check a package: structure, every file's checksum, the
 * manifest, and that the manifest's program and icon are inside it.
 * On success the caller frees *buf.
 */
static int load_package(const char *path, uint8_t **buf, nxpkg_t *pkg, nxmanifest_t *m) {
    size_t len = 0;
    if (read_file(path, buf, &len) != 0) return EXIT_USAGE;

    nxpkg_status_t st = nxpkg_open(*buf, len, pkg);
    if (st == NXPKG_OK) st = nxpkg_verify(pkg);
    if (st != NXPKG_OK) {
        fprintf(stderr, "nxpkg: %s: %s\n", path, nxpkg_strerror(st));
        goto invalid;
    }
    char error[NXMANIFEST_ERROR_MAX];
    if (nxmanifest_parse((const char *)pkg->manifest, pkg->manifest_size, m, error) != NXMANIFEST_OK) {
        fprintf(stderr, "nxpkg: %s: manifest: %s\n", path, error);
        goto invalid;
    }
    nxpkg_entry_t entry;
    if (nxpkg_find(pkg, NXPKG_MANIFEST_NAME, &entry) != NXPKG_OK ||
        entry.size != pkg->manifest_size ||
        memcmp(entry.data, pkg->manifest, entry.size) != 0) {
        fprintf(stderr, "nxpkg: %s: the %s file does not match the package manifest\n",
                path, NXPKG_MANIFEST_NAME);
        goto invalid;
    }
    if (nxpkg_find(pkg, m->binary, &entry) != NXPKG_OK || entry.mode != NXPKG_MODE_EXEC) {
        fprintf(stderr, "nxpkg: %s: the program '%s' is missing or not marked executable\n",
                path, m->binary);
        goto invalid;
    }
    if (m->icon[0] != '\0' && nxpkg_find(pkg, m->icon, &entry) != NXPKG_OK) {
        fprintf(stderr, "nxpkg: %s: the icon '%s' is missing\n", path, m->icon);
        goto invalid;
    }
    return 0;

invalid:
    free(*buf);
    *buf = NULL;
    return EXIT_INVALID;
}

static int cmd_verify(const char *path) {
    uint8_t *buf = NULL;
    nxpkg_t pkg;
    nxmanifest_t m;
    int rc = load_package(path, &buf, &pkg, &m);
    if (rc != 0) return rc;
    printf("%s: ok (%s %s, %u files, %u bytes)\n", path, m.name, m.version,
           pkg.file_count, pkg.total_size);
    free(buf);
    return 0;
}

static int cmd_info(const char *path) {
    uint8_t *buf = NULL;
    nxpkg_t pkg;
    nxmanifest_t m;
    int rc = load_package(path, &buf, &pkg, &m);
    if (rc != 0) return rc;
    printf("name:        %s\n", m.name);
    printf("version:     %s\n", m.version);
    printf("bundle_id:   %s\n", m.bundle_id);
    printf("category:    %s\n", m.category);
    printf("binary:      %s\n", m.binary);
    printf("icon:        %s\n", m.icon[0] ? m.icon : "(none)");
    printf("language:    %s\n", m.language[0] ? m.language : "(not stated)");
    printf("permissions:");
    if (m.permission_count == 0) printf(" (none)");
    for (uint32_t i = 0; i < m.permission_count; i++) printf(" %s", m.permissions[i]);
    printf("\nfiles:       %u\nsize:        %u bytes\n", pkg.file_count, pkg.total_size);
    printf("installs to: /Applications/%s.app\n", m.name);
    free(buf);
    return 0;
}

static int cmd_list(const char *path) {
    uint8_t *buf = NULL;
    nxpkg_t pkg;
    nxmanifest_t m;
    int rc = load_package(path, &buf, &pkg, &m);
    if (rc != 0) return rc;
    for (uint32_t i = 0; i < pkg.file_count; i++) {
        nxpkg_entry_t e;
        if (nxpkg_entry(&pkg, i, &e) != NXPKG_OK) {
            free(buf);
            return EXIT_INVALID;
        }
        printf("%c %10u  %08x  %s\n", e.mode == NXPKG_MODE_EXEC ? 'x' : '-', e.size, e.crc32, e.path);
    }
    free(buf);
    return 0;
}

/* Create every folder on the way to @file_path (which itself is a file) */
static int make_parents(char *file_path) {
    for (char *p = file_path + 1; *p != '\0'; p++) {
        if (*p != '/') continue;
        *p = '\0';
        int rc = mkdir(file_path, 0755);
        int err = errno;
        *p = '/';
        if (rc != 0 && err != EEXIST) {
            fprintf(stderr, "nxpkg: cannot create a folder for '%s': %s\n", file_path, strerror(err));
            return -1;
        }
    }
    return 0;
}

static int cmd_unpack(const char *path, const char *dest) {
    uint8_t *buf = NULL;
    nxpkg_t pkg;
    nxmanifest_t m;
    int rc = load_package(path, &buf, &pkg, &m);
    if (rc != 0) return rc;

    size_t need = strlen(dest) + strlen(m.name) + 8;
    char *app_dir = malloc(need);
    rc = EXIT_USAGE;
    if (!app_dir) {
        fprintf(stderr, "nxpkg: out of memory\n");
        goto done;
    }
    snprintf(app_dir, need, "%s/%s.app", dest, m.name);
    struct stat st;
    if (lstat(app_dir, &st) == 0) {
        fprintf(stderr, "nxpkg: '%s' already exists; nothing was written\n", app_dir);
        goto done;
    }
    for (uint32_t i = 0; i < pkg.file_count; i++) {
        nxpkg_entry_t e;
        if (nxpkg_entry(&pkg, i, &e) != NXPKG_OK) goto done;
        /* e.path was checked by nxpkg_open(): relative, no "..", no links
         * are created here, so every file lands under app_dir. */
        char *target = join(app_dir, e.path);
        if (!target) {
            fprintf(stderr, "nxpkg: out of memory\n");
            goto done;
        }
        int bad = make_parents(target) != 0 ||
                  write_file(target, e.data, e.size, e.mode == NXPKG_MODE_EXEC) != 0;
        free(target);
        if (bad) goto done;
    }
    printf("%s: %u files\n", app_dir, pkg.file_count);
    rc = 0;

done:
    free(app_dir);
    free(buf);
    return rc;
}

/* ============ Entry point ============ */

int main(int argc, char **argv) {
    if (argc == 2 && (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0)) {
        usage(stdout);
        return 0;
    }
    if (argc < 3) {
        usage(stderr);
        return EXIT_USAGE;
    }
    const char *cmd = argv[1];
    const char *target = argv[2];

    if (argc == 3) {
        if (strcmp(cmd, "check") == 0)  return cmd_check(target);
        if (strcmp(cmd, "verify") == 0) return cmd_verify(target);
        if (strcmp(cmd, "info") == 0)   return cmd_info(target);
        if (strcmp(cmd, "list") == 0)   return cmd_list(target);
    }
    if (argc == 5 && strcmp(cmd, "pack") == 0 && strcmp(argv[3], "-o") == 0) {
        return cmd_pack(target, argv[4]);
    }
    if (argc == 5 && strcmp(cmd, "unpack") == 0 && strcmp(argv[3], "-d") == 0) {
        return cmd_unpack(target, argv[4]);
    }
    usage(stderr);
    return EXIT_USAGE;
}
