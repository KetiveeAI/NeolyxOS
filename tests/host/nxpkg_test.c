/*
 * Host unit test for the .nxpkg package format (sdk/nxpkg/nxpkg.c) and the
 * application manifest checker (sdk/nxpkg/nxmanifest.c).
 *
 * Covers: write then read back, lookup, path rules, every way a package
 * can be damaged (each single-byte change of the header, manifest and file
 * table must be refused at open; a change in file data must be refused by
 * verify), truncation, the writer's input checks, and the manifest rules.
 *
 * Build and run on the development machine:
 *   gcc -std=c11 -O1 -Wall -Wextra -I../../sdk/nxpkg -o /tmp/nxpkg_test \
 *       nxpkg_test.c ../../sdk/nxpkg/nxpkg.c ../../sdk/nxpkg/nxmanifest.c
 *   /tmp/nxpkg_test
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "nxpkg.h"
#include "nxmanifest.h"

static int checks = 0;
static int failures = 0;

#define CHECK(cond, what) do { \
    checks++; \
    if (!(cond)) { failures++; printf("[NXPKG] FAIL %s (line %d)\n", what, __LINE__); } \
} while (0)

static const char GOOD_MANIFEST[] =
    "{\n"
    "  \"name\": \"Calculator\",\n"
    "  \"version\": \"2.0.0\",\n"
    "  \"bundle_id\": \"com.neolyx.calculator\",\n"
    "  \"category\": \"Utilities\",\n"
    "  \"language\": \"reox\",\n"
    "  \"binary\": \"bin/calculator\",\n"
    "  \"icon\": \"resources/calculator.nxi\",\n"
    "  \"permissions\": [\"filesystem.read\", \"network\"],\n"
    "  \"menu\": { \"edit\": [ { \"label\": \"Copy\", \"n\": -1.5e3, \"on\": true, \"x\": null } ] },\n"
    "  \"note\": \"quote \\\" and unicode \\u00e9\"\n"
    "}\n";

static uint8_t package[8192];
static size_t package_len;

static void build_sample(void) {
    static const uint8_t prog[] = { 0x7F, 'E', 'L', 'F', 1, 2, 3, 4, 5 };
    static const uint8_t icon[] = { 'N', 'X', 'I', 0 };
    const nxpkg_input_t files[] = {
        { "bin/calculator", prog, sizeof(prog), NXPKG_MODE_EXEC },
        { "manifest.npa", (const uint8_t *)GOOD_MANIFEST, sizeof(GOOD_MANIFEST) - 1, NXPKG_MODE_FILE },
        { "resources/calculator.nxi", icon, sizeof(icon), NXPKG_MODE_FILE },
        { "resources/empty.dat", NULL, 0, NXPKG_MODE_FILE },
    };
    nxpkg_status_t st = nxpkg_write((const uint8_t *)GOOD_MANIFEST, sizeof(GOOD_MANIFEST) - 1,
                                    files, 4, package, sizeof(package), &package_len);
    CHECK(st == NXPKG_OK, "sample package is written");
    CHECK(package_len == nxpkg_write_size(sizeof(GOOD_MANIFEST) - 1, files, 4),
          "write_size predicts the written size");
}

static void test_crc(void) {
    CHECK(nxpkg_crc32(0, (const uint8_t *)"123456789", 9) == 0xCBF43926U, "CRC-32 check value");
    uint32_t part = nxpkg_crc32(0, (const uint8_t *)"1234", 4);
    CHECK(nxpkg_crc32(part, (const uint8_t *)"56789", 5) == 0xCBF43926U, "CRC-32 continues across calls");
    CHECK(nxpkg_crc32(0, NULL, 0) == 0, "CRC-32 of nothing is 0");
}

static void test_paths(void) {
    static const char *good[] = { "a", "bin/app", "resources/icons/icon_16.nxi", "a.b/c-d_e f", NULL };
    static const char *bad[] = { "", "/abs", "a/", "a//b", ".", "..", "a/../b", "a/./b", "../x",
                                 "a\\b", "c:/x", "a\nb", "a/..", NULL };
    for (int i = 0; good[i]; i++) CHECK(nxpkg_path_is_safe(good[i]), good[i]);
    for (int i = 0; bad[i]; i++) CHECK(!nxpkg_path_is_safe(bad[i]), "unsafe path is refused");
    CHECK(!nxpkg_path_is_safe(NULL), "NULL path is refused");

    char longp[NXPKG_PATH_MAX + 2];
    memset(longp, 'a', sizeof(longp));
    longp[NXPKG_PATH_MAX - 1] = '\0';
    CHECK(nxpkg_path_is_safe(longp), "255-byte path is accepted");
    longp[NXPKG_PATH_MAX - 1] = 'a';
    longp[NXPKG_PATH_MAX] = '\0';
    CHECK(!nxpkg_path_is_safe(longp), "256-byte path is refused");
}

static void test_round_trip(void) {
    nxpkg_t pkg;
    CHECK(nxpkg_open(package, package_len, &pkg) == NXPKG_OK, "sample package opens");
    CHECK(nxpkg_verify(&pkg) == NXPKG_OK, "sample package verifies");
    CHECK(pkg.file_count == 4, "four files");
    CHECK(pkg.manifest_size == sizeof(GOOD_MANIFEST) - 1 &&
          memcmp(pkg.manifest, GOOD_MANIFEST, pkg.manifest_size) == 0, "manifest bytes survive");

    nxpkg_entry_t e;
    CHECK(nxpkg_find(&pkg, "bin/calculator", &e) == NXPKG_OK && e.size == 9 &&
          e.mode == NXPKG_MODE_EXEC && e.data[0] == 0x7F, "program is found, executable, intact");
    CHECK(nxpkg_find(&pkg, "resources/empty.dat", &e) == NXPKG_OK && e.size == 0,
          "empty file is found");
    CHECK(nxpkg_entry_verify(&e) == NXPKG_OK, "empty file verifies");
    CHECK(nxpkg_find(&pkg, "bin/missing", &e) == NXPKG_ERR_ENTRY, "absent path is not found");
    CHECK(nxpkg_find(&pkg, "", &e) == NXPKG_ERR_ENTRY, "empty path is not found");
    CHECK(nxpkg_entry(&pkg, 4, &e) == NXPKG_ERR_ARG, "index past the end is refused");
    CHECK(nxpkg_entry(&pkg, 0, &e) == NXPKG_OK && strcmp(e.path, "bin/calculator") == 0,
          "entries come back sorted");

    /* Bytes after the package (a longer buffer) are fine */
    CHECK(nxpkg_open(package, sizeof(package), &pkg) == NXPKG_OK, "trailing buffer space is accepted");
}

