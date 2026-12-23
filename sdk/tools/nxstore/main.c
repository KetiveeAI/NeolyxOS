/*
 * NeolyxOS SDK - nxstore: build, sign and check the store's files
 *
 * Host tool. The formats live in sdk/nxpkg/nxcatalogue.c and are shared
 * with NeolyxOS; the files are described in System/Library/Specs/nxstore.md.
 *
 *   nxstore keys  KEYS.txt  -k ROOT.key -o DIR/keys.nxk
 *   nxstore build STORE.txt -k CATALOGUE.key --roots DIR -o DIR
 *         writes DIR/p/<sha256>.nxpkg, DIR/icons-<sha256>.bin and last
 *         DIR/catalogue.nxc; DIR/keys.nxk must be there
 *   nxstore check DIR --roots DIR
 *         checks everything in DIR the way NeolyxOS does
 *
 * Options of keys and build:
 *   --serial N    default: one more than the file that is replaced, or 1
 *   --issued T    unix time, default now
 *   --days N      valid for N days, default 14 (catalogue) or 90 (keys)
 * Option of check:
 *   --now T       unix time, default now
 *
 * KEYS.txt has one line per key: ROLE STATE NAME FILE.pub [NOT_AFTER], with
 * ROLE catalogue|package and STATE active|retired|revoked.
 *
 * STORE.txt has one block per app, started by "app PACKAGE.nxpkg". The name,
 * version, bundle id, category, size, hash, signer and icon come from the
 * package. The other lines of a block are:
 *   developer TEXT      required
 *   summary TEXT        required, one line, at most 159 bytes
 *   description TEXT    several lines are joined with a space
 *   min-version X.Y.Z   versions below are withdrawn; default 0.0.0
 *   min-abi MAJOR.MINOR default 1.0
 *   withdrawn           no longer offered
 * Lines that start with '#' and empty lines are skipped. Paths are relative
 * to the text file.
 *
 * Exit status: 0 success, 1 something is not valid, 2 usage or I/O error.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "nxapp.h"
#include "nxcatalogue.h"
#include "nxmanifest.h"
#include "nxpkg.h"
#include "nxsign.h"
#include <nxcrypto/sha2.h>

#define EXIT_INVALID 1
#define EXIT_USAGE   2
#define PATH_CAP     4096
#define LINE_CAP     4096

static void die(int code, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fputs("nxstore: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(code);
}

static void *need(void *p) {
    if (!p) die(EXIT_USAGE, "out of memory");
    return p;
}

/* ============ Files ============ */

static uint8_t *read_all(const char *path, size_t max, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) die(EXIT_USAGE, "cannot open '%s': %s", path, strerror(errno));
    struct stat st;
    if (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode)) die(EXIT_USAGE, "'%s' is not a file", path);
    if ((uint64_t)st.st_size > max) die(EXIT_INVALID, "'%s' is larger than %zu bytes", path, max);
    uint8_t *buf = need(malloc((size_t)st.st_size + 1));
    *len = fread(buf, 1, (size_t)st.st_size + 1, f);
    if (ferror(f) || *len != (size_t)st.st_size) die(EXIT_USAGE, "cannot read '%s'", path);
    fclose(f);
    buf[*len] = '\0';
    return buf;
}

/* Write next to @path, flush, then rename: a web server never sees half a file */
static void write_all(const char *path, const uint8_t *data, size_t len) {
    char tmp[PATH_CAP + 8];
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) die(EXIT_USAGE, "cannot create '%s': %s", tmp, strerror(errno));
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, data + done, len - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += (size_t)n;
    }
    int bad = done != len || fsync(fd) != 0;
    if (close(fd) != 0) bad = 1;
    if (bad || rename(tmp, path) != 0) {
        unlink(tmp);
        die(EXIT_USAGE, "cannot write '%s'", path);
    }
}

