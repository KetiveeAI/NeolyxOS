/*
 * Host test: local account store (desktop/lib/nxaccount.c).
 *
 * The platform seam (nxsec_platform.h) is implemented in memory, so read
 * and write failures can be forced. Every file the store writes is also
 * checked independently: the stored hash must equal PBKDF2-HMAC-SHA-256
 * of the password with the stored salt and count, and the password must
 * not appear in the file.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "nxaccount.h"
#include "nxpassword.h"
#include "nxsec_platform.h"
#include "nxcrypto/pbkdf2.h"
#include "nxcrypto/sha2.h"

static int g_checks, g_failed;

#define CHECK(cond) do {                                                      \
    g_checks++;                                                               \
    if (!(cond)) { g_failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

/* ---- in-memory platform ---- */

static char   g_file[NXACCT_FILE_MAX * 2];
static size_t g_file_len;
static int    g_file_exists;
static int    g_write_fails;
static int    g_read_error;
static int    g_writes;
static char   g_path[128];
static char   g_log[65536];

/* The backup copy. g_writes and g_path above are about the main file. */
static char   g_bak[NXACCT_FILE_MAX * 2];
static size_t g_bak_len;
static int    g_bak_exists, g_bak_write_fails, g_bak_read_error, g_bak_writes;

int nxsec_file_read(const char *path, void *buf, size_t cap, size_t *len) {
    *len = 0;
    if (strcmp(path, NXACCT_BACKUP_PATH) == 0) {
        if (g_bak_read_error) return NXSEC_IO_ERROR;
        if (!g_bak_exists) return NXSEC_IO_NOT_FOUND;
        if (g_bak_len > cap) return NXSEC_IO_TOO_LARGE;
        memcpy(buf, g_bak, g_bak_len);
        *len = g_bak_len;
        return NXSEC_IO_OK;
    }
    if (strcmp(path, NXACCT_PATH) != 0) return NXSEC_IO_NOT_FOUND;
    if (g_read_error) return NXSEC_IO_ERROR;
    if (!g_file_exists) return NXSEC_IO_NOT_FOUND;
    if (g_file_len > cap) return NXSEC_IO_TOO_LARGE;
    memcpy(buf, g_file, g_file_len);
    *len = g_file_len;
    return NXSEC_IO_OK;
}

int nxsec_file_write(const char *path, const void *buf, size_t len) {
    if (strcmp(path, NXACCT_BACKUP_PATH) == 0) {
        g_bak_writes++;
        if (g_bak_write_fails || len >= sizeof(g_bak)) return NXSEC_IO_ERROR;
        memcpy(g_bak, buf, len);
        g_bak[len] = '\0';
        g_bak_len = len;
        g_bak_exists = 1;
        return NXSEC_IO_OK;
    }
    g_writes++;
    snprintf(g_path, sizeof(g_path), "%s", path);
    if (g_write_fails) return NXSEC_IO_ERROR;
    if (len >= sizeof(g_file)) return NXSEC_IO_ERROR;
    memcpy(g_file, buf, len);
    g_file[len] = '\0';
    g_file_len = len;
    g_file_exists = 1;
    return NXSEC_IO_OK;
}

void nxsec_log(const char *line) {
    size_t n = strlen(g_log);
    snprintf(g_log + n, sizeof(g_log) - n, "%s\n", line);
}

uint64_t nxsec_uptime_ms(void) { return 1000; }

static int g_entropy_fails;
static uint8_t g_entropy_byte = 0x5A;
static int fake_entropy(uint8_t *out, size_t n) {
    if (g_entropy_fails) { memset(out, 0, n); return -1; }
    for (size_t i = 0; i < n; i++) out[i] = (uint8_t)(g_entropy_byte + i * 7);
    return 0;
}