static void test_arguments(void) {
    nxpkg_t pkg;
    nxpkg_entry_t e;
    CHECK(nxpkg_open(NULL, 100, &pkg) == NXPKG_ERR_ARG, "open(NULL buffer)");
    CHECK(nxpkg_open(package, package_len, NULL) == NXPKG_ERR_ARG, "open(NULL out)");
    CHECK(nxpkg_verify(NULL) == NXPKG_ERR_ARG, "verify(NULL)");
    CHECK(nxpkg_entry(NULL, 0, &e) == NXPKG_ERR_ARG, "entry(NULL package)");
    CHECK(nxpkg_entry_verify(NULL) == NXPKG_ERR_ARG, "entry_verify(NULL)");
    CHECK(nxpkg_find(NULL, "a", &e) == NXPKG_ERR_ARG, "find(NULL package)");
    CHECK(nxpkg_strerror((nxpkg_status_t)999) != NULL, "strerror never returns NULL");
}

static void test_damage(void) {
    nxpkg_t pkg;
    static uint8_t copy[sizeof(package)];

    /* Every length shorter than the package is refused */
    int truncated_ok = 1;
    for (size_t len = 0; len < package_len; len++) {
        if (nxpkg_open(package, len, &pkg) == NXPKG_OK) truncated_ok = 0;
    }
    CHECK(truncated_ok, "every truncated length is refused");

    /* Find where file data starts */
    CHECK(nxpkg_open(package, package_len, &pkg) == NXPKG_OK, "sample opens before damage tests");
    size_t data_off = (size_t)(pkg.data - pkg.base);

    /* Any single changed byte in the header, manifest or table: open fails */
    int meta_ok = 1;
    for (size_t i = 0; i < data_off; i++) {
        memcpy(copy, package, package_len);
        copy[i] ^= 0x01;
        if (nxpkg_open(copy, package_len, &pkg) == NXPKG_OK) { meta_ok = 0; break; }
    }
    CHECK(meta_ok, "every single-byte change before the data is refused at open");

    /* Any single changed byte in file data: open passes, verify fails */
    int data_ok = 1;
    for (size_t i = data_off; i < package_len; i++) {
        memcpy(copy, package, package_len);
        copy[i] ^= 0x80;
        if (nxpkg_open(copy, package_len, &pkg) != NXPKG_OK ||
            nxpkg_verify(&pkg) != NXPKG_ERR_DATA_CRC) { data_ok = 0; break; }
    }
    CHECK(data_ok, "every single-byte change in file data is caught by verify");

    memcpy(copy, package, package_len);
    copy[0] = 'Z';
    CHECK(nxpkg_open(copy, package_len, &pkg) == NXPKG_ERR_MAGIC, "wrong magic is named");
    memcpy(copy, package, package_len);
    copy[4] = 1;
    CHECK(nxpkg_open(copy, package_len, &pkg) == NXPKG_ERR_VERSION, "version 1 is named as unsupported");
}