static int exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static void path_join(char out[PATH_CAP], const char *dir, const char *name) {
    int n = name[0] == '/' ? snprintf(out, PATH_CAP, "%s", name) : snprintf(out, PATH_CAP, "%s/%s", dir, name);
    if (n < 0 || n >= PATH_CAP) die(EXIT_USAGE, "path too long: %s", name);
}

/* The folder of @file, for paths relative to it */
static void folder_of(char out[PATH_CAP], const char *file) {
    if (strlen(file) >= PATH_CAP) die(EXIT_USAGE, "path too long");
    strcpy(out, file);
    char *slash = strrchr(out, '/');
    if (slash) *(slash == out ? slash + 1 : slash) = '\0';
    else strcpy(out, ".");
}

static void hex(const uint8_t *p, size_t n, char *out) {
    for (size_t i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", p[i]);
}

/* ============ Keys ============ */

static void read_secret(const char *path, uint8_t seed[NXSIGN_KEY_LEN]) {
    struct stat st;
    if (stat(path, &st) != 0) die(EXIT_USAGE, "cannot open '%s': %s", path, strerror(errno));
    if (st.st_mode & 077) die(EXIT_USAGE, "'%s' can be read by other users; run chmod 600 on it", path);
    size_t len;
    uint8_t *text = read_all(path, NXSIGN_KEY_TEXT_MAX, &len);
    nxsign_status_t r = nxsign_parse_secret((const char *)text, len, seed);
    memset(text, 0, len);
    free(text);
    if (r != NXSIGN_OK) die(EXIT_INVALID, "'%s' is not a secret key", path);
}

static void read_public(const char *path, const char *name, nxsign_key_t *key) {
    size_t len;
    uint8_t *text = read_all(path, NXSIGN_KEY_TEXT_MAX, &len);
    uint8_t pub[NXSIGN_KEY_LEN];
    if (nxsign_parse_public((const char *)text, len, pub) != NXSIGN_OK || nxsign_key_init(key, pub, name) != NXSIGN_OK)
        die(EXIT_INVALID, "'%s' is not a public key", path);
    free(text);
}

static size_t load_roots(const char *dir, nxsign_key_t *roots) {
    DIR *d = opendir(dir);
    if (!d) die(EXIT_USAGE, "cannot open '%s': %s", dir, strerror(errno));
    size_t n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        size_t l = strlen(e->d_name);
        if (l < 5 || e->d_name[0] == '.' || strcmp(e->d_name + l - 4, ".pub") != 0) continue;
        if (n == NXSIGN_MAX_KEYS) die(EXIT_INVALID, "too many root keys in '%s'", dir);
        char path[PATH_CAP];
        path_join(path, dir, e->d_name);
        read_public(path, e->d_name, &roots[n++]);
    }
    closedir(d);
    if (n == 0) die(EXIT_INVALID, "no root key (*.pub) in '%s'", dir);
    return n;
}

/* ============ Options ============ */

typedef struct {
    const char *input, *key, *out, *roots;
    uint64_t serial, issued, days, now;
} opt_t;

static uint64_t number(const char *s, const char *what) {
    char *end;
    errno = 0;
    unsigned long long v = s[0] >= '0' && s[0] <= '9' ? strtoull(s, &end, 10) : 0;
    if (!(s[0] >= '0' && s[0] <= '9') || errno || *end) die(EXIT_USAGE, "%s must be a number: %s", what, s);
    return v;
}

static opt_t options(int argc, char **argv) {
    opt_t o = { 0 };
    o.now = (uint64_t)time(NULL);
    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-') {
            if (o.input) die(EXIT_USAGE, "unexpected argument: %s", a);
            o.input = a;
            continue;
        }
        if (i + 1 >= argc) die(EXIT_USAGE, "%s needs a value", a);
        const char *v = argv[++i];
        if (!strcmp(a, "-k")) o.key = v;
        else if (!strcmp(a, "-o")) o.out = v;
        else if (!strcmp(a, "--roots")) o.roots = v;
        else if (!strcmp(a, "--serial")) o.serial = number(v, a);
        else if (!strcmp(a, "--issued")) o.issued = number(v, a);
        else if (!strcmp(a, "--days")) o.days = number(v, a);
        else if (!strcmp(a, "--now")) o.now = number(v, a);
        else die(EXIT_USAGE, "unknown option: %s", a);
    }
    if (!o.input) die(EXIT_USAGE, "no input given; see the top of sdk/tools/nxstore/main.c");
    if (!o.issued) o.issued = o.now;
    return o;
}