static void reset(void) {
    memset(g_file, 0, sizeof(g_file));
    g_file_len = 0;
    g_file_exists = 0;
    g_write_fails = 0;
    g_read_error = 0;
    g_writes = 0;
    g_entropy_fails = 0;
    g_bak_len = 0;
    g_bak_exists = g_bak_write_fails = g_bak_read_error = g_bak_writes = 0;
    g_log[0] = '\0';
    nxpw_policy_t p;
    nxpw_policy_defaults(&p);
    nxpw_policy_set(&p);
}

/* ---- helpers on the stored text ---- */

static const char *PW = "Neolyx-Beta7";

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

/* Value of "key = " in the stored file (first occurrence) into out. */
static int field(const char *key, char *out, size_t cap) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\n%s = ", key);
    const char *p = strstr(g_file, pat);
    if (!p) return -1;
    p += strlen(pat);
    size_t n = 0;
    while (p[n] && p[n] != '\n' && n + 1 < cap) { out[n] = p[n]; n++; }
    out[n] = '\0';
    return 0;
}

static int unhex(const char *s, uint8_t *out, size_t n) {
    if (strlen(s) != 2 * n) return -1;
    for (size_t i = 0; i < n; i++) {
        int a = hexval(s[2 * i]), b = hexval(s[2 * i + 1]);
        if (a < 0 || b < 0) return -1;
        out[i] = (uint8_t)(a * 16 + b);
    }
    return 0;
}

/* Replace the check line so an edited body is accepted by the checksum
 * (tests that the field rules, not only the checksum, reject it). */
static void resign(void) {
    char *ck = strstr(g_file, "check = ");
    if (!ck) return;
    size_t body = (size_t)(ck - g_file);
    uint8_t d[32];
    nxc_sha256(g_file, body, d);
    char *w = ck + strlen("check = ");
    for (int i = 0; i < 32; i++) sprintf(w + 2 * i, "%02x", d[i]);
    w[64] = '\n';
    w[65] = '\0';
    g_file_len = body + strlen("check = ") + 65;
}

/* Replace the first occurrence of from with to in the file. */
static void edit(const char *from, const char *to) {
    char *p = strstr(g_file, from);
    if (!p) return;
    char tmp[sizeof(g_file)];
    size_t pre = (size_t)(p - g_file);
    snprintf(tmp, sizeof(tmp), "%.*s%s%s", (int)pre, g_file, to, p + strlen(from));
    snprintf(g_file, sizeof(g_file), "%s", tmp);
    g_file_len = strlen(g_file);
}

static int create_ok(void) {
    return nxacct_create_first("testuser", "Test User", PW, strlen(PW), "a hint", fake_entropy);
}

/* ---- tests ---- */

static void test_names(void) {
    printf("[names]\n");
    CHECK(nxacct_check_name("anurag") == NULL);
    CHECK(nxacct_check_name("a.b_c-9") == NULL);
    CHECK(nxacct_check_name("") != NULL);
    CHECK(nxacct_check_name(NULL) != NULL);
    CHECK(nxacct_check_name("Anurag") != NULL);
    CHECK(nxacct_check_name("9lives") != NULL);
    CHECK(nxacct_check_name("bad name") != NULL);
    CHECK(nxacct_check_name("../etc") != NULL);
    CHECK(nxacct_check_name("root") != NULL);
    CHECK(nxacct_check_name("user") != NULL);
    CHECK(nxacct_check_name("abcdefghijabcdefghijabcdefghija") == NULL);    /* 31 */
    CHECK(nxacct_check_name("abcdefghijabcdefghijabcdefghijab") != NULL);   /* 32 */
}