static void test_writer_checks(void) {
    static uint8_t out[4096];
    size_t len = 0;
    const uint8_t *m = (const uint8_t *)GOOD_MANIFEST;
    uint32_t mlen = sizeof(GOOD_MANIFEST) - 1;
    static const uint8_t one = 1;

    const nxpkg_input_t unsorted[] = { { "b", &one, 1, 0 }, { "a", &one, 1, 0 } };
    CHECK(nxpkg_write(m, mlen, unsorted, 2, out, sizeof(out), &len) == NXPKG_ERR_PATH,
          "unsorted input is refused");
    const nxpkg_input_t twice[] = { { "a", &one, 1, 0 }, { "a", &one, 1, 0 } };
    CHECK(nxpkg_write(m, mlen, twice, 2, out, sizeof(out), &len) == NXPKG_ERR_PATH,
          "duplicate path is refused");
    const nxpkg_input_t escape[] = { { "../etc/passwd", &one, 1, 0 } };
    CHECK(nxpkg_write(m, mlen, escape, 1, out, sizeof(out), &len) == NXPKG_ERR_PATH,
          "path with '..' is refused");
    const nxpkg_input_t badmode[] = { { "a", &one, 1, 7 } };
    CHECK(nxpkg_write(m, mlen, badmode, 1, out, sizeof(out), &len) == NXPKG_ERR_ENTRY,
          "unknown mode is refused");
    const nxpkg_input_t nodata[] = { { "a", NULL, 5, 0 } };
    CHECK(nxpkg_write(m, mlen, nodata, 1, out, sizeof(out), &len) == NXPKG_ERR_ARG,
          "missing data is refused");
    const nxpkg_input_t fine[] = { { "a", &one, 1, 0 } };
    CHECK(nxpkg_write(m, mlen, fine, 1, out, 64, &len) == NXPKG_ERR_TRUNCATED,
          "too small output buffer is refused");
    CHECK(nxpkg_write(m, 0, fine, 1, out, sizeof(out), &len) == NXPKG_ERR_TOO_LARGE,
          "empty manifest is refused");
    CHECK(nxpkg_write_size(NXPKG_MAX_MANIFEST + 1, fine, 1) == 0, "oversized manifest is refused");
    CHECK(nxpkg_write_size(mlen, fine, NXPKG_MAX_FILES + 1) == 0, "too many files is refused");
    CHECK(nxpkg_write(m, mlen, NULL, 0, out, sizeof(out), &len) == NXPKG_OK,
          "a package with no files can be written");
    nxpkg_t pkg;
    CHECK(nxpkg_open(out, len, &pkg) == NXPKG_OK && pkg.file_count == 0, "and read back");
}

