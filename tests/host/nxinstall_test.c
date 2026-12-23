/*
 * Host unit test for the application package checks (sdk/nxpkg/nxapp.c)
 * and the install engine (sdk/nxpkg/nxinstall.c).
 *
 * The engine runs against a real temporary folder through POSIX file
 * callbacks, with fault injection (a write or a rename that fails), so the
 * atomicity rules are tested on real files:
 *   - a valid package installs under <root>/<name>.app, byte for byte;
 *   - a damaged, tampered or host-built package is refused and nothing is
 *     written;
 *   - an unsigned package, one signed by an untrusted key, one with a
 *     changed signature block and one whose signature was stripped are
 *     refused;
 *   - an app with another bundle_id under the same name is refused and the
 *     installed one is untouched;
 *   - an update replaces the old copy; a failure half way leaves the old
 *     copy exactly as it was and no staging folder behind;
 *   - an older version is refused, also beside a newer one that is
 *     installed under another name, and nothing is written;
 *   - every file system call of an install fails in turn, once and for
 *     good, and stops in turn as a crash would: the app is always whole;
 *   - leftovers of an interrupted install are cleaned up, by the next
 *     install and by nxinstall_recover;
 *   - every outcome is logged.
 * Power cuts on the real FAT driver: tests/host/install_powercut_test.c.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <ftw.h>
#include <dirent.h>
#include <sys/stat.h>

#include "nxpkg.h"
#include "nxmanifest.h"
#include "nxapp.h"
#include "nxinstall.h"
#include "nxsign.h"
#include <nxcrypto/curve25519.h>

static int checks = 0;
static int failures = 0;

#define CHECK(cond, what) do { \
    checks++; \
    if (!(cond)) { failures++; printf("[NXINSTALL] FAIL %s (line %d)\n", what, __LINE__); } \
} while (0)

/* ============ A minimal NeolyxOS program (static ELF64 x86-64) ============ */

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }

#define PROG_SIZE 200
static uint8_t prog[PROG_SIZE];

/* ET_EXEC, x86-64, one PT_LOAD over the whole file (+ optional extra phdr) */
static void make_prog(uint8_t *p, uint16_t type, uint16_t machine, uint32_t extra_ptype) {
    memset(p, 0, PROG_SIZE);
    p[0] = 0x7F; p[1] = 'E'; p[2] = 'L'; p[3] = 'F';
    p[4] = 2; p[5] = 1; p[6] = 1;
    put16(p + 16, type);
    put16(p + 18, machine);
    put32(p + 20, 1);
    put64(p + 24, 0x400000);          /* entry */
    put64(p + 32, 64);                /* phoff */
    put16(p + 52, 64);                /* ehsize */
    put16(p + 54, 56);                /* phentsize */
    put16(p + 56, extra_ptype ? 2 : 1);
    uint8_t *ph = p + 64;
    put32(ph, 1);                     /* PT_LOAD */
    put32(ph + 4, 5);
    put64(ph + 8, 0);
    put64(ph + 16, 0x400000);
    put64(ph + 32, PROG_SIZE);
    put64(ph + 40, PROG_SIZE);
    if (extra_ptype) {
        ph += 56;
        put32(ph, extra_ptype);
        put64(ph + 8, 0);
        put64(ph + 32, 8);
        put64(ph + 40, 8);
    }
}

/* ============ Packages ============ */

static char manifest_text[1024];

static void make_manifest(const char *name, const char *version, const char *bundle_id) {
    snprintf(manifest_text, sizeof(manifest_text),
             "{\n  \"name\": \"%s\",\n  \"version\": \"%s\",\n  \"bundle_id\": \"%s\",\n"
             "  \"category\": \"Utilities\",\n  \"binary\": \"bin/hello\",\n"
             "  \"icon\": \"resources/hello.nxi\",\n  \"permissions\": []\n}\n",
             name, version, bundle_id);
}

static uint8_t pkg_buf[16384];
static size_t pkg_len;

/* Build a package from manifest_text and prog. @icon_mode lets a test mark
 * the icon executable; @manifest_entry overrides the manifest.npa file. */
static int build_pkg(uint16_t prog_mode, uint16_t icon_mode, const char *manifest_entry) {
    static const uint8_t icon[] = { 'N', 'X', 'I', 'B', 1, 2, 3 };
    static const uint8_t readme[] = "Hello app\n";
    const char *mf = manifest_entry ? manifest_entry : manifest_text;
    const nxpkg_input_t files[] = {
        { "README.md", readme, sizeof(readme) - 1, NXPKG_MODE_FILE },
        { "bin/hello", prog, PROG_SIZE, prog_mode },
        { "manifest.npa", (const uint8_t *)mf, (uint32_t)strlen(mf), NXPKG_MODE_FILE },
        { "resources/data/deep/x.dat", readme, 4, NXPKG_MODE_FILE },
        { "resources/hello.nxi", icon, sizeof(icon), icon_mode },
    };
    return nxpkg_write((const uint8_t *)manifest_text, (uint32_t)strlen(manifest_text),
                       files, 5, pkg_buf, sizeof(pkg_buf), &pkg_len) == NXPKG_OK ? 0 : -1;
}

/* Test keys (fixed seeds: this is a test, not a key anyone trusts) */
static const uint8_t SEED_TRUSTED[32] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
                                          17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32 };
static const uint8_t SEED_OTHER[32] = { 99, 98, 97, 96, 95, 94, 93, 92, 91, 90, 89, 88, 87, 86, 85, 84,
                                        83, 82, 81, 80, 79, 78, 77, 76, 75, 74, 73, 72, 71, 70, 69, 68 };
static nxsign_key_t trusted[2];

/* Sign pkg_buf in place with @seed */
static int sign_pkg(const uint8_t *seed) {
    static uint8_t tmp[sizeof(pkg_buf)];
    size_t out_len = 0;
    if (nxsign_sign(pkg_buf, pkg_len, seed, tmp, sizeof(tmp), &out_len) != NXSIGN_OK) return -1;
    memcpy(pkg_buf, tmp, out_len);
    pkg_len = out_len;
    return 0;
}

static int build_signed(uint16_t prog_mode, uint16_t icon_mode, const char *manifest_entry) {
    if (build_pkg(prog_mode, icon_mode, manifest_entry) != 0) return -1;
    return sign_pkg(SEED_TRUSTED);
}

/* ============ POSIX file callbacks with fault injection ============ */

typedef struct {
    int fail_write_at;      /* fail the Nth write_file (1-based), 0 = never */
    int fail_rename_at;     /* fail the Nth rename, 0 = never */
    int fail_flush_at;      /* fail the Nth flush, 0 = never */
    int fail_op_at;         /* fail the Nth changing call of any kind, 0 = never */
    int fail_ops;           /* how many calls from there on fail */
    int ops;
    int writes;
    int renames;
    int flushes;
    int logs;
    char last_log[NXINSTALL_LOG_MAX];
} fsctx_t;