/* One more than the serial of the file at @path (offset 16 in both formats) */
static uint64_t next_serial(const char *path, const char *magic, size_t max) {
    if (!exists(path)) return 1;
    size_t len;
    uint8_t *b = read_all(path, max, &len);
    if (len < 24 || memcmp(b, magic, 4) != 0) die(EXIT_INVALID, "'%s' exists and is not a store file; give --serial", path);
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = v << 8 | b[16 + i];
    free(b);
    return v + 1;
}

/* Next line that is not empty or a comment, without the line end. 0 = end */
static int next_line(FILE *f, const char *path, char line[LINE_CAP], int *number_of) {
    while (fgets(line, LINE_CAP, f)) {
        (*number_of)++;
        size_t n = strlen(line);
        if (n == LINE_CAP - 1 && line[n - 1] != '\n') die(EXIT_INVALID, "%s:%d: line too long", path, *number_of);
        while (n && strchr("\r\n \t", line[n - 1])) line[--n] = '\0';
        size_t lead = strspn(line, " \t");
        memmove(line, line + lead, n - lead + 1);
        if (line[0] && line[0] != '#') return 1;
    }
    return 0;
}

/* ============ nxstore keys ============ */

static int cmd_keys(const opt_t *o) {
    if (!o->key || !o->out) die(EXIT_USAGE, "keys needs -k ROOT.key and -o FILE");
    FILE *f = fopen(o->input, "r");
    if (!f) die(EXIT_USAGE, "cannot open '%s': %s", o->input, strerror(errno));
    char dir[PATH_CAP], line[LINE_CAP];
    folder_of(dir, o->input);
    nxkeys_t list;
    memset(&list, 0, sizeof(list));
    int at = 0;
    while (next_line(f, o->input, line, &at)) {
        char *w[6];
        int n = 0;
        for (char *t = strtok(line, " \t"); t; t = strtok(NULL, " \t")) {
            if (n == 5) die(EXIT_INVALID, "%s:%d: too many words", o->input, at);
            w[n++] = t;
        }
        if (n < 4) die(EXIT_INVALID, "%s:%d: ROLE STATE NAME FILE.pub [NOT_AFTER] expected", o->input, at);
        if (list.count == NXKEYS_MAX) die(EXIT_INVALID, "%s: more than %d keys", o->input, NXKEYS_MAX);
        nxkeys_entry_t *e = &list.keys[list.count++];
        if (!strcmp(w[0], "catalogue")) e->role = NXKEYS_ROLE_CATALOGUE;
        else if (!strcmp(w[0], "package")) e->role = NXKEYS_ROLE_PACKAGE;
        else die(EXIT_INVALID, "%s:%d: unknown role '%s'", o->input, at, w[0]);
        if (!strcmp(w[1], "active")) e->state = NXKEYS_ACTIVE;
        else if (!strcmp(w[1], "retired")) e->state = NXKEYS_RETIRED;
        else if (!strcmp(w[1], "revoked")) e->state = NXKEYS_REVOKED;
        else die(EXIT_INVALID, "%s:%d: unknown state '%s'", o->input, at, w[1]);
        char path[PATH_CAP];
        path_join(path, dir, w[3]);
        read_public(path, w[2], &e->key);
        if (n == 5) e->not_after = number(w[4], "NOT_AFTER");
    }
    fclose(f);
    list.serial = o->serial ? o->serial : next_serial(o->out, "NXKL", NXKEYS_FILE_MAX);
    list.issued = o->issued;
    list.expires = o->issued + (o->days ? o->days : 90) * 86400u;
    uint8_t seed[NXSIGN_KEY_LEN];
    read_secret(o->key, seed);
    static uint8_t out[NXKEYS_HEADER_SIZE + NXKEYS_MAX * NXKEYS_RECORD_SIZE + NXSIGN_BLOCK_SIZE];
    size_t len = 0;
    char err[NXCAT_ERROR_MAX];
    nxcat_status_t st = nxkeys_write(&list, seed, out, sizeof(out), &len, err);
    memset(seed, 0, sizeof(seed));
    if (st != NXCAT_OK) die(EXIT_INVALID, "%s", err);
    write_all(o->out, out, len);
    printf("%s: key list %" PRIu64 ", %u keys, valid until %" PRIu64 "\n", o->out, list.serial, list.count, list.expires);
    return 0;
}