static void test_create_and_verify(void) {
    printf("[create, verify, list]\n");
    reset();
    CHECK(nxacct_verify("testuser", PW, strlen(PW)) == NXACCT_ERR_NOT_FOUND);
    int count = -1;
    nxacct_info_t info[NXACCT_MAX];
    CHECK(nxacct_list(info, NXACCT_MAX, &count) == NXACCT_ERR_NOT_FOUND);

    CHECK(create_ok() == NXACCT_OK);
    CHECK(g_writes == 1);
    CHECK(strcmp(g_path, NXACCT_PATH) == 0);
    CHECK(strstr(g_file, PW) == NULL);                  /* never in plain text */
    CHECK(strstr(g_log, PW) == NULL);                   /* never logged */
    CHECK(strstr(g_log, "a hint") == NULL);
    CHECK(strstr(g_file, "\nname = testuser\n") != NULL);
    CHECK(strstr(g_file, "\nadmin = true\n") != NULL);
    CHECK(strstr(g_file, "\nkdf = pbkdf2-sha256\n") != NULL);

    /* Independent check of the stored verifier. */
    char v[160];
    uint8_t salt[16], hash[32], want[32];
    CHECK(field("iterations", v, sizeof(v)) == 0 && strtoul(v, NULL, 10) == NXACCT_ITERATIONS);
    CHECK(field("salt", v, sizeof(v)) == 0 && unhex(v, salt, 16) == 0);
    CHECK(salt[0] == 0x5A && salt[1] == 0x61);          /* came from the entropy source */
    CHECK(field("hash", v, sizeof(v)) == 0 && unhex(v, hash, 32) == 0);
    CHECK(nxc_pbkdf2_sha256(PW, strlen(PW), salt, 16, NXACCT_ITERATIONS, want, 32) == 0);
    CHECK(memcmp(hash, want, 32) == 0);

    CHECK(nxacct_verify("testuser", PW, strlen(PW)) == NXACCT_OK);
    CHECK(nxacct_verify("testuser", "Neolyx-Beta8", 12) == NXACCT_ERR_DENIED);
    CHECK(nxacct_verify("testuser", PW, strlen(PW) - 1) == NXACCT_ERR_DENIED);
    CHECK(nxacct_verify("someone", PW, strlen(PW)) == NXACCT_ERR_DENIED);
    CHECK(nxacct_verify("testuser", PW, 0) == NXACCT_ERR_DENIED);
    CHECK(strstr(g_log, PW) == NULL);

    CHECK(nxacct_list(info, NXACCT_MAX, &count) == NXACCT_OK);
    CHECK(count == 1);
    CHECK(strcmp(info[0].name, "testuser") == 0);
    CHECK(strcmp(info[0].full_name, "Test User") == 0);
    CHECK(strcmp(info[0].hint, "a hint") == 0);
    CHECK(info[0].admin == 1);

    /* First-run only: a second create is refused and changes nothing. */
    char before[sizeof(g_file)];
    memcpy(before, g_file, sizeof(g_file));
    CHECK(nxacct_create_first("second", "Second Person", "Gx7-paris-Lime", 14, "", fake_entropy) == NXACCT_ERR_EXISTS);
    CHECK(memcmp(before, g_file, sizeof(g_file)) == 0);
    CHECK(g_writes == 1);

    /* An empty hint is stored and loads. */
    reset();
    CHECK(nxacct_create_first("testuser", "Test User", PW, strlen(PW), NULL, fake_entropy) == NXACCT_OK);
    CHECK(strstr(g_file, "\nhint = \n") != NULL);
    CHECK(nxacct_verify("testuser", PW, strlen(PW)) == NXACCT_OK);
}