/* Count a call that changes the disk; 1 when it must fail */
static int op_fails(void *ctx) {
    fsctx_t *f = ctx;
    if (!f) return 0;
    f->ops++;
    return f->fail_op_at && f->ops >= f->fail_op_at && f->ops - f->fail_op_at < f->fail_ops;
}

static int cb_kind(void *ctx, const char *path) {
    (void)ctx;
    struct stat st;
    if (lstat(path, &st) != 0) return errno == ENOENT ? NXINSTALL_KIND_NONE : -1;
    if (S_ISDIR(st.st_mode)) return NXINSTALL_KIND_DIR;
    return NXINSTALL_KIND_FILE;
}

static int cb_mkdir(void *ctx, const char *path) {
    if (op_fails(ctx)) return -1;
    return mkdir(path, 0755) == 0 ? 0 : -1;
}

static int cb_write(void *ctx, const char *path, const uint8_t *data, uint32_t size, int exec) {
    fsctx_t *f = ctx;
    f->writes++;
    if (op_fails(ctx)) return -1;
    if (f->fail_write_at && f->writes == f->fail_write_at) return -1;
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, exec ? 0755 : 0644);
    if (fd < 0) return -1;
    ssize_t put = size ? write(fd, data, size) : 0;
    int ok = put == (ssize_t)size;
    if (close(fd) != 0) ok = 0;
    return ok ? 0 : -1;
}

static long cb_read(void *ctx, const char *path, uint8_t *buf, uint32_t cap) {
    (void)ctx;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, cap);
    uint8_t extra;
    ssize_t more = (n == (ssize_t)cap) ? read(fd, &extra, 1) : 0;
    close(fd);
    if (n < 0 || more != 0) return -1;
    return (long)n;
}

static int cb_rename(void *ctx, const char *from, const char *to) {
    fsctx_t *f = ctx;
    f->renames++;
    if (op_fails(ctx)) return -1;
    if (f->fail_rename_at && f->renames == f->fail_rename_at) return -1;
    struct stat st;
    if (lstat(to, &st) == 0) return -1;      /* the NeolyxOS rule: target must not exist */
    return rename(from, to) == 0 ? 0 : -1;
}

static int rm_one(const char *p, const struct stat *sb, int flag, struct FTW *ftw) {
    (void)sb; (void)flag; (void)ftw;
    return remove(p);
}

static int cb_remove_tree(void *ctx, const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return errno == ENOENT ? 0 : -1;
    if (op_fails(ctx)) return -1;
    return nftw(path, rm_one, 16, FTW_DEPTH | FTW_PHYS) == 0 ? 0 : -1;
}

static int cb_flush(void *ctx, const char *path) {
    fsctx_t *f = ctx;
    f->flushes++;
    if (op_fails(ctx)) return -1;
    if (f->fail_flush_at && f->flushes == f->fail_flush_at) return -1;
    struct stat st;
    return lstat(path, &st) == 0 ? 0 : -1;     /* the path must exist */
}

static int cb_find(void *ctx, const char *dir, const char *prefix, uint32_t skip, char *name, uint32_t cap) {
    (void)ctx;
    DIR *d = opendir(dir);
    if (!d) return -1;
    int found = 0;
    struct dirent *e;
    while (!found && (e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, prefix, strlen(prefix)) != 0 || strlen(e->d_name) >= cap) continue;
        if (skip > 0) { skip--; continue; }
        strcpy(name, e->d_name);
        found = 1;
    }
    closedir(d);
    return found;
}

static int cb_find_fails(void *ctx, const char *dir, const char *prefix, uint32_t skip, char *name, uint32_t cap) {
    (void)ctx; (void)dir; (void)prefix; (void)skip; (void)name; (void)cap;
    return -1;
}

static void cb_log(void *ctx, const char *line) {
    fsctx_t *f = ctx;
    f->logs++;
    snprintf(f->last_log, sizeof(f->last_log), "%s", line);
}

static fsctx_t fsc;
static nxinstall_fs_t FS;
static uint8_t scratch[NXINSTALL_MANIFEST_READ_MAX];
static char root[512];

static void fs_reset(void) {
    memset(&fsc, 0, sizeof(fsc));
    FS = (nxinstall_fs_t){ &fsc, cb_kind, cb_mkdir, cb_write, cb_read, cb_rename, cb_remove_tree,
                          cb_flush, cb_find, cb_log };
}

static int path_kind(const char *rel) {
    char p[1024];
    snprintf(p, sizeof(p), "%s/%s", root, rel);
    return cb_kind(NULL, p);
}

static int file_equals(const char *rel, const uint8_t *data, size_t len) {
    char p[1024];
    static uint8_t buf[4096];
    snprintf(p, sizeof(p), "%s/%s", root, rel);
    long n = cb_read(NULL, p, buf, sizeof(buf));
    return n == (long)len && memcmp(buf, data, len) == 0;
}

static int folder_entries(void) {
    /* Count entries in root (to prove nothing was left behind) */
    char cmd[1100];
    snprintf(cmd, sizeof(cmd), "ls -A '%s' | wc -l", root);
    FILE *p = popen(cmd, "r");
    int n = -1;
    if (p) { if (fscanf(p, "%d", &n) != 1) n = -1; pclose(p); }
    return n;
}

static nxinstall_status_t install(nxinstall_result_t *r, char *err) {
    return nxinstall_package(pkg_buf, pkg_len, root, trusted, 2, &FS, scratch, r, err);
}

/* ============ Tests ============ */