/* ============ Opening what is in a store folder ============ */

static void open_keys(const char *dir, const nxsign_key_t *roots, size_t n, nxkeys_t *keys) {
    char path[PATH_CAP], err[NXCAT_ERROR_MAX];
    path_join(path, dir, "keys.nxk");
    size_t len;
    uint8_t *b = read_all(path, NXKEYS_FILE_MAX, &len);
    if (nxkeys_open(b, len, roots, n, keys, err) != NXCAT_OK) die(EXIT_INVALID, "%s: %s", path, err);
    free(b);
}

/* Check a package and find who signed it among the list's package keys */
static const nxkeys_entry_t *check_package(const char *path, const uint8_t *buf, size_t len, const nxkeys_t *keys,
                                           nxpkg_t *pkg, nxmanifest_t *m) {
    char why[NXAPP_ERROR_MAX];
    if (nxapp_check_package(buf, len, pkg, m, why) != NXAPP_OK) die(EXIT_INVALID, "%s: %s", path, why);
    nxsign_key_t k[NXKEYS_MAX];
    size_t n = 0, which = 0;
    for (uint32_t i = 0; i < keys->count; i++) {
        if (keys->keys[i].role == NXKEYS_ROLE_PACKAGE && keys->keys[i].state != NXKEYS_REVOKED) k[n++] = keys->keys[i].key;
    }
    nxsign_status_t st = nxsign_verify(pkg, k, n, &which);
    if (st != NXSIGN_OK) die(EXIT_INVALID, "%s: %s (keys.nxk)", path, nxsign_strerror(st));
    return nxkeys_find(keys, k[which].id);
}

/* ============ nxstore build ============ */

typedef struct {
    nxcat_app_t a;
    nxmanifest_t m;
    char *package;                      /* path */
    uint8_t *icon;                      /* a copy, a.icon_size bytes */
    char *developer, *summary, *description, *min_version;
} item_t;

static int by_id(const void *a, const void *b) {
    return strcmp(((const item_t *)a)->m.bundle_id, ((const item_t *)b)->m.bundle_id);
}

static void load_item(item_t *it, const nxkeys_t *keys) {
    size_t len;
    uint8_t *buf = read_all(it->package, NXCAT_PACKAGE_MAX, &len);
    nxpkg_t pkg;
    const nxkeys_entry_t *signer = check_package(it->package, buf, len, keys, &pkg, &it->m);
    memcpy(it->a.signer, signer->key.id, NXSIGN_ID_LEN);
    nxc_sha256(buf, len, it->a.package_sha256);
    it->a.package_size = (uint32_t)len;
    for (uint32_t i = 0; it->m.icon[0] && i < pkg.file_count; i++) {
        nxpkg_entry_t e;
        if (nxpkg_entry(&pkg, i, &e) != NXPKG_OK || strcmp(e.path, it->m.icon) != 0) continue;
        it->icon = need(malloc(e.size + 1));
        memcpy(it->icon, e.data, e.size);
        it->a.icon_size = e.size;
    }
    free(buf);
}