static void test_create_refusals(void) {
    printf("[create refusals]\n");
    reset();
    CHECK(nxacct_create_first("testuser", "Test User", "password", 8, "", fake_entropy) == NXACCT_ERR_POLICY);
    CHECK(nxacct_create_first("testuser", "Test User", "abcdefgh", 8, "", fake_entropy) == NXACCT_ERR_POLICY);
    CHECK(nxacct_create_first("testuser", "Test User", "Testuser-77", 11, "", fake_entropy) == NXACCT_ERR_POLICY);
    CHECK(nxacct_create_first("testuser", "Test User", "Ab1-", 4, "", fake_entropy) == NXACCT_ERR_POLICY);
    char longpw[80];
    memset(longpw, 'x', sizeof(longpw));
    memcpy(longpw, "Aa1-", 4);
    CHECK(nxacct_create_first("testuser", "Test User", longpw, 64, "", fake_entropy) == NXACCT_ERR_POLICY);
    CHECK(nxacct_create_first("testuser", "Test User", PW, strlen(PW), "it is neolyx-beta7", fake_entropy)
          == NXACCT_ERR_INVALID);
    CHECK(nxacct_create_first("Root", "Test User", PW, strlen(PW), "", fake_entropy) == NXACCT_ERR_INVALID);
    CHECK(nxacct_create_first("testuser", "", PW, strlen(PW), "", fake_entropy) == NXACCT_ERR_INVALID);
    CHECK(nxacct_create_first("testuser", "Test\nUser", PW, strlen(PW), "", fake_entropy) == NXACCT_ERR_INVALID);
    CHECK(nxacct_create_first("testuser", "Test User", PW, strlen(PW), "line\nbreak", fake_entropy) == NXACCT_ERR_INVALID);
    CHECK(nxacct_create_first("testuser", "Test User", PW, strlen(PW), "", NULL) == NXACCT_ERR_INVALID);
    CHECK(nxacct_create_first(NULL, "Test User", PW, strlen(PW), "", fake_entropy) == NXACCT_ERR_INVALID);
    CHECK(g_writes == 0);

    /* The minimum length Settings > Passwords sets applies here too. */
    nxpw_policy_t p;
    nxpw_policy_defaults(&p);
    p.min_length = 14;
    CHECK(nxpw_policy_set(&p) == 0);
    CHECK(nxacct_create_first("testuser", "Test User", PW, strlen(PW), "", fake_entropy) == NXACCT_ERR_POLICY);
    CHECK(nxacct_create_first("testuser", "Test User", "Neolyx-Beta7-ok", 15, "", fake_entropy) == NXACCT_OK);
    CHECK(strstr(g_log, "Neolyx-Beta7-ok") == NULL);
}

static void test_failures(void) {
    printf("[write, read and entropy failures]\n");
    reset();
    g_entropy_fails = 1;
    CHECK(create_ok() == NXACCT_ERR_RANDOM);
    CHECK(g_writes == 0 && !g_file_exists);

    reset();
    g_write_fails = 1;
    CHECK(create_ok() == NXACCT_ERR_IO);
    CHECK(!g_file_exists);
    g_write_fails = 0;
    CHECK(create_ok() == NXACCT_OK);                    /* retry works */

    /* An unreadable file is never overwritten. */
    reset();
    CHECK(create_ok() == NXACCT_OK);
    g_bak_exists = 0;
    g_read_error = 1;
    g_writes = 0;
    CHECK(create_ok() == NXACCT_ERR_IO);
    CHECK(g_writes == 0);
    CHECK(nxacct_verify("testuser", PW, strlen(PW)) == NXACCT_ERR_IO);

    /* Nor is a damaged one. */
    reset();
    CHECK(create_ok() == NXACCT_OK);
    g_bak_exists = 0;
    g_file[g_file_len - 3] ^= 1;
    g_writes = 0;
    CHECK(create_ok() == NXACCT_ERR_CORRUPT);
    CHECK(g_writes == 0);
}