static void test_program_check(void) {
    make_prog(prog, 2, 62, 0);
    CHECK(nxapp_program_check(prog, PROG_SIZE) == NXAPP_OK, "static x86-64 ET_EXEC accepted");
    CHECK(nxapp_program_check(NULL, 10) == NXAPP_ERR_ARG, "NULL program");
    CHECK(nxapp_program_check(prog, 63) == NXAPP_ERR_PROGRAM, "truncated header refused");
    CHECK(nxapp_program_check(prog, 100) == NXAPP_ERR_PROGRAM, "program headers past the end refused");

    uint8_t p[PROG_SIZE];
    make_prog(p, 3, 62, 0);
    CHECK(nxapp_program_check(p, PROG_SIZE) == NXAPP_ERR_PROGRAM, "ET_DYN (PIE) refused");
    make_prog(p, 2, 183, 0);
    CHECK(nxapp_program_check(p, PROG_SIZE) == NXAPP_ERR_PROGRAM, "aarch64 refused");
    make_prog(p, 2, 62, 3);
    CHECK(nxapp_program_check(p, PROG_SIZE) == NXAPP_ERR_PROGRAM, "PT_INTERP (host C library) refused");
    make_prog(p, 2, 62, 2);
    CHECK(nxapp_program_check(p, PROG_SIZE) == NXAPP_ERR_PROGRAM, "PT_DYNAMIC refused");
    make_prog(p, 2, 62, 0);
    p[4] = 1;
    CHECK(nxapp_program_check(p, PROG_SIZE) == NXAPP_ERR_PROGRAM, "32-bit class refused");
    make_prog(p, 2, 62, 0);
    put64(p + 64 + 32, PROG_SIZE + 1);
    put64(p + 64 + 40, PROG_SIZE + 1);
    CHECK(nxapp_program_check(p, PROG_SIZE) == NXAPP_ERR_PROGRAM, "segment past the end refused");
    make_prog(p, 2, 62, 0);
    put64(p + 64 + 8, UINT64_MAX - 4);
    CHECK(nxapp_program_check(p, PROG_SIZE) == NXAPP_ERR_PROGRAM, "segment offset overflow refused");
    make_prog(p, 2, 62, 0);
    put16(p + 56, 0);
    CHECK(nxapp_program_check(p, PROG_SIZE) == NXAPP_ERR_PROGRAM, "no program headers refused");
    make_prog(p, 2, 62, 0);
    put64(p + 32, UINT64_MAX - 10);
    CHECK(nxapp_program_check(p, PROG_SIZE) == NXAPP_ERR_PROGRAM, "phoff overflow refused");
}

static void test_check_package(void) {
    nxpkg_t pkg;
    nxmanifest_t m;
    char err[NXAPP_ERROR_MAX];

    make_prog(prog, 2, 62, 0);
    make_manifest("Hello", "1.0.0", "com.example.hello");
    CHECK(build_pkg(NXPKG_MODE_EXEC, NXPKG_MODE_FILE, NULL) == 0, "package builds");
    CHECK(nxapp_check_package(pkg_buf, pkg_len, &pkg, &m, err) == NXAPP_OK, "valid package passes");
    CHECK(strcmp(m.name, "Hello") == 0 && strcmp(m.binary, "bin/hello") == 0, "manifest fields read");

    /* Every single-byte change anywhere in the package must be refused */
    int all_refused = 1;
    for (size_t i = 0; i < pkg_len; i++) {
        pkg_buf[i] ^= 0x41;
        if (nxapp_check_package(pkg_buf, pkg_len, &pkg, &m, err) == NXAPP_OK) {
            all_refused = 0;
            printf("[NXINSTALL] byte %zu changed and still accepted\n", i);
        }
        pkg_buf[i] ^= 0x41;
    }
    CHECK(all_refused, "every tampered byte is refused");
    CHECK(nxapp_check_package(pkg_buf, pkg_len - 1, &pkg, &m, err) == NXAPP_ERR_PACKAGE, "truncated refused");

    CHECK(build_pkg(NXPKG_MODE_FILE, NXPKG_MODE_FILE, NULL) == 0, "package builds");
    CHECK(nxapp_check_package(pkg_buf, pkg_len, &pkg, &m, err) == NXAPP_ERR_PROGRAM, "non-executable program refused");
    CHECK(build_pkg(NXPKG_MODE_EXEC, NXPKG_MODE_EXEC, NULL) == 0, "package builds");
    CHECK(nxapp_check_package(pkg_buf, pkg_len, &pkg, &m, err) == NXAPP_ERR_ICON, "executable icon refused");

    make_manifest("Other", "1.0.0", "com.example.other");
    char good[1024];
    snprintf(good, sizeof(good), "%s", manifest_text);
    make_manifest("Hello", "1.0.0", "com.example.hello");
    CHECK(build_pkg(NXPKG_MODE_EXEC, NXPKG_MODE_FILE, good) == 0, "package builds");
    CHECK(nxapp_check_package(pkg_buf, pkg_len, &pkg, &m, err) == NXAPP_ERR_MANIFEST,
          "manifest section differing from manifest.npa refused");

    uint8_t host_prog[PROG_SIZE];
    make_prog(host_prog, 2, 62, 3);
    memcpy(prog, host_prog, PROG_SIZE);
    CHECK(build_pkg(NXPKG_MODE_EXEC, NXPKG_MODE_FILE, NULL) == 0, "package builds");
    CHECK(nxapp_check_package(pkg_buf, pkg_len, &pkg, &m, err) == NXAPP_ERR_PROGRAM, "host-built program refused");
    CHECK(strstr(err, "bin/hello") != NULL, "error names the program");
    make_prog(prog, 2, 62, 0);
}