static void set_once(char **slot, const char *value, const char *path, int at) {
    if (*slot) die(EXIT_INVALID, "%s:%d: given twice", path, at);
    *slot = need(strdup(value));
}

static int cmd_build(const opt_t *o) {
    if (!o->key || !o->out || !o->roots) die(EXIT_USAGE, "build needs -k CATALOGUE.key, --roots DIR and -o DIR");
    nxsign_key_t roots[NXSIGN_MAX_KEYS];
    nxkeys_t keys;
    open_keys(o->out, roots, load_roots(o->roots, roots), &keys);

    FILE *f = fopen(o->input, "r");
    if (!f) die(EXIT_USAGE, "cannot open '%s': %s", o->input, strerror(errno));
    char dir[PATH_CAP], line[LINE_CAP], path[PATH_CAP];
    folder_of(dir, o->input);
    item_t *items = need(calloc(NXCAT_MAX_APPS, sizeof(*items)));
    uint32_t count = 0;
    int at = 0;
    while (next_line(f, o->input, line, &at)) {
        char *rest = line + strcspn(line, " \t");
        if (*rest) *rest++ = '\0';
        rest += strspn(rest, " \t");
        item_t *it = count ? &items[count - 1] : NULL;
        if (!strcmp(line, "app")) {
            if (count == NXCAT_MAX_APPS) die(EXIT_INVALID, "%s: more than %u apps", o->input, NXCAT_MAX_APPS);
            if (!*rest) die(EXIT_INVALID, "%s:%d: app needs a package file", o->input, at);
            it = &items[count++];
            it->a.min_abi = 1u << 16;
            path_join(path, dir, rest);
            it->package = need(strdup(path));
        } else if (!it) {
            die(EXIT_INVALID, "%s:%d: the first line must be \"app PACKAGE.nxpkg\"", o->input, at);
        } else if (!strcmp(line, "developer")) {
            set_once(&it->developer, rest, o->input, at);
        } else if (!strcmp(line, "summary")) {
            set_once(&it->summary, rest, o->input, at);
        } else if (!strcmp(line, "description")) {
            size_t have = it->description ? strlen(it->description) : 0;
            it->description = need(realloc(it->description, have + strlen(rest) + 2));
            sprintf(it->description + have, "%s%s", have ? " " : "", rest);
        } else if (!strcmp(line, "min-version")) {
            set_once(&it->min_version, rest, o->input, at);
        } else if (!strcmp(line, "min-abi")) {
            unsigned major, minor;
            char extra;
            if (sscanf(rest, "%5u.%5u%c", &major, &minor, &extra) != 2 || major > 0xFFFF || minor > 0xFFFF)
                die(EXIT_INVALID, "%s:%d: min-abi must be MAJOR.MINOR", o->input, at);
            it->a.min_abi = major << 16 | minor;
        } else if (!strcmp(line, "withdrawn") && !*rest) {
            it->a.flags |= NXCAT_FLAG_WITHDRAWN;
        } else {
            die(EXIT_INVALID, "%s:%d: unknown line '%s'", o->input, at, line);
        }
    }
    fclose(f);
    for (uint32_t i = 0; i < count; i++) {
        if (!items[i].developer || !items[i].summary)
            die(EXIT_INVALID, "%s: developer and summary are required", items[i].package);
        load_item(&items[i], &keys);
    }
    qsort(items, count, sizeof(*items), by_id);

    /* All icons in one file, in the order of the apps */
    nxcat_t head;
    memset(&head, 0, sizeof(head));
    nxcat_app_t *apps = need(calloc(count + 1, sizeof(*apps)));
    uint8_t *icons = need(malloc(NXCAT_ICONS_MAX));
    for (uint32_t i = 0; i < count; i++) {
        item_t *it = &items[i];
        it->a.bundle_id = it->m.bundle_id;
        it->a.name = it->m.name;
        it->a.version = it->m.version;
        it->a.category = it->m.category;
        it->a.developer = it->developer;
        it->a.summary = it->summary;
        it->a.min_version = it->min_version ? it->min_version : "0.0.0";
        it->a.description = it->description ? it->description : "";
        it->a.description_len = (uint32_t)strlen(it->a.description);
        it->a.icon_off = head.icons_size;
        if (it->a.icon_size > NXCAT_ICONS_MAX - head.icons_size) die(EXIT_INVALID, "the icons are larger than 8 MiB");
        if (it->icon) memcpy(icons + head.icons_size, it->icon, it->a.icon_size);
        head.icons_size += it->a.icon_size;
        apps[i] = it->a;
    }
    if (head.icons_size) nxc_sha256(icons, head.icons_size, head.icons_sha256);
    path_join(path, o->out, "catalogue.nxc");
    head.serial = o->serial ? o->serial : next_serial(path, "NXCT", NXCAT_FILE_MAX);
    head.issued = o->issued;
    head.expires = o->issued + (o->days ? o->days : 14) * 86400u;
    if (keys.serial > UINT32_MAX) die(EXIT_INVALID, "the key list's serial is too large");
    head.keys_serial = (uint32_t)keys.serial;

    size_t cap = nxcat_size(apps, count), len = 0;
    if (!cap) die(EXIT_INVALID, "the catalogue would be larger than 4 MiB");
    uint8_t *out = need(malloc(cap)), seed[NXSIGN_KEY_LEN];
    char err[NXCAT_ERROR_MAX];
    read_secret(o->key, seed);
    nxcat_status_t st = nxcat_write(&head, apps, count, seed, out, cap, &len, err);
    memset(seed, 0, sizeof(seed));
    if (st != NXCAT_OK) die(EXIT_INVALID, "%s", err);
    nxcat_t check;
    if (nxcat_open(out, len, &keys, head.issued, &check, err) != NXCAT_OK)
        die(EXIT_INVALID, "%s: NeolyxOS would refuse this catalogue: %s", o->key, err);

    /* What the catalogue names goes first, the catalogue last */
    char h[2 * NXCAT_HASH_LEN + 1], name[128];
    path_join(path, o->out, "p");
    if (mkdir(path, 0755) != 0 && errno != EEXIST) die(EXIT_USAGE, "cannot create '%s': %s", path, strerror(errno));
    for (uint32_t i = 0; i < count; i++) {
        size_t n;
        uint8_t *b = read_all(items[i].package, NXCAT_PACKAGE_MAX, &n), now[NXCAT_HASH_LEN];
        nxc_sha256(b, n, now);
        if (memcmp(now, apps[i].package_sha256, sizeof(now)) != 0) die(EXIT_INVALID, "%s changed meanwhile", items[i].package);
        hex(now, sizeof(now), h);
        snprintf(name, sizeof(name), "p/%s.nxpkg", h);
        path_join(path, o->out, name);
        if (!exists(path)) write_all(path, b, n);
        free(b);
    }
    if (head.icons_size) {
        hex(head.icons_sha256, NXCAT_HASH_LEN, h);
        snprintf(name, sizeof(name), "icons-%s.bin", h);
        path_join(path, o->out, name);
        write_all(path, icons, head.icons_size);
    }
    path_join(path, o->out, "catalogue.nxc");
    write_all(path, out, len);
    printf("%s: catalogue %" PRIu64 ", %u apps, needs key list %u, valid until %" PRIu64 "\n", path, head.serial, count,
           head.keys_serial, head.expires);
    return 0;
}