static void test_hostile_files(void) {
    printf("[hostile files]\n");
    nxacct_info_t info[NXACCT_MAX];
    int count;
    char good[sizeof(g_file)];
    size_t good_len;
    reset();
    CHECK(create_ok() == NXACCT_OK);
    g_bak_exists = 0;
    memcpy(good, g_file, sizeof(g_file));
    good_len = g_file_len;
#define RESTORE() do { memcpy(g_file, good, sizeof(g_file)); g_file_len = good_len; } while (0)

    /* The checksum catches any change. */
    RESTORE(); edit("Test User", "Evil User");
    CHECK(nxacct_list(info, NXACCT_MAX, &count) == NXACCT_ERR_CORRUPT);
    CHECK(nxacct_verify("testuser", PW, strlen(PW)) == NXACCT_ERR_CORRUPT);
    /* No check line. */
    RESTORE(); { char *ck = strstr(g_file, "check = "); *ck = '\0'; g_file_len = strlen(g_file); }
    CHECK(nxacct_list(info, NXACCT_MAX, &count) == NXACCT_ERR_CORRUPT);
    /* Truncated. */
    RESTORE(); g_file_len /= 2; g_file[g_file_len] = '\0';
    CHECK(nxacct_list(info, NXACCT_MAX, &count) == NXACCT_ERR_CORRUPT);
    /* Empty. */
    RESTORE(); g_file_len = 0; g_file[0] = '\0';
    CHECK(nxacct_list(info, NXACCT_MAX, &count) == NXACCT_ERR_CORRUPT);
    /* Too large. */
    RESTORE(); g_file_len = NXACCT_FILE_MAX + 1;
    CHECK(nxacct_list(info, NXACCT_MAX, &count) == NXACCT_ERR_CORRUPT);

    /* With a valid checksum, the field rules still apply. */
    RESTORE(); edit("iterations = 600000", "iterations = 1000"); resign();
    CHECK(nxacct_verify("testuser", PW, strlen(PW)) == NXACCT_ERR_CORRUPT);
    RESTORE(); edit("iterations = 600000", "iterations = 99999999999"); resign();
    CHECK(nxacct_list(info, NXACCT_MAX, &count) == NXACCT_ERR_CORRUPT);
    RESTORE(); edit("kdf = pbkdf2-sha256", "kdf = plain"); resign();
    CHECK(nxacct_list(info, NXACCT_MAX, &count) == NXACCT_ERR_CORRUPT);
    RESTORE(); edit("name = testuser", "name = ../root"); resign();
    CHECK(nxacct_list(info, NXACCT_MAX, &count) == NXACCT_ERR_CORRUPT);
    RESTORE(); edit("admin = true", "admin = yes"); resign();
    CHECK(nxacct_list(info, NXACCT_MAX, &count) == NXACCT_ERR_CORRUPT);
    RESTORE(); edit("salt = 5a", "salt = 5A"); resign();
    CHECK(nxacct_list(info, NXACCT_MAX, &count) == NXACCT_ERR_CORRUPT);
    RESTORE(); edit("salt = 5a", "salt = "); resign();
    CHECK(nxacct_list(info, NXACCT_MAX, &count) == NXACCT_ERR_CORRUPT);
    RESTORE(); edit("admin = true\n", "admin = true\nshell = /bin/sh\n"); resign();
    CHECK(nxacct_list(info, NXACCT_MAX, &count) == NXACCT_ERR_CORRUPT);
    RESTORE(); edit("admin = true\n", "admin = true\nadmin = false\n"); resign();
    CHECK(nxacct_list(info, NXACCT_MAX, &count) == NXACCT_ERR_CORRUPT);
    RESTORE(); edit("hash = ", "hash_ = "); resign();
    CHECK(nxacct_list(info, NXACCT_MAX, &count) == NXACCT_ERR_CORRUPT);
    RESTORE(); edit("version = 1", "version = 2"); resign();
    CHECK(nxacct_list(info, NXACCT_MAX, &count) == NXACCT_ERR_CORRUPT);
    RESTORE(); edit("Test User", "Test\x01User"); resign();
    CHECK(nxacct_list(info, NXACCT_MAX, &count) == NXACCT_ERR_CORRUPT);
    /* Two accounts with one name. */
    RESTORE();
    {
        char *acc = strstr(g_file, "[account]");
        char *ck = strstr(g_file, "check = ");
        char block[1024];
        snprintf(block, sizeof(block), "%.*s", (int)(ck - acc), acc);
        edit("check = ", "");
        size_t n = strlen(g_file);
        char *line_end = strstr(g_file + (ck - g_file), "\n");
        (void)line_end;
        /* Rebuild: body + block twice + check placeholder. */
        char body[sizeof(g_file)];
        snprintf(body, sizeof(body), "%.*s%scheck = x\n", (int)(ck - g_file), good, block);
        snprintf(g_file, sizeof(g_file), "%s", body);
        g_file_len = strlen(g_file);
        (void)n;
        resign();
        CHECK(nxacct_list(info, NXACCT_MAX, &count) == NXACCT_ERR_CORRUPT);
        /* The same block under another name is a valid second account. */
        edit("[account]\nname = testuser", "[account]\nname = second");
        resign();
        CHECK(nxacct_list(info, NXACCT_MAX, &count) == NXACCT_OK && count == 2);
        CHECK(strcmp(info[0].name, "second") == 0 && strcmp(info[1].name, "testuser") == 0);
        CHECK(nxacct_verify("testuser", PW, strlen(PW)) == NXACCT_OK);
    }
    /* list honours max. */
    CHECK(nxacct_list(info, 1, &count) == NXACCT_OK && count == 1);
    CHECK(nxacct_list(NULL, 1, &count) == NXACCT_ERR_INVALID);
    RESTORE();
    CHECK(nxacct_verify("testuser", PW, strlen(PW)) == NXACCT_OK);
#undef RESTORE
}