static void test_install(void) {
    nxinstall_result_t r;
    char err[NXAPP_ERROR_MAX];

    make_prog(prog, 2, 62, 0);
    make_manifest("Hello World", "1.0.0", "com.example.hello");
    build_signed(NXPKG_MODE_EXEC, NXPKG_MODE_FILE, NULL);

    /* Fresh install (root is created) */
    fs_reset();
    CHECK(install(&r, err) == NXINSTALL_OK, "fresh install");
    CHECK(r.replaced == 0, "fresh install replaced nothing");
    CHECK(path_kind("Hello World.app") == NXINSTALL_KIND_DIR, "bundle folder created");
    CHECK(file_equals("Hello World.app/bin/hello", prog, PROG_SIZE), "program installed byte for byte");
    CHECK(file_equals("Hello World.app/manifest.npa", (const uint8_t *)manifest_text, strlen(manifest_text)),
          "manifest installed");
    CHECK(path_kind("Hello World.app/resources/data/deep/x.dat") == NXINSTALL_KIND_FILE, "nested folders created");
    CHECK(folder_entries() == 1, "no staging or previous folder left");
    CHECK(strstr(fsc.last_log, "installed") && strstr(fsc.last_log, "com.example.hello 1.0.0"), "install logged");
    CHECK(strstr(fsc.last_log, "signed by test-release") != NULL, "signer logged");
    CHECK(strcmp(r.signer, "test-release") == 0, "signer reported");
    {
        char p[1024];
        struct stat st;
        snprintf(p, sizeof(p), "%s/Hello World.app/bin/hello", root);
        CHECK(stat(p, &st) == 0 && (st.st_mode & 0100), "program written executable");
    }

    /* Update to 1.1.0 */
    make_manifest("Hello World", "1.1.0", "com.example.hello");
    build_signed(NXPKG_MODE_EXEC, NXPKG_MODE_FILE, NULL);
    fs_reset();
    CHECK(install(&r, err) == NXINSTALL_OK && r.replaced == 1, "update replaces");
    CHECK(file_equals("Hello World.app/manifest.npa", (const uint8_t *)manifest_text, strlen(manifest_text)),
          "updated manifest in place");
    CHECK(folder_entries() == 1, "previous copy removed after update");
    CHECK(strstr(fsc.last_log, "updated") != NULL, "update logged");

    /* Another app with the same name: refused, installed one untouched */
    char installed[1024];
    snprintf(installed, sizeof(installed), "%s", manifest_text);
    make_manifest("Hello World", "9.0.0", "com.evil.hello");
    build_signed(NXPKG_MODE_EXEC, NXPKG_MODE_FILE, NULL);
    fs_reset();
    CHECK(install(&r, err) == NXINSTALL_ERR_CONFLICT, "other bundle_id refused");
    CHECK(strstr(err, "com.example.hello") != NULL, "conflict names the installed app");
    CHECK(file_equals("Hello World.app/manifest.npa", (const uint8_t *)installed, strlen(installed)),
          "installed app untouched after conflict");
    CHECK(fsc.writes == 0, "nothing written on conflict");
    CHECK(strstr(fsc.last_log, "refused") != NULL, "conflict logged");

    /* Tampered package: refused, nothing written */
    make_manifest("Hello World", "1.2.0", "com.example.hello");
    build_signed(NXPKG_MODE_EXEC, NXPKG_MODE_FILE, NULL);
    pkg_buf[pkg_len - NXPKG_SIGNATURE_SIZE - 3] ^= 0xFF;
    fs_reset();
    CHECK(install(&r, err) == NXINSTALL_ERR_INVALID, "tampered package refused");
    CHECK(fsc.writes == 0 && fsc.renames == 0, "nothing written for a tampered package");
    CHECK(strstr(fsc.last_log, "refused") != NULL, "tamper refusal logged");
    pkg_buf[pkg_len - NXPKG_SIGNATURE_SIZE - 3] ^= 0xFF;

    /* A write fails half way: old copy intact, no staging left */
    fs_reset();
    fsc.fail_write_at = 3;
    CHECK(install(&r, err) == NXINSTALL_ERR_IO, "write failure reported");
    CHECK(file_equals("Hello World.app/manifest.npa", (const uint8_t *)installed, strlen(installed)),
          "old copy intact after write failure");
    CHECK(folder_entries() == 1, "staging removed after write failure");

    /* The final rename fails: previous copy restored */
    fs_reset();
    fsc.fail_rename_at = 2;
    CHECK(install(&r, err) == NXINSTALL_ERR_IO, "rename failure reported");
    CHECK(file_equals("Hello World.app/manifest.npa", (const uint8_t *)installed, strlen(installed)),
          "previous copy restored after rename failure");
    CHECK(folder_entries() == 1, "nothing left after rename failure");

    /* Leftovers of an interrupted install are cleaned up */
    {
        char p[1024];
        snprintf(p, sizeof(p), "%s/.staging-Hello World.app", root);
        mkdir(p, 0755);
        snprintf(p, sizeof(p), "%s/.staging-Hello World.app/junk", root);
        FILE *f = fopen(p, "w");
        if (f) fclose(f);
        snprintf(p, sizeof(p), "%s/.previous-Hello World.app", root);
        mkdir(p, 0755);
    }
    fs_reset();
    CHECK(install(&r, err) == NXINSTALL_OK, "install after an interrupted one");
    CHECK(folder_entries() == 1, "leftover staging and previous removed");

    /* A file in the way */
    {
        char p[1024];
        snprintf(p, sizeof(p), "%s/Blocker.app", root);
        FILE *f = fopen(p, "w");
        if (f) fclose(f);
    }
    make_manifest("Blocker", "1.0.0", "com.example.blocker");
    build_signed(NXPKG_MODE_EXEC, NXPKG_MODE_FILE, NULL);
    fs_reset();
    CHECK(install(&r, err) == NXINSTALL_ERR_CONFLICT, "file in the way refused");

    /* An existing folder without a manifest is not replaced */
    {
        char p[1024];
        snprintf(p, sizeof(p), "%s/Bare.app", root);
        mkdir(p, 0755);
    }
    make_manifest("Bare", "1.0.0", "com.example.bare");
    build_signed(NXPKG_MODE_EXEC, NXPKG_MODE_FILE, NULL);
    fs_reset();
    CHECK(install(&r, err) == NXINSTALL_ERR_CONFLICT, "folder without a manifest is not replaced");
}

static void put_text(const char *rel, const char *text) {
    char p[1024];
    snprintf(p, sizeof(p), "%s/%s", root, rel);
    FILE *f = fopen(p, "w");
    if (f) { fputs(text, f); fclose(f); }
}

static void make_folder(const char *rel) {
    char p[1024];
    snprintf(p, sizeof(p), "%s/%s", root, rel);
    mkdir(p, 0755);
}

static nxinstall_status_t recover(uint32_t *repaired, uint32_t *failed) {
    return nxinstall_recover(root, &FS, scratch, repaired, failed);
}

/* 0 = no such app, 1 = @a, 2 = @b (every file checked by size), -1 = other */
static int which_version(const char *a, const char *b) {
    if (path_kind("Steps.app") == NXINSTALL_KIND_NONE) return 0;
    if (!file_equals("Steps.app/bin/hello", prog, PROG_SIZE) ||
        path_kind("Steps.app/README.md") != NXINSTALL_KIND_FILE ||
        path_kind("Steps.app/resources/hello.nxi") != NXINSTALL_KIND_FILE ||
        path_kind("Steps.app/resources/data/deep/x.dat") != NXINSTALL_KIND_FILE) return -1;
    if (file_equals("Steps.app/manifest.npa", (const uint8_t *)a, strlen(a))) return 1;
    if (file_equals("Steps.app/manifest.npa", (const uint8_t *)b, strlen(b))) return 2;
    return -1;
}

/*
 * Every changing call of an install fails in turn: only that one (a bad
 * moment), or that one and all later ones (the disk is gone, which is also
 * what a crash at that call leaves). First install and update.
 */