/* Parse @json and report whether the status and (when given) the message match */
static int manifest_is(const char *json, nxmanifest_status_t want, const char *message_part) {
    nxmanifest_t m;
    char error[NXMANIFEST_ERROR_MAX];
    nxmanifest_status_t st = nxmanifest_parse(json, strlen(json), &m, error);
    if (st != want) {
        printf("        got status %d, message '%s'\n", (int)st, error);
        return 0;
    }
    if (message_part && !strstr(error, message_part)) {
        printf("        message '%s' lacks '%s'\n", error, message_part);
        return 0;
    }
    return 1;
}

#define BASE "\"name\":\"A\",\"version\":\"1.0.0\",\"bundle_id\":\"com.x.a\",\"category\":\"System\",\"binary\":\"bin/a\""

static void test_manifest(void) {
    nxmanifest_t m;
    char error[NXMANIFEST_ERROR_MAX];
    nxmanifest_status_t st = nxmanifest_parse(GOOD_MANIFEST, sizeof(GOOD_MANIFEST) - 1, &m, error);
    CHECK(st == NXMANIFEST_OK, "good manifest is accepted");
    CHECK(strcmp(m.name, "Calculator") == 0 && strcmp(m.version, "2.0.0") == 0 &&
          strcmp(m.bundle_id, "com.neolyx.calculator") == 0 && strcmp(m.category, "Utilities") == 0 &&
          strcmp(m.binary, "bin/calculator") == 0 && strcmp(m.icon, "resources/calculator.nxi") == 0 &&
          strcmp(m.language, "reox") == 0, "fields are extracted");
    CHECK(m.permission_count == 2 && strcmp(m.permissions[0], "filesystem.read") == 0 &&
          strcmp(m.permissions[1], "network") == 0, "permissions are extracted in order");

    CHECK(manifest_is("{" BASE ",\"permissions\":[]}", NXMANIFEST_OK, NULL),
          "minimal manifest, no icon, no permissions");
    CHECK(nxmanifest_parse("{}", 2, &m, NULL) == NXMANIFEST_ERR_MISSING, "NULL error buffer is allowed");

    CHECK(manifest_is("", NXMANIFEST_ERR_ARG, "empty"), "empty text");
    CHECK(manifest_is("[Application]\nName = Calendar\n", NXMANIFEST_ERR_SYNTAX, "JSON object"),
          "INI text is refused");
    CHECK(manifest_is("{" BASE ",\"permissions\":[]} x", NXMANIFEST_ERR_SYNTAX, "after"), "text after the object");
    CHECK(manifest_is("{" BASE ",\"permissions\":[],}", NXMANIFEST_ERR_SYNTAX, NULL), "trailing comma");
    CHECK(manifest_is("{" BASE ",\"permissions\":[]", NXMANIFEST_ERR_SYNTAX, NULL), "unclosed object");
    CHECK(manifest_is("{" BASE ",\"permissions\":[],\"x\":\"abc}", NXMANIFEST_ERR_SYNTAX, "unterminated"),
          "unterminated string");
    CHECK(manifest_is("{" BASE ",\"permissions\":[],\"x\":01}", NXMANIFEST_ERR_SYNTAX, NULL), "bad number");
    CHECK(manifest_is("{" BASE ",\"permissions\":[],\"x\":\"\\q\"}", NXMANIFEST_ERR_SYNTAX, "escape"), "bad escape");

    CHECK(manifest_is("{" BASE "}", NXMANIFEST_ERR_MISSING, "permissions"), "permissions missing");
    CHECK(manifest_is("{\"name\":\"A\",\"permissions\":[]}", NXMANIFEST_ERR_MISSING, "version"), "version missing");
    CHECK(manifest_is("{" BASE ",\"permissions\":[],\"name\":\"B\"}", NXMANIFEST_ERR_FIELD, "twice"),
          "field given twice");
    CHECK(manifest_is("{" BASE ",\"permissions\":\"network\"}", NXMANIFEST_ERR_FIELD, "array"),
          "permissions not an array");
    CHECK(manifest_is("{" BASE ",\"permissions\":[\"root\"]}", NXMANIFEST_ERR_FIELD, "unknown permission: root"),
          "unknown permission");
    CHECK(manifest_is("{" BASE ",\"permissions\":[\"network\",\"network\"]}", NXMANIFEST_ERR_FIELD, "twice"),
          "permission listed twice");
    CHECK(manifest_is("{\"name\":7,\"version\":\"1.0.0\",\"bundle_id\":\"com.x.a\",\"category\":\"System\","
                      "\"binary\":\"bin/a\",\"permissions\":[]}", NXMANIFEST_ERR_FIELD, "string"),
          "name not a string");

#define WITH(field, value) "{\"name\":\"A\",\"version\":\"1.0.0\",\"bundle_id\":\"com.x.a\"," \
    "\"category\":\"System\",\"binary\":\"bin/a\",\"permissions\":[]," "\"" field "\":\"" value "\"}"
    CHECK(manifest_is(WITH("icon", "../../secret"), NXMANIFEST_ERR_FIELD, "icon"), "icon escaping the bundle");
    CHECK(manifest_is(WITH("language", "RE OX"), NXMANIFEST_ERR_FIELD, "language"), "bad language");
#undef WITH

#define REPLACING(name, version, id, category, binary) "{\"name\":\"" name "\",\"version\":\"" version "\"," \
    "\"bundle_id\":\"" id "\",\"category\":\"" category "\",\"binary\":\"" binary "\",\"permissions\":[]}"
    CHECK(manifest_is(REPLACING("A/B", "1.0.0", "com.x.a", "System", "bin/a"), NXMANIFEST_ERR_FIELD, "name"),
          "name with a slash");
    CHECK(manifest_is(REPLACING("", "1.0.0", "com.x.a", "System", "bin/a"), NXMANIFEST_ERR_FIELD, "name"),
          "empty name");
    CHECK(manifest_is(REPLACING("A", "1.0", "com.x.a", "System", "bin/a"), NXMANIFEST_ERR_FIELD, "version"),
          "two-part version");
    CHECK(manifest_is(REPLACING("A", "1.0.0-beta", "com.x.a", "System", "bin/a"), NXMANIFEST_ERR_FIELD, "version"),
          "version with a suffix");
    CHECK(manifest_is(REPLACING("A", "1.0.0", "calculator", "System", "bin/a"), NXMANIFEST_ERR_FIELD, "bundle_id"),
          "one-part bundle_id");
    CHECK(manifest_is(REPLACING("A", "1.0.0", "Com.X.A", "System", "bin/a"), NXMANIFEST_ERR_FIELD, "bundle_id"),
          "uppercase bundle_id");
    CHECK(manifest_is(REPLACING("A", "1.0.0", "com.x.a", "system", "bin/a"), NXMANIFEST_ERR_FIELD, "category"),
          "category in the wrong case");
    CHECK(manifest_is(REPLACING("A", "1.0.0", "com.x.a", "System", "/bin/a"), NXMANIFEST_ERR_FIELD, "binary"),
          "absolute binary path");
    CHECK(manifest_is(REPLACING("A", "1.0.0", "com.x.a", "System", "bin/../../a"), NXMANIFEST_ERR_FIELD, "binary"),
          "binary escaping the bundle");
#undef REPLACING

    /* Nesting deeper than the limit is refused, not followed */
    char deep[256];
    size_t n = 0;
    n += (size_t)snprintf(deep + n, sizeof(deep) - n, "{" BASE ",\"permissions\":[],\"x\":");
    for (int i = 0; i < 40; i++) deep[n++] = '[';
    for (int i = 0; i < 40; i++) deep[n++] = ']';
    deep[n++] = '}';
    deep[n] = '\0';
    CHECK(manifest_is(deep, NXMANIFEST_ERR_SYNTAX, "nested too deeply"), "40 levels of nesting");
}

int main(void) {
    test_crc();
    test_paths();
    build_sample();
    test_round_trip();
    test_arguments();
    test_damage();
    test_writer_checks();
    test_manifest();

    printf("[NXPKG] %d checks, %d failed\n", checks, failures);
    printf("[NXPKG] RESULT: %s\n", failures == 0 ? "PASS" : "FAIL");
    return failures == 0 ? 0 : 1;
}