static int same_copies(void) {
    return g_file_exists && g_bak_exists && g_file_len == g_bak_len && memcmp(g_file, g_bak, g_bak_len) == 0;
}

static void test_backup(void) {
    printf("[backup copy]\n");
    nxacct_info_t info[NXACCT_MAX];
    int count;
    reset();
    CHECK(create_ok() == NXACCT_OK);
    CHECK(same_copies() && g_bak_writes == 1);
    CHECK(nxacct_list(info, NXACCT_MAX, &count) == NXACCT_OK && !nxacct_using_backup());
    CHECK(nxacct_sync_copies() == NXACCT_OK);
    CHECK(g_writes == 1 && g_bak_writes == 1);          /* equal: nothing written */

    /* Main file missing (0), damaged (1), empty (2), unreadable (3). */
    for (int bad = 0; bad < 4; bad++) {
        reset();
        CHECK(create_ok() == NXACCT_OK);
        if (bad == 0) g_file_exists = 0;
        if (bad == 1) g_file[g_file_len / 2] ^= 1;
        if (bad == 2) g_file_len = 0;
        if (bad == 3) g_read_error = 1;
        g_writes = g_bak_writes = 0;
        CHECK(nxacct_list(info, NXACCT_MAX, &count) == NXACCT_OK && count == 1);
        CHECK(nxacct_using_backup() && strcmp(info[0].name, "testuser") == 0);
        CHECK(nxacct_verify("testuser", "Neolyx-Beta8", 12) == NXACCT_ERR_DENIED);
        CHECK(nxacct_verify("testuser", PW, strlen(PW)) == NXACCT_OK);
        CHECK(nxacct_create_first("second", "S", "Gx7-paris-Lime", 14, "", fake_entropy) == NXACCT_ERR_EXISTS);
        CHECK(g_writes == 0 && g_bak_writes == 0);      /* reading and checking repair nothing */
        if (bad == 3) {
            CHECK(nxacct_sync_copies() == NXACCT_ERR_IO);   /* may be fine: left alone */
            CHECK(g_writes == 0 && g_bak_writes == 0);
            continue;
        }
        g_write_fails = 1;
        CHECK(nxacct_sync_copies() == NXACCT_ERR_IO);
        g_write_fails = 0;
        CHECK(nxacct_sync_copies() == NXACCT_OK && same_copies() && g_bak_writes == 0);
        CHECK(nxacct_list(info, NXACCT_MAX, &count) == NXACCT_OK && !nxacct_using_backup());
    }

    /* Backup missing (an account made before there was one), damaged, or
     * different: the main file wins and is copied. */
    for (int bad = 0; bad < 3; bad++) {
        reset();
        CHECK(create_ok() == NXACCT_OK);
        if (bad == 0) g_bak_exists = 0;
        if (bad == 1) g_bak[g_bak_len / 2] ^= 1;
        if (bad == 2) {
            char keep[sizeof(g_file)];
            size_t n = g_file_len;
            memcpy(keep, g_file, sizeof(keep));
            g_file_exists = g_bak_exists = 0;
            CHECK(nxacct_create_first("old", "Old", "Gx7-paris-Lime", 14, "", fake_entropy) == NXACCT_OK);
            memcpy(g_file, keep, sizeof(keep));
            g_file_len = n;
            CHECK(!same_copies());
            CHECK(nxacct_verify("old", "Gx7-paris-Lime", 14) == NXACCT_ERR_DENIED);
        }
        g_writes = 0;
        CHECK(nxacct_verify("testuser", PW, strlen(PW)) == NXACCT_OK && !nxacct_using_backup());
        CHECK(nxacct_sync_copies() == NXACCT_OK && same_copies() && g_writes == 0);
    }

    /* No good copy: every call fails and nothing is written. */
    static const int want[3][3] = {     /* [main][backup]: missing, damaged, unreadable */
        { NXACCT_ERR_NOT_FOUND, NXACCT_ERR_CORRUPT, NXACCT_ERR_IO },
        { NXACCT_ERR_CORRUPT,   NXACCT_ERR_CORRUPT, NXACCT_ERR_CORRUPT },
        { NXACCT_ERR_IO,        NXACCT_ERR_IO,      NXACCT_ERR_IO },
    };
    for (int m = 0; m < 3; m++) for (int b = 0; b < 3; b++) {
        reset();
        CHECK(create_ok() == NXACCT_OK);
        if (m == 0) g_file_exists = 0;
        if (m == 1) g_file[g_file_len / 2] ^= 1;
        if (m == 2) g_read_error = 1;
        if (b == 0) g_bak_exists = 0;
        if (b == 1) g_bak[g_bak_len / 2] ^= 1;
        if (b == 2) g_bak_read_error = 1;
        g_writes = g_bak_writes = 0;
        CHECK(nxacct_list(info, NXACCT_MAX, &count) == want[m][b] && count == 0);
        CHECK(nxacct_verify("testuser", PW, strlen(PW)) == want[m][b]);
        CHECK(nxacct_sync_copies() != NXACCT_OK);
        /* Only a computer with neither file may make a first account. */
        if (m || b) CHECK(create_ok() == want[m][b]);
        CHECK(g_writes == 0 && g_bak_writes == 0);
    }

    /* The backup must pass the same rules, not only its checksum. */
    reset();
    CHECK(create_ok() == NXACCT_OK);
    edit("iterations = 600000", "iterations = 1000"); resign();
    memcpy(g_bak, g_file, sizeof(g_bak));
    g_bak_len = g_file_len;
    g_file_exists = 0;
    CHECK(nxacct_verify("testuser", PW, strlen(PW)) == NXACCT_ERR_CORRUPT);

    /* No room for the backup: the account is made all the same, and logged. */
    reset();
    g_bak_write_fails = 1;
    CHECK(create_ok() == NXACCT_OK && !g_bak_exists && strstr(g_log, "no backup copy yet"));
    CHECK(strstr(g_log, PW) == NULL);
}

static void test_messages(void) {
    printf("[messages]\n");
    for (int s = 0; s >= -10; s--) {
        CHECK(nxacct_status_str(s) != NULL);
        CHECK(nxacct_status_message(s) != NULL && nxacct_status_message(s)[0] != '\0');
    }
}

int main(void) {
    test_names();
    test_create_and_verify();
    test_create_refusals();
    test_failures();
    test_hostile_files();
    test_backup();
    test_messages();
    printf("%d checks, %d failed\n", g_checks, g_failed);
    printf("RESULT: %s\n", g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