static void test_every_step(void) {
    nxinstall_result_t r;
    char err[NXAPP_ERROR_MAX];
    char v1[1024], v2[1024], app[1024];
    static uint8_t pkg1[sizeof(pkg_buf)], pkg2[sizeof(pkg_buf)];
    snprintf(app, sizeof(app), "%s/Steps.app", root);
    make_prog(prog, 2, 62, 0);
    make_manifest("Steps", "1.0.0", "com.example.steps");
    snprintf(v1, sizeof(v1), "%s", manifest_text);
    build_signed(NXPKG_MODE_EXEC, NXPKG_MODE_FILE, NULL);
    memcpy(pkg1, pkg_buf, sizeof(pkg1));
    size_t len1 = pkg_len;
    make_manifest("Steps", "2.0.0", "com.example.steps");
    snprintf(v2, sizeof(v2), "%s", manifest_text);
    build_signed(NXPKG_MODE_EXEC, NXPKG_MODE_FILE, NULL);
    memcpy(pkg2, pkg_buf, sizeof(pkg2));
    size_t len2 = pkg_len;
    int others = folder_entries();         /* apps of the earlier tests */

    for (int updating = 0; updating < 2; updating++) {
        int before = updating ? 1 : 0;
        int steps = 1, failed_installs = 0;
        for (int n = 1; n <= steps; n++) {
            for (int forever = 0; forever < 2; forever++) {
                fs_reset();
                cb_remove_tree(NULL, app);
                if (updating) {
                    memcpy(pkg_buf, pkg1, sizeof(pkg1));
                    pkg_len = len1;
                    CHECK(install(&r, err) == NXINSTALL_OK, "old version installs");
                }
                memcpy(pkg_buf, pkg2, sizeof(pkg2));
                pkg_len = len2;
                if (n == 1 && !forever) {  /* count the calls of a whole install */
                    fs_reset();
                    CHECK(install(&r, err) == NXINSTALL_OK && r.changed == 1, "new version installs");
                    steps = fsc.ops;
                    CHECK(fsc.flushes == (updating ? 4 : 2), "every stage is flushed");
                    cb_remove_tree(NULL, app);
                    if (updating) {
                        memcpy(pkg_buf, pkg1, sizeof(pkg1));
                        pkg_len = len1;
                        install(&r, err);
                        memcpy(pkg_buf, pkg2, sizeof(pkg2));
                        pkg_len = len2;
                    }
                }
                fs_reset();
                fsc.fail_op_at = n;
                fsc.fail_ops = forever ? 1000000 : 1;
                nxinstall_status_t st = install(&r, err);
                int s = which_version(v1, v2);
                if (st == NXINSTALL_OK) {
                    CHECK(s == 2, "reported installed: the new version is there");
                } else {
                    failed_installs++;
                    CHECK(st == NXINSTALL_ERR_IO && err[0] != '\0', "failure reported with a reason");
                    if (!r.changed) CHECK(s == before, "reported unchanged: it is");
                    if (!forever) CHECK(!r.changed && s == before, "one failure is undone");
                }
                CHECK(s >= 0, "never a partial bundle under the app's name");
                /* The next start */
                fs_reset();
                uint32_t bad = 9;
                CHECK(recover(NULL, &bad) == NXINSTALL_OK && bad == 0, "recovery succeeds");
                s = which_version(v1, v2);
                CHECK(s == before || s == 2, "old version, new version or no app after recovery");
                CHECK(folder_entries() == others + (s ? 1 : 0), "nothing left after recovery");
            }
        }
        CHECK(failed_installs > steps, "the failures were seen");
    }

    /* A flush that fails says what happened */
    for (int n = 1; n <= 3; n++) {
        fs_reset();
        cb_remove_tree(NULL, app);
        memcpy(pkg_buf, pkg1, sizeof(pkg1));
        pkg_len = len1;
        install(&r, err);
        memcpy(pkg_buf, pkg2, sizeof(pkg2));
        pkg_len = len2;
        fs_reset();
        fsc.fail_flush_at = n;
        CHECK(install(&r, err) == NXINSTALL_ERR_IO, "a failed flush fails the install");
        CHECK(strstr(err, "the disk could not save") != NULL, "a failed flush is named");
        CHECK(!r.changed && which_version(v1, v2) == 1, "the old version is kept");
        CHECK(folder_entries() == others + 1, "nothing left after a failed flush");
    }
    cb_remove_tree(NULL, app);
}

static void test_recover(void) {
    uint32_t repaired = 9, failed = 9;
    char mf[1024];
    int others = folder_entries();
    fs_reset();
    CHECK(recover(&repaired, &failed) == NXINSTALL_OK && repaired == 0 && failed == 0, "nothing to recover");
    CHECK(fsc.ops == 0 && fsc.logs == 0, "nothing touched when there is nothing to do");

    /* Cut between the two renames: the old version comes back */
    make_manifest("Back", "1.0.0", "com.example.back");
    snprintf(mf, sizeof(mf), "%s", manifest_text);
    make_folder(".previous-Back.app");
    put_text(".previous-Back.app/manifest.npa", mf);
    make_folder(".staging-Back.app");
    put_text(".staging-Back.app/manifest.npa", "half");
    /* Cut in a first install, and in removing an old copy */
    make_folder(".staging-First.app");
    make_folder(".staging-First.app/bin");
    make_folder(".previous-Gone.app");
    make_folder(".previous-Gone.app/bin");
    /* Not the installer's: left alone */
    make_folder(".staging-");
    make_folder(".staging-x.app.d");
    fs_reset();
    CHECK(recover(&repaired, &failed) == NXINSTALL_OK && failed == 0, "recovery succeeds");
    CHECK(repaired == 3, "three apps repaired");
    CHECK(file_equals("Back.app/manifest.npa", (const uint8_t *)mf, strlen(mf)), "previous version put back");
    CHECK(path_kind("First.app") == NXINSTALL_KIND_NONE && path_kind("Gone.app") == NXINSTALL_KIND_NONE, "no partial app appears");
    CHECK(folder_entries() == others + 3, "only the foreign folders are left");
    CHECK(strstr(fsc.last_log, "cleaned up an interrupted install") != NULL, "recovery logged");

    /* A previous copy is never removed while the app itself is unreadable */
    make_folder(".previous-Back.app");
    put_text(".previous-Back.app/manifest.npa", mf);
    put_text("Back.app/manifest.npa", "damaged");
    fs_reset();
    CHECK(recover(&repaired, &failed) == NXINSTALL_ERR_IO && failed == 1, "damaged app reported");
    CHECK(file_equals(".previous-Back.app/manifest.npa", (const uint8_t *)mf, strlen(mf)), "its previous copy is kept");
    /* Nor when it cannot be read itself */
    {
        char p[1024];
        snprintf(p, sizeof(p), "%s/Back.app", root);
        cb_remove_tree(NULL, p);
    }
    put_text(".previous-Back.app/manifest.npa", "damaged");
    fs_reset();
    CHECK(recover(&repaired, &failed) == NXINSTALL_ERR_IO && failed == 1, "unreadable previous copy reported");
    CHECK(path_kind(".previous-Back.app") == NXINSTALL_KIND_DIR, "unreadable previous copy kept");

    /* An app that cannot be repaired does not stop the others */
    make_folder(".staging-A.app");
    make_folder(".staging-B.app");
    fs_reset();
    fsc.fail_op_at = 1;
    fsc.fail_ops = 1;
    CHECK(recover(&repaired, &failed) == NXINSTALL_ERR_IO && repaired == 1 && failed == 2, "the others are repaired");

    /* Arguments, and no install folder yet */
    fs_reset();
    CHECK(nxinstall_recover("relative", &FS, scratch, NULL, NULL) == NXINSTALL_ERR_ARG, "relative root refused");
    CHECK(nxinstall_recover(root, NULL, scratch, NULL, NULL) == NXINSTALL_ERR_ARG, "no callbacks refused");
    char none[1024];
    snprintf(none, sizeof(none), "%s-none", root);
    CHECK(strlen(none) < NXINSTALL_PATH_MAX / 2 && nxinstall_recover(none, &FS, scratch, NULL, &failed) == NXINSTALL_OK &&
          failed == 0, "no install folder: nothing to do");
}