/* ============ nxstore check ============ */

static int cmd_check(const opt_t *o) {
    if (!o->roots) die(EXIT_USAGE, "check needs --roots DIR");
    nxsign_key_t roots[NXSIGN_MAX_KEYS];
    nxkeys_t keys;
    open_keys(o->input, roots, load_roots(o->roots, roots), &keys);
    char path[PATH_CAP], err[NXCAT_ERROR_MAX], h[2 * NXCAT_HASH_LEN + 1], name[128];
    path_join(path, o->input, "catalogue.nxc");
    size_t len;
    uint8_t *b = read_all(path, NXCAT_FILE_MAX, &len);
    nxcat_t cat;
    if (nxcat_open(b, len, &keys, o->now, &cat, err) != NXCAT_OK) die(EXIT_INVALID, "%s: %s", path, err);
    if (keys.expires < o->now) die(EXIT_INVALID, "the key list has expired");
    if (cat.expires < o->now) die(EXIT_INVALID, "the catalogue has expired");

    uint8_t hash[NXCAT_HASH_LEN];
    if (cat.icons_size) {
        hex(cat.icons_sha256, NXCAT_HASH_LEN, h);
        snprintf(name, sizeof(name), "icons-%s.bin", h);
        path_join(path, o->input, name);
        size_t n;
        uint8_t *icons = read_all(path, NXCAT_ICONS_MAX, &n);
        nxc_sha256(icons, n, hash);
        if (n != cat.icons_size || memcmp(hash, cat.icons_sha256, sizeof(hash)) != 0) die(EXIT_INVALID, "%s is damaged", path);
        free(icons);
    }
    for (uint32_t i = 0; i < cat.count; i++) {
        nxcat_app_t a;
        if (nxcat_app(&cat, i, &a) != 0) die(EXIT_INVALID, "cannot read app %u", i);
        hex(a.package_sha256, NXCAT_HASH_LEN, h);
        snprintf(name, sizeof(name), "p/%s.nxpkg", h);
        path_join(path, o->input, name);
        size_t n;
        uint8_t *p = read_all(path, NXCAT_PACKAGE_MAX, &n);
        nxc_sha256(p, n, hash);
        if (n != a.package_size || memcmp(hash, a.package_sha256, sizeof(hash)) != 0) die(EXIT_INVALID, "%s is damaged", path);
        nxpkg_t pkg;
        nxmanifest_t m;
        const nxkeys_entry_t *s = check_package(path, p, n, &keys, &pkg, &m);
        if (memcmp(s->key.id, a.signer, NXSIGN_ID_LEN) != 0 || strcmp(m.bundle_id, a.bundle_id) != 0 ||
            strcmp(m.version, a.version) != 0 || strcmp(m.name, a.name) != 0 || strcmp(m.category, a.category) != 0)
            die(EXIT_INVALID, "%s is not the app the catalogue describes", path);
        printf("%s %s, %u bytes, signed by %s%s\n", a.bundle_id, a.version, a.package_size, s->key.name,
               a.flags & NXCAT_FLAG_WITHDRAWN ? ", withdrawn" : "");
        free(p);
    }
    printf("%s: ok, key list %" PRIu64 " (%" PRIu64 " days left), catalogue %" PRIu64 " (%" PRIu64 " days left), %u apps\n",
           o->input, keys.serial, (keys.expires - o->now) / 86400, cat.serial, (cat.expires - o->now) / 86400, cat.count);
    free(b);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fputs("usage: nxstore keys KEYS.txt -k ROOT.key -o DIR/keys.nxk [--serial N] [--issued T] [--days N]\n"
              "       nxstore build STORE.txt -k CATALOGUE.key --roots DIR -o DIR [--serial N] [--issued T] [--days N]\n"
              "       nxstore check DIR --roots DIR [--now T]\n", stderr);
        return EXIT_USAGE;
    }
    opt_t o = options(argc, argv);
    if (!strcmp(argv[1], "keys")) return cmd_keys(&o);
    if (!strcmp(argv[1], "build")) return cmd_build(&o);
    if (!strcmp(argv[1], "check")) return cmd_check(&o);
    die(EXIT_USAGE, "unknown command: %s", argv[1]);
}