static int order_of(const char *a, const char *b) {
    int order = 7;
    return nxmanifest_version_compare(a, b, &order) == 0 ? order : 99;
}

static void test_versions(void) {
    /* Numbers, not text; every pair both ways */
    static const char *const sorted[] = {
        "0.0.0", "0.0.1", "0.0.9", "0.0.10", "0.1.0", "0.9.9", "0.10.0", "1.0.0", "1.2.9", "1.2.10",
        "1.10.0", "2.0.0", "9.9.9", "10.0.0", "999999999.0.0", "999999999.999999999.999999999"
    };
    int n = (int)(sizeof(sorted) / sizeof(sorted[0])), right = 1;
    for (int i = 0; i < n; i++)
        for (int k = 0; k < n; k++) right &= order_of(sorted[i], sorted[k]) == (i > k) - (i < k);
    CHECK(right, "versions order as three numbers");
    CHECK(order_of("01.002.0", "1.2.0") == 0 && order_of("1.09.0", "1.10.0") == -1, "leading zeros do not count");
    static const char *const bad[] = { "", "1", "1.2", "1.2.", "1.2.3.4", "1.2.x", "-1.2.3", "1..3", " 1.2.3", "1.2.3 ",
                                       "1234567890.0.0" };
    int refused = 1;
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        refused &= order_of(bad[i], "1.0.0") == 99 && order_of("1.0.0", bad[i]) == 99;
    CHECK(refused, "what is not a version is not compared");
    CHECK(nxmanifest_version_compare(NULL, "1.0.0", &n) == -1 && nxmanifest_version_compare("1.0.0", "1.0.0", NULL) == -1,
          "NULL refused");
}

static void build_version(const char *name, const char *version, const char *id) {
    make_manifest(name, version, id);
    build_signed(NXPKG_MODE_EXEC, NXPKG_MODE_FILE, NULL);
}

/* An old signed package must not replace a newer app */
static void test_downgrade(void) {
    nxinstall_result_t r;
    char err[NXAPP_ERROR_MAX], v1_10[1024];
    make_prog(prog, 2, 62, 0);
    build_version("Rolls", "1.10.0", "com.example.rolls");
    snprintf(v1_10, sizeof(v1_10), "%s", manifest_text);
    fs_reset();
    CHECK(install(&r, err) == NXINSTALL_OK, "1.10.0 installs");
    int others = folder_entries();

    static const char *const older[] = { "1.9.0", "1.9.99", "0.99.99", "1.2.0" };
    for (size_t i = 0; i < sizeof(older) / sizeof(older[0]); i++) {
        build_version("Rolls", older[i], "com.example.rolls");
        fs_reset();
        CHECK(install(&r, err) == NXINSTALL_ERR_OLDER && r.changed == 0, "an older version is refused");
        CHECK(strstr(err, older[i]) && strstr(err, "1.10.0"), "the refusal names both versions");
        CHECK(strstr(fsc.last_log, "refused") != NULL, "the refusal is logged");
        CHECK(fsc.ops == 0, "nothing on the disk was changed");
    }
    CHECK(file_equals("Rolls.app/manifest.npa", (const uint8_t *)v1_10, strlen(v1_10)), "the newer version is untouched");

    /* The same old package under another name */
    build_version("Rolls Old", "1.9.0", "com.example.rolls");
    fs_reset();
    CHECK(install(&r, err) == NXINSTALL_ERR_OLDER && fsc.ops == 0, "refused beside the newer version too");
    CHECK(folder_entries() == others, "no second folder");

    /* Another app's version does not matter */
    build_version("Unrelated", "0.0.1", "com.example.unrelated");
    fs_reset();
    CHECK(install(&r, err) == NXINSTALL_OK, "another app may have a lower version");

    /* What the dialog asks first */
    nxpkg_t pkg;
    nxmanifest_t m, have;
    int replacing = 9;
    build_version("Rolls", "1.11.0", "com.example.rolls");
    fs_reset();
    nxapp_check_package(pkg_buf, pkg_len, &pkg, &m, err);
    CHECK(nxinstall_check_installed(root, &m, &FS, scratch, &have, &replacing, err) == NXINSTALL_OK && replacing == 1 &&
          strcmp(have.version, "1.10.0") == 0, "an update reports the installed version");
    CHECK(fsc.ops == 0, "the check changes nothing");
    snprintf(m.version, sizeof(m.version), "1.9.0");
    CHECK(nxinstall_check_installed(root, &m, &FS, scratch, &have, &replacing, err) == NXINSTALL_ERR_OLDER && replacing == 0,
          "the check refuses an older version");
    snprintf(m.name, sizeof(m.name), "Fresh");
    snprintf(m.bundle_id, sizeof(m.bundle_id), "com.example.fresh");
    CHECK(nxinstall_check_installed(root, &m, &FS, scratch, &have, &replacing, err) == NXINSTALL_OK && replacing == 0,
          "a new app replaces nothing");
    CHECK(nxinstall_check_installed(root, NULL, &FS, scratch, &have, &replacing, err) == NXINSTALL_ERR_ARG &&
          nxinstall_check_installed("x", &m, &FS, scratch, &have, &replacing, err) == NXINSTALL_ERR_ARG, "bad arguments refused");

    /* The same version again, then the update */
    build_version("Rolls", "1.10.0", "com.example.rolls");
    fs_reset();
    CHECK(install(&r, err) == NXINSTALL_OK && r.replaced == 1, "the same version may be installed again");
    build_version("Rolls", "1.11.0", "com.example.rolls");
    fs_reset();
    CHECK(install(&r, err) == NXINSTALL_OK && r.replaced == 1, "a newer version replaces it");

    /* The folder cannot be listed: refused, not waved through */
    build_version("Rolls Old", "1.9.0", "com.example.rolls");
    fs_reset();
    FS.find = cb_find_fails;
    CHECK(install(&r, err) == NXINSTALL_ERR_IO && fsc.ops == 0, "refused when the installed apps cannot be listed");
    fs_reset();
}

static nxinstall_status_t removal(const char *name, const char *id, int *changed, char *err) {
    fs_reset();
    return nxinstall_remove(root, name, id, &FS, scratch, changed, err);
}

static void test_remove(void) {
    nxinstall_result_t r;
    char err[NXAPP_ERROR_MAX];
    int changed = 9;
    make_prog(prog, 2, 62, 0);
    build_version("Goner", "1.0.0", "com.example.goner");
    fs_reset();
    CHECK(install(&r, err) == NXINSTALL_OK, "installs");
    uint32_t before = 0, bad = 0;
    (void)recover(NULL, &before);               /* test_recover leaves a damaged app here */
    int others = folder_entries() - 1;

    CHECK(removal("Goner", "com.example.other", &changed, err) == NXINSTALL_ERR_CONFLICT && !changed && fsc.ops == 0, "another bundle id is refused");
    CHECK(removal("Nobody", "com.example.goner", &changed, err) == NXINSTALL_ERR_MISSING && !changed, "not installed");
    CHECK(removal("../Library", "x", &changed, err) == NXINSTALL_ERR_NAME && removal("", "x", &changed, err) == NXINSTALL_ERR_NAME &&
          removal(".staging-Goner", "x", &changed, err) == NXINSTALL_ERR_NAME && removal(NULL, "x", &changed, err) == NXINSTALL_ERR_NAME, "bad names");
    CHECK(removal("Goner", NULL, &changed, err) == NXINSTALL_ERR_ARG && nxinstall_remove(root, "Goner", "x", &FS, scratch, NULL, err) == NXINSTALL_ERR_ARG &&
          nxinstall_remove("relative", "Goner", "x", &FS, scratch, &changed, err) == NXINSTALL_ERR_ARG &&
          nxinstall_remove(root, "Goner", "x", NULL, scratch, &changed, err) == NXINSTALL_ERR_ARG, "bad arguments");
    make_folder("NoManifest.app");
    CHECK(removal("NoManifest", "x", &changed, err) == NXINSTALL_ERR_CONFLICT && path_kind("NoManifest.app") == NXINSTALL_KIND_DIR, "not one of ours");

    CHECK(removal("Goner", "com.example.goner", &changed, err) == NXINSTALL_OK && changed == 1 && !err[0], "removed");
    CHECK(path_kind("Goner.app") == NXINSTALL_KIND_NONE && folder_entries() == others + 1, "nothing of it is left");
    CHECK(strstr(fsc.last_log, "removed") && strstr(fsc.last_log, "1.0.0"), "logged");

    /* A previous copy an update could not delete must not come back */
    fs_reset();
    CHECK(install(&r, err) == NXINSTALL_OK, "installs again");
    make_folder(".previous-Goner.app");
    put_text(".previous-Goner.app/manifest.npa", manifest_text);
    CHECK(removal("Goner", "com.example.goner", &changed, err) == NXINSTALL_OK, "removed with a spare copy");
    (void)recover(NULL, &bad);
    CHECK(bad == before && path_kind("Goner.app") == NXINSTALL_KIND_NONE &&
          path_kind(".previous-Goner.app") == NXINSTALL_KIND_NONE, "the next start does not bring it back");

    /* Not saved is not removed: the app goes back under its name */
    fs_reset();
    CHECK(install(&r, err) == NXINSTALL_OK, "installs again");
    fs_reset();
    fsc.fail_flush_at = 1;
    CHECK(nxinstall_remove(root, "Goner", "com.example.goner", &FS, scratch, &changed, err) == NXINSTALL_ERR_IO && !changed &&
          strstr(err, "could not save") && path_kind("Goner.app") == NXINSTALL_KIND_DIR, "an unsaved removal is undone and reported");

    /* Every step fails, once or for good */
    for (int n = 1; n < 30; n++) {
        for (int forever = 0; forever < 2; forever++) {
            fs_reset();
            CHECK(install(&r, err) == NXINSTALL_OK, "installs");
            fs_reset();
            fsc.fail_op_at = n;
            fsc.fail_ops = forever ? 1000 : 1;
            nxinstall_status_t s = nxinstall_remove(root, "Goner", "com.example.goner", &FS, scratch, &changed, err);
            int k = path_kind("Goner.app");
            CHECK(s == NXINSTALL_OK ? k == NXINSTALL_KIND_NONE && changed : err[0] && (changed || k == NXINSTALL_KIND_DIR), "a failing disk: says what is");
            fs_reset();
            (void)recover(NULL, &bad);
            CHECK(bad == before && path_kind(".removing-Goner.app") == NXINSTALL_KIND_NONE, "a failing disk: the next start tidies up");
            if (s == NXINSTALL_OK) CHECK(path_kind("Goner.app") == NXINSTALL_KIND_NONE, "a failing disk: stays removed");
        }
    }
    fs_reset();
    cb_remove_tree(NULL, (snprintf(err, sizeof(err), "%s/NoManifest.app", root), err));
    (void)removal("Goner", "com.example.goner", &changed, err);
}

static void test_names_and_args(void) {
    CHECK(nxinstall_name_ok("Calculator"), "plain name ok");
    CHECK(nxinstall_name_ok("Archive Pie"), "space inside ok");
    CHECK(!nxinstall_name_ok(".hidden"), "leading dot refused");
    CHECK(!nxinstall_name_ok("."), "dot refused");
    CHECK(!nxinstall_name_ok(".."), "dot-dot refused");
    CHECK(!nxinstall_name_ok("Trail."), "trailing dot refused");
    CHECK(!nxinstall_name_ok("Trail "), "trailing space refused");
    CHECK(!nxinstall_name_ok(" Lead"), "leading space refused");
    CHECK(!nxinstall_name_ok("a/b"), "slash refused");
    CHECK(!nxinstall_name_ok(""), "empty refused");
    CHECK(!nxinstall_name_ok(NULL), "NULL refused");

    nxinstall_result_t r;
    char err[NXAPP_ERROR_MAX];
    make_manifest("Dots", "1.0.0", "com.example.dots");
    build_signed(NXPKG_MODE_EXEC, NXPKG_MODE_FILE, NULL);
    fs_reset();
    CHECK(nxinstall_package(pkg_buf, pkg_len, "relative", trusted, 2, &FS, scratch, &r, err) == NXINSTALL_ERR_ARG, "relative root refused");
    CHECK(nxinstall_package(pkg_buf, pkg_len, "/a/../b", trusted, 2, &FS, scratch, &r, err) == NXINSTALL_ERR_ARG, "root with .. refused");
    CHECK(nxinstall_package(pkg_buf, pkg_len, "/a/", trusted, 2, &FS, scratch, &r, err) == NXINSTALL_ERR_ARG, "root with trailing / refused");
    CHECK(nxinstall_package(pkg_buf, pkg_len, "/a//b", trusted, 2, &FS, scratch, &r, err) == NXINSTALL_ERR_ARG, "root with // refused");
    CHECK(nxinstall_package(NULL, 0, root, trusted, 2, &FS, scratch, &r, err) == NXINSTALL_ERR_ARG, "no package refused");
    CHECK(nxinstall_package(pkg_buf, pkg_len, root, trusted, 2, NULL, scratch, &r, err) == NXINSTALL_ERR_ARG, "no callbacks refused");
    nxinstall_fs_t partial = FS;
    partial.flush = NULL;
    CHECK(nxinstall_package(pkg_buf, pkg_len, root, trusted, 2, &partial, scratch, &r, err) == NXINSTALL_ERR_ARG, "missing callback refused");
}

static void test_signatures(void) {
    nxinstall_result_t r;
    char err[NXAPP_ERROR_MAX];
    nxpkg_t pkg;
    nxmanifest_t m;

    /* Key text round trip */
    uint8_t pub[32], back[32];
    char text[NXSIGN_KEY_TEXT_MAX];
    CHECK(nxc_ed25519_public(pub, SEED_TRUSTED) == 0, "public key derived");
    CHECK(nxsign_format_public(pub, text, sizeof(text)) == NXSIGN_OK, "public key formatted");
    CHECK(nxsign_parse_public(text, strlen(text), back) == NXSIGN_OK && memcmp(pub, back, 32) == 0, "public key parsed back");
    CHECK(nxsign_parse_secret(text, strlen(text), back) == NXSIGN_ERR_KEY_TEXT, "public text is not a secret key");
    text[30] = 'g';
    CHECK(nxsign_parse_public(text, strlen(text), back) == NXSIGN_ERR_KEY_TEXT, "bad hex refused");
    CHECK(nxsign_format_secret(SEED_TRUSTED, text, sizeof(text)) == NXSIGN_OK, "secret formatted");
    CHECK(nxsign_parse_secret(text, strlen(text), back) == NXSIGN_OK && memcmp(back, SEED_TRUSTED, 32) == 0, "secret parsed back");
    strcat(text, "x");
    CHECK(nxsign_parse_secret(text, strlen(text), back) == NXSIGN_ERR_KEY_TEXT, "trailing text refused");

    make_prog(prog, 2, 62, 0);
    make_manifest("Signed", "1.0.0", "com.example.signed");

    /* Unsigned */
    build_pkg(NXPKG_MODE_EXEC, NXPKG_MODE_FILE, NULL);
    fs_reset();
    CHECK(install(&r, err) == NXINSTALL_ERR_SIGNATURE, "unsigned package refused");
    CHECK(strstr(err, "not signed") != NULL, "unsigned reason given");
    CHECK(fsc.writes == 0, "nothing written for unsigned");

    /* Signed by a key that is not trusted */
    build_pkg(NXPKG_MODE_EXEC, NXPKG_MODE_FILE, NULL);
    sign_pkg(SEED_OTHER);
    fs_reset();
    CHECK(install(&r, err) == NXINSTALL_ERR_SIGNATURE, "untrusted signer refused");
    CHECK(strstr(err, "not trusted") != NULL, "untrusted reason given");

    /* No trusted keys at all */
    build_signed(NXPKG_MODE_EXEC, NXPKG_MODE_FILE, NULL);
    fs_reset();
    CHECK(nxinstall_package(pkg_buf, pkg_len, root, trusted, 0, &FS, scratch, &r, err) == NXINSTALL_ERR_SIGNATURE,
          "no trusted keys: refused");

    /* Signing twice or signing with trailing bytes is refused */
    {
        static uint8_t tmp[sizeof(pkg_buf)];
        size_t n;
        CHECK(nxsign_sign(pkg_buf, pkg_len, SEED_TRUSTED, tmp, sizeof(tmp), &n) == NXSIGN_ERR_PACKAGE, "already signed refused");
    }

    /* Every byte of a signed package matters, including the signature block */
    build_signed(NXPKG_MODE_EXEC, NXPKG_MODE_FILE, NULL);
    CHECK(nxapp_check_package(pkg_buf, pkg_len, &pkg, &m, err) == NXAPP_OK, "signed package is a valid package");
    CHECK(nxsign_verify(&pkg, trusted, 2, NULL) == NXSIGN_OK, "signature verifies");
    int all_refused = 1;
    for (size_t i = 0; i < pkg_len; i++) {
        pkg_buf[i] ^= 0x20;
        int ok = nxapp_check_package(pkg_buf, pkg_len, &pkg, &m, err) == NXAPP_OK &&
                 nxsign_verify(&pkg, trusted, 2, NULL) == NXSIGN_OK;
        if (ok) {
            all_refused = 0;
            printf("[NXINSTALL] signed: byte %zu changed and still accepted\n", i);
        }
        pkg_buf[i] ^= 0x20;
    }
    CHECK(all_refused, "every changed byte of a signed package is refused");

    /* Bytes after the signature */
    pkg_buf[pkg_len] = 0;
    CHECK(nxapp_check_package(pkg_buf, pkg_len + 1, &pkg, &m, err) == NXAPP_ERR_PACKAGE, "trailing byte refused");
    CHECK(nxapp_check_package(pkg_buf, pkg_len - 1, &pkg, &m, err) == NXAPP_ERR_PACKAGE, "cut signature refused");

    /* Signature stripped: flag cleared, header checksum recomputed, block cut */
    {
        size_t total = pkg_len - NXPKG_SIGNATURE_SIZE;
        pkg_buf[6] = 0;
        uint32_t crc = nxpkg_crc32(0, pkg_buf, 44);
        put32(pkg_buf + 44, crc);
        size_t saved = pkg_len;
        pkg_len = total;
        fs_reset();
        CHECK(install(&r, err) == NXINSTALL_ERR_SIGNATURE, "stripped signature refused");
        pkg_len = saved;
    }

    /* A valid signed package installs */
    build_signed(NXPKG_MODE_EXEC, NXPKG_MODE_FILE, NULL);
    fs_reset();
    CHECK(install(&r, err) == NXINSTALL_OK, "signed package installs");
}

int main(void) {
    const char *tmp = getenv("TMPDIR");
    char tmpl[512];
    snprintf(tmpl, sizeof(tmpl), "%s/nxinstall_test.XXXXXX", (tmp && tmp[0]) ? tmp : "/tmp");
    char *base = mkdtemp(tmpl);
    if (!base) {
        printf("[NXINSTALL] cannot create a temporary folder\nRESULT: FAIL\n");
        return 1;
    }
    snprintf(root, sizeof(root), "%s/Applications", base);
    {
        uint8_t pub[32];
        nxc_ed25519_public(pub, SEED_TRUSTED);
        nxsign_key_init(&trusted[0], pub, "test-release");
        uint8_t other[32] = { 7 };
        nxsign_key_init(&trusted[1], other, "unrelated");
    }

    test_program_check();
    test_check_package();
    test_install();
    test_every_step();
    test_recover();
    test_versions();
    test_downgrade();
    test_remove();
    test_names_and_args();
    test_signatures();

    cb_remove_tree(NULL, base);
    printf("[NXINSTALL] %d checks, %d failures\n", checks, failures);
    printf("RESULT: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
