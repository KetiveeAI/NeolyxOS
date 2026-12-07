/*
 * Host test: per-app policy store (desktop/lib/nxpolicy.c) and password
 * rules (desktop/lib/nxpassword.c).
 *
 * The platform seam (nxsec_platform.h) is implemented in memory here, so
 * load/save failures can be forced.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "nxpolicy.h"
#include "nxpassword.h"
#include "nxsec_platform.h"

static int g_checks, g_failed;

#define CHECK(cond) do {                                                      \
    g_checks++;                                                               \
    if (!(cond)) { g_failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

/* ---- in-memory platform ---- */

static char     g_file[NXPOLICY_FILE_MAX * 2];
static size_t   g_file_len;
static int      g_file_exists;
static int      g_write_fails;
static int      g_read_error;
static int      g_writes;
static uint64_t g_now = 1000;
static char     g_lastlog[512];
static int      g_logs;

int nxsec_file_read(const char *path, void *buf, size_t cap, size_t *len) {
    (void)path;
    *len = 0;
    if (g_read_error) return NXSEC_IO_ERROR;
    if (!g_file_exists) return NXSEC_IO_NOT_FOUND;
    if (g_file_len > cap) return NXSEC_IO_TOO_LARGE;
    memcpy(buf, g_file, g_file_len);
    *len = g_file_len;
    return NXSEC_IO_OK;
}

int nxsec_file_write(const char *path, const void *buf, size_t len) {
    (void)path;
    g_writes++;
    if (g_write_fails) return NXSEC_IO_ERROR;
    if (len >= sizeof(g_file)) return NXSEC_IO_ERROR;
    memcpy(g_file, buf, len);
    g_file[len] = '\0';                     /* so strstr sees only this content */
    g_file_len = len;
    g_file_exists = 1;
    return NXSEC_IO_OK;
}

void nxsec_log(const char *line) {
    g_logs++;
    snprintf(g_lastlog, sizeof(g_lastlog), "%s", line);
}

uint64_t nxsec_uptime_ms(void) { return g_now; }

static void set_file(const char *text) {
    g_file_len = strlen(text);
    memcpy(g_file, text, g_file_len);
    g_file_exists = 1;
}

/* Builds a valid file from a rule block by appending the right checksum. */
static uint32_t crc32_ref(const char *p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= (uint8_t)p[i];
        for (int k = 0; k < 8; k++) c = (c & 1u) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
    }
    return c ^ 0xFFFFFFFFu;
}

static void set_file_sum(const char *body) {
    static char tmp[NXPOLICY_FILE_MAX * 2];
    size_t n = strlen(body);
    memcpy(tmp, body, n);
    n += (size_t)snprintf(tmp + n, sizeof(tmp) - n, "checksum crc32 %08x\n", crc32_ref(body, strlen(body)));
    memcpy(g_file, tmp, n);
    g_file_len = n;
    g_file_exists = 1;
}

static void fresh(void) {
    nxpolicy_reset_store();
    g_file_exists = 0;
    g_file_len = 0;
    g_write_fails = 0;
    g_writes = 0;
    nxpolicy_register("view:System Settings", "System Settings", NXPOLICY_CLASS_SYSTEM_VIEW);
    nxpolicy_register("/apps/Calculator", "Calculator", NXPOLICY_CLASS_BUILTIN_APP);
    nxpolicy_register("/apps/Path", "Files", NXPOLICY_CLASS_BUILTIN_APP);
}

/* ---- policy tests ---- */

static void test_ids(void) {
    CHECK(nxpolicy_id_valid("/apps/Calculator"));
    CHECK(nxpolicy_id_valid("/Applications/My App.app/main"));
    CHECK(nxpolicy_id_valid("view:Notes"));
    CHECK(!nxpolicy_id_valid(NULL));
    CHECK(!nxpolicy_id_valid(""));
    CHECK(!nxpolicy_id_valid("/"));
    CHECK(!nxpolicy_id_valid("/apps/"));
    CHECK(!nxpolicy_id_valid("/apps//x"));
    CHECK(!nxpolicy_id_valid("/apps/../System/x"));
    CHECK(!nxpolicy_id_valid("/apps/./x"));
    CHECK(!nxpolicy_id_valid("/apps/x\n"));
    CHECK(!nxpolicy_id_valid("/apps/ x"));
    CHECK(!nxpolicy_id_valid("apps/x"));
    CHECK(!nxpolicy_id_valid("view:"));
    CHECK(!nxpolicy_id_valid("view: x"));
    CHECK(!nxpolicy_id_valid("view:a/b"));
    char longid[NXPOLICY_ID_MAX + 8];
    longid[0] = '/';
    memset(longid + 1, 'a', sizeof(longid) - 2);
    longid[sizeof(longid) - 1] = '\0';
    CHECK(!nxpolicy_id_valid(longid));
    longid[NXPOLICY_ID_MAX - 1] = '\0';                 /* exactly ID_MAX - 1 chars */
    CHECK(nxpolicy_id_valid(longid));
}

static void test_defaults(void) {
    fresh();
    CHECK(nxpolicy_load() == NXPOLICY_NO_FILE);
    /* system views: always allowed */
    for (int k = 0; k < NXPERM_COUNT; k++)
        CHECK(nxpolicy_query("view:System Settings", (nxpolicy_perm_t)k) == NXPOLICY_ALLOW);
    CHECK(nxpolicy_query("/apps/Calculator", NXPERM_NETWORK) == NXPOLICY_ASK);
    CHECK(nxpolicy_query("/apps/Calculator", NXPERM_SHELL_OPEN) == NXPOLICY_ALLOW);
    /* unknown and malformed ids get third-party defaults */
    CHECK(nxpolicy_query("/apps/Unknown", NXPERM_FILES) == NXPOLICY_ASK);
    CHECK(nxpolicy_query(NULL, NXPERM_BACKGROUND) == NXPOLICY_ASK);
    CHECK(nxpolicy_query("garbage", NXPERM_AUDIO_OUT) == NXPOLICY_ALLOW);
    CHECK(nxpolicy_query("/apps/Calculator", (nxpolicy_perm_t)NXPERM_COUNT) == NXPOLICY_DENY);
    CHECK(nxpolicy_query("/apps/Calculator", (nxpolicy_perm_t)-1) == NXPOLICY_DENY);
    CHECK(nxpolicy_default((nxpolicy_class_t)7, NXPERM_FILES) == NXPOLICY_DENY);
    /* names */
    CHECK(strcmp(nxpolicy_perm_key(NXPERM_SHELL_OPEN), "shell-open") == 0);
    CHECK(nxpolicy_perm_key(NXPERM_COUNT) == NULL);
    CHECK(nxpolicy_perm_title((nxpolicy_perm_t)-3) == NULL);
    CHECK(strcmp(nxpolicy_state_key(NXPOLICY_DENY), "deny") == 0);
    CHECK(nxpolicy_state_key((nxpolicy_state_t)3) == NULL);
    /* enforcement owners */
    CHECK(nxpolicy_enforcer(NXPERM_SHELL_OPEN) == NXPOLICY_ENFORCER_DESKTOP);
    CHECK(nxpolicy_enforcer(NXPERM_BUS_TALK) == NXPOLICY_ENFORCER_NONE);
    nxpolicy_bus_attached(1);
    CHECK(nxpolicy_enforcer(NXPERM_BUS_TALK) == NXPOLICY_ENFORCER_BUS);
    CHECK(nxpolicy_enforcer(NXPERM_CAMERA) == NXPOLICY_ENFORCER_NONE);
}

static void test_set_save_roundtrip(void) {
    fresh();
    (void)nxpolicy_load();
    CHECK(nxpolicy_set("/apps/Calculator", NXPERM_SHELL_OPEN, NXPOLICY_DENY) == NXPOLICY_OK);
    CHECK(g_writes == 1);
    CHECK(strstr(g_lastlog, "/apps/Calculator shell-open: allow -> deny") != NULL);
    CHECK(nxpolicy_query("/apps/Calculator", NXPERM_SHELL_OPEN) == NXPOLICY_DENY);
    /* same state again: no write */
    CHECK(nxpolicy_set("/apps/Calculator", NXPERM_SHELL_OPEN, NXPOLICY_DENY) == NXPOLICY_OK);
    CHECK(g_writes == 1);
    /* a third-party app not registered yet */
    CHECK(nxpolicy_set("/Applications/Game.app/game", NXPERM_NETWORK, NXPOLICY_ALLOW) == NXPOLICY_OK);
    /* system views cannot be restricted; unknown views refused */
    CHECK(nxpolicy_set("view:System Settings", NXPERM_FILES, NXPOLICY_DENY) == NXPOLICY_ERR_FIXED);
    CHECK(nxpolicy_set("view:Imaginary", NXPERM_FILES, NXPOLICY_DENY) == NXPOLICY_ERR_ARG);
    CHECK(nxpolicy_set("/apps/Calculator", NXPERM_COUNT, NXPOLICY_DENY) == NXPOLICY_ERR_ARG);
    CHECK(nxpolicy_set("/apps/Calculator", NXPERM_FILES, (nxpolicy_state_t)9) == NXPOLICY_ERR_ARG);
    CHECK(nxpolicy_set("../x", NXPERM_FILES, NXPOLICY_DENY) == NXPOLICY_ERR_ARG);
    CHECK(strstr(g_file, "rule shell-open deny /apps/Calculator\n") != NULL);
    CHECK(strstr(g_file, "rule network allow /Applications/Game.app/game\n") != NULL);
    CHECK(strstr(g_file, "checksum crc32 ") != NULL);

    /* reload from the saved file into a fresh store */
    nxpolicy_reset_store();
    nxpolicy_register("/apps/Calculator", "Calculator", NXPOLICY_CLASS_BUILTIN_APP);
    CHECK(nxpolicy_load() == NXPOLICY_OK);
    CHECK(nxpolicy_query("/apps/Calculator", NXPERM_SHELL_OPEN) == NXPOLICY_DENY);
    CHECK(nxpolicy_query("/Applications/Game.app/game", NXPERM_NETWORK) == NXPOLICY_ALLOW);
    CHECK(nxpolicy_app_count() == 2);
    nxpolicy_app_info_t info;
    CHECK(nxpolicy_app_at(0, &info) == NXPOLICY_OK && strcmp(info.id, "/apps/Calculator") == 0 && info.registered);
    CHECK(nxpolicy_app_at(1, &info) == NXPOLICY_OK && strcmp(info.id, "/Applications/Game.app/game") == 0 &&
          !info.registered && info.overrides == 1 && info.cls == NXPOLICY_CLASS_THIRD_PARTY);
    CHECK(nxpolicy_app_at(2, &info) == NXPOLICY_ERR_ARG);
    CHECK(nxpolicy_app_at(-1, &info) == NXPOLICY_ERR_ARG);
    CHECK(nxpolicy_app_at(0, NULL) == NXPOLICY_ERR_ARG);

    /* back to the default removes the override; an unregistered app then disappears */
    CHECK(nxpolicy_set("/Applications/Game.app/game", NXPERM_NETWORK, NXPOLICY_ASK) == NXPOLICY_OK);
    CHECK(nxpolicy_app_count() == 1);
    CHECK(strstr(g_file, "Game.app") == NULL);
    CHECK(nxpolicy_reset_app("/apps/Calculator") == NXPOLICY_OK);
    CHECK(nxpolicy_query("/apps/Calculator", NXPERM_SHELL_OPEN) == NXPOLICY_ALLOW);
    CHECK(strstr(g_file, "rule ") == NULL);
}

static void test_save_failure(void) {
    fresh();
    (void)nxpolicy_load();
    g_write_fails = 1;
    CHECK(nxpolicy_set("/apps/Path", NXPERM_FILES, NXPOLICY_DENY) == NXPOLICY_ERR_IO);
    /* the change still applies for this session */
    CHECK(nxpolicy_query("/apps/Path", NXPERM_FILES) == NXPOLICY_DENY);
    CHECK(strstr(g_lastlog, "save failed") != NULL);
}

/* An existing file that cannot be read is never overwritten. */
static void test_unreadable_file_kept(void) {
    fresh();
    CHECK(nxpolicy_set("/apps/Path", NXPERM_FILES, NXPOLICY_DENY) == NXPOLICY_OK);
    char before[sizeof(g_file)];
    memcpy(before, g_file, sizeof(before));
    size_t before_len = g_file_len;
    g_read_error = 1;
    CHECK(nxpolicy_load() == NXPOLICY_ERR_IO);
    g_read_error = 0;
    int writes = g_writes;
    CHECK(nxpolicy_set("/apps/Path", NXPERM_NETWORK, NXPOLICY_DENY) == NXPOLICY_ERR_IO);
    CHECK(g_writes == writes);
    CHECK(g_file_len == before_len && memcmp(g_file, before, before_len) == 0);
    /* a later successful load lifts the block */
    CHECK(nxpolicy_load() == NXPOLICY_OK);
    CHECK(nxpolicy_set("/apps/Path", NXPERM_NETWORK, NXPOLICY_DENY) == NXPOLICY_OK);
    CHECK(g_writes == writes + 1);
}

static void expect_rejected(const char *text, int want_rc, int with_sum) {
    fresh();
    (void)nxpolicy_set("/apps/Calculator", NXPERM_NETWORK, NXPOLICY_DENY);   /* writes a file... */
    if (with_sum) set_file_sum(text); else set_file(text);                    /* ...then replace it */
    int rc = nxpolicy_load();
    CHECK(rc == want_rc);
    if (rc != want_rc) printf("    text: %s    rc %d want %d\n", text, rc, want_rc);
    /* a rejected file leaves every app on its defaults */
    CHECK(nxpolicy_query("/apps/Calculator", NXPERM_NETWORK) == NXPOLICY_ASK);
}

static void test_hostile_files(void) {
    expect_rejected("", NXPOLICY_ERR_FORMAT, 0);
    expect_rejected("nxpolicy 1\nrule network deny /apps/Calculator\n", NXPOLICY_ERR_CHECKSUM, 0);
    expect_rejected("nxpolicy 1\nrule network deny /apps/Calculator\nchecksum crc32 00000000\n",
                    NXPOLICY_ERR_CHECKSUM, 0);
    expect_rejected("nxpolicy 1\nrule network deny /apps/Calculator", NXPOLICY_ERR_CHECKSUM, 0);
    expect_rejected("nxpolicy 2\n", NXPOLICY_ERR_VERSION, 1);
    expect_rejected("nxpolicy x\n", NXPOLICY_ERR_FORMAT, 1);
    expect_rejected("nxpolicy 1 extra\n", NXPOLICY_ERR_FORMAT, 1);
    expect_rejected("rule network deny /apps/Calculator\n", NXPOLICY_ERR_FORMAT, 1);
    expect_rejected("nxpolicy 1\nrule network maybe /apps/Calculator\n", NXPOLICY_ERR_FORMAT, 1);
    expect_rejected("nxpolicy 1\nrule network deny ../etc\n", NXPOLICY_ERR_FORMAT, 1);
    expect_rejected("nxpolicy 1\nrule network deny  /apps/Calculator\n", NXPOLICY_ERR_FORMAT, 1);
    expect_rejected("nxpolicy 1\nrule network deny\n", NXPOLICY_ERR_FORMAT, 1);
    expect_rejected("nxpolicy 1\nrule network deny /apps/Calculator\nrule network allow /apps/Calculator\n",
                    NXPOLICY_ERR_FORMAT, 1);
    expect_rejected("nxpolicy 1\nrule files deny view:System Settings\n", NXPOLICY_ERR_FORMAT, 1);
    expect_rejected("nxpolicy 1\nrule files deny /apps/Calc\tx\n", NXPOLICY_ERR_FORMAT, 1);
    expect_rejected("nxpolicy 1\nrule files deny /apps/Calc\xff\n", NXPOLICY_ERR_FORMAT, 1);

    /* data after the checksum */
    fresh();
    set_file_sum("nxpolicy 1\n");
    memcpy(g_file + g_file_len, "rule network allow /apps/x\n", 27);
    g_file_len += 27;
    CHECK(nxpolicy_load() == NXPOLICY_ERR_FORMAT);

    /* a line over the limit */
    {
        char body[512];
        int n = snprintf(body, sizeof(body), "nxpolicy 1\nrule files deny /");
        while (n < (int)sizeof(body) - 3) body[n++] = 'a';
        body[n++] = '\n';
        body[n] = '\0';
        expect_rejected(body, NXPOLICY_ERR_FORMAT, 1);
    }
    /* too many apps */
    {
        static char body[NXPOLICY_FILE_MAX];
        int n = snprintf(body, sizeof(body), "nxpolicy 1\n");
        for (int i = 0; i < NXPOLICY_MAX_APPS + 1; i++)
            n += snprintf(body + n, sizeof(body) - (size_t)n, "rule network allow /apps/a%d\n", i);
        expect_rejected(body, NXPOLICY_ERR_FORMAT, 1);
    }
    /* larger than the limit */
    fresh();
    g_file_exists = 1;
    g_file_len = NXPOLICY_FILE_MAX + 10;
    memset(g_file, 'a', g_file_len);
    CHECK(nxpolicy_load() == NXPOLICY_ERR_SIZE);

    /* tolerated: comments, blank lines, unknown line kinds, unknown permissions */
    fresh();
    set_file_sum("# hello\n\nnxpolicy 1\nfuture thing here\nrule teleport deny /apps/Calculator\n"
                 "rule network deny /apps/Calculator\n");
    CHECK(nxpolicy_load() == NXPOLICY_OK);
    CHECK(nxpolicy_query("/apps/Calculator", NXPERM_NETWORK) == NXPOLICY_DENY);
    /* a stored value equal to the default is not an override */
    fresh();
    set_file_sum("nxpolicy 1\nrule network ask /apps/Calculator\n");
    CHECK(nxpolicy_load() == NXPOLICY_OK);
    nxpolicy_app_info_t info;
    CHECK(nxpolicy_app_at(1, &info) == NXPOLICY_OK && info.overrides == 0);
}

static void test_system_view_rule_before_register(void) {
    /* A file loaded before a view registers cannot restrict it. */
    nxpolicy_reset_store();
    set_file_sum("nxpolicy 1\nrule files deny /apps/Calculator\n");
    CHECK(nxpolicy_load() == NXPOLICY_OK);
    CHECK(nxpolicy_register("/apps/Calculator", "Calculator", NXPOLICY_CLASS_BUILTIN_APP) == NXPOLICY_OK);
    CHECK(nxpolicy_query("/apps/Calculator", NXPERM_FILES) == NXPOLICY_DENY);   /* kept on register */
    CHECK(nxpolicy_register("bad id", "x", NXPOLICY_CLASS_BUILTIN_APP) == NXPOLICY_ERR_ARG);
    CHECK(nxpolicy_register("/apps/x", "x", (nxpolicy_class_t)5) == NXPOLICY_ERR_ARG);
}

static void test_denials(void) {
    fresh();
    (void)nxpolicy_load();
    CHECK(nxpolicy_check("/apps/Calculator", NXPERM_SHELL_OPEN) == 1);
    CHECK(nxpolicy_denial_count() == 0);
    (void)nxpolicy_set("/apps/Calculator", NXPERM_SHELL_OPEN, NXPOLICY_DENY);
    g_now = 5000;
    CHECK(nxpolicy_check("/apps/Calculator", NXPERM_SHELL_OPEN) == 0);
    CHECK(nxpolicy_denial_count() == 1);
    /* repeats collapse into one entry */
    for (int i = 0; i < 9; i++) CHECK(nxpolicy_check("/apps/Calculator", NXPERM_SHELL_OPEN) == 0);
    CHECK(nxpolicy_denial_count() == 1);
    nxpolicy_denial_t d;
    CHECK(nxpolicy_denial_at(0, &d) == NXPOLICY_OK && d.count == 10 && d.state == NXPOLICY_DENY &&
          d.perm == NXPERM_SHELL_OPEN && d.uptime_ms == 5000);
    /* ask refuses (no prompt yet); unknown callers are recorded as such */
    CHECK(nxpolicy_check(NULL, NXPERM_FILES) == 0);
    CHECK(nxpolicy_denial_at(0, &d) == NXPOLICY_OK && strcmp(d.id, "(unknown app)") == 0 &&
          d.state == NXPOLICY_ASK);
    CHECK(nxpolicy_check("/apps/Calculator", NXPERM_COUNT) == 0);
    /* ring keeps the newest NXPOLICY_DENIALS */
    for (int i = 0; i < NXPOLICY_DENIALS + 5; i++) {
        char id[32];
        snprintf(id, sizeof(id), "/apps/t%d", i);
        CHECK(nxpolicy_check(id, NXPERM_FILES) == 0);
    }
    CHECK(nxpolicy_denial_count() == NXPOLICY_DENIALS);
    char want[32];
    snprintf(want, sizeof(want), "/apps/t%d", NXPOLICY_DENIALS + 4);
    CHECK(nxpolicy_denial_at(0, &d) == NXPOLICY_OK && strcmp(d.id, want) == 0);
    CHECK(nxpolicy_denial_at(NXPOLICY_DENIALS, &d) == NXPOLICY_ERR_ARG);
    nxpolicy_clear_denials();
    CHECK(nxpolicy_denial_count() == 0);
}

static void test_table_full(void) {
    fresh();
    (void)nxpolicy_load();
    int ok = 0, full = 0;
    for (int i = 0; i < NXPOLICY_MAX_APPS + 4; i++) {
        char id[32];
        snprintf(id, sizeof(id), "/apps/f%d", i);
        int rc = nxpolicy_set(id, NXPERM_NETWORK, NXPOLICY_DENY);
        if (rc == NXPOLICY_OK) ok++;
        else if (rc == NXPOLICY_ERR_FULL) full++;
    }
    CHECK(ok == NXPOLICY_MAX_APPS - 3);       /* three slots taken by fresh() */
    CHECK(full == 7);
    /* the file written still loads */
    nxpolicy_reset_store();
    CHECK(nxpolicy_load() == NXPOLICY_OK);
    CHECK(nxpolicy_app_count() == NXPOLICY_MAX_APPS - 3);
}

static void test_serialize_args(void) {
    char small[16];
    size_t len;
    CHECK(nxpolicy_serialize(small, sizeof(small), &len) == NXPOLICY_ERR_ARG);
    CHECK(nxpolicy_serialize(NULL, 100, &len) == NXPOLICY_ERR_ARG);
    CHECK(nxpolicy_parse(NULL, 4) == NXPOLICY_ERR_ARG);
}

/* ---- password tests ---- */

static uint32_t g_rng = 12345;
static int test_entropy(uint8_t *out, size_t n) {
    for (size_t i = 0; i < n; i++) {
        g_rng = g_rng * 1103515245u + 12345u;
        out[i] = (uint8_t)(g_rng >> 16);
    }
    return 0;
}
static int broken_entropy(uint8_t *out, size_t n) { (void)out; (void)n; return -1; }
static int stuck_entropy(uint8_t *out, size_t n) { memset(out, 0xFF, n); return 0; }

static void test_password_strength(void) {
    CHECK(nxpw_strength("short", 5, NULL, NULL) == 0);
    CHECK(nxpw_strength(NULL, 9, NULL, NULL) == 0);
    CHECK(nxpw_strength("Horse4Battery", 13, NULL, NULL) >= 2);
    CHECK(nxpw_strength("PassWord123", 11, NULL, NULL) == 1);   /* common, any case */
    CHECK(nxpw_strength("password", 8, NULL, NULL) == 1);
    CHECK(nxpw_is_common("PASSWORD", 8));
    CHECK(!nxpw_is_common("password!", 9));
    CHECK(nxpw_strength("aaaaaaaaaaaaaaaaaaaaaaa", 23, NULL, NULL) == 1);
    CHECK(nxpw_strength("Tr7#kLm2pQ9z!x", 14, NULL, NULL) == 4);
    CHECK(nxpw_strength("Tr7#annaLm2pQ9z", 15, "anna", NULL) == 1);
    CHECK(nxpw_strength("Tr7#SmithLm2pQ9z", 16, NULL, "Jo Smith") == 1);
    CHECK(nxpw_strength("Tr7#JoLm2pQ9zX", 14, NULL, "Jo Smith") == 4);   /* 2-letter parts ignored */
    CHECK(strcmp(nxpw_strength_label(4), "Strong") == 0);
    CHECK(strcmp(nxpw_strength_label(-2), "Too short") == 0);
    CHECK(strcmp(nxpw_strength_label(99), "Strong") == 0);
}

static void test_password_policy(void) {
    nxpw_policy_t p;
    nxpw_policy_defaults(&p);
    CHECK(nxpw_policy_set(&p) == 0);
    CHECK(nxpw_policy_check("", 0, NULL, NULL) != NULL);
    CHECK(nxpw_policy_check("abc", 3, NULL, NULL) != NULL);
    CHECK(nxpw_policy_check("password", 8, NULL, NULL) != NULL);
    CHECK(nxpw_policy_check("Good4Horse!", 11, NULL, NULL) == NULL);
    CHECK(nxpw_policy_check("Good4Horse\x01", 11, NULL, NULL) != NULL);
    p.min_length = 12;
    CHECK(nxpw_policy_set(&p) == 0);
    CHECK(strcmp(nxpw_policy_check("Good4Horse!", 11, NULL, NULL), "Use at least 12 characters.") == 0);
    /* out-of-range fields change nothing */
    nxpw_policy_t bad = p;
    bad.min_length = 6;
    CHECK(nxpw_policy_set(&bad) == -1);
    bad = p; bad.min_length = 11;
    CHECK(nxpw_policy_set(&bad) == -1);
    bad = p; bad.max_failed_attempts = 2;
    CHECK(nxpw_policy_set(&bad) == -1);
    bad = p; bad.auto_lock_minutes = 61;
    CHECK(nxpw_policy_set(&bad) == -1);
    bad = p; bad.require_mixed = 2;
    CHECK(nxpw_policy_set(&bad) == -1);
    CHECK(nxpw_policy_set(NULL) == -1);
    CHECK(nxpw_policy()->min_length == 12);
    /* the common-password and mix rules cannot be switched off */
    bad = p; bad.reject_common = 0;
    CHECK(nxpw_policy_set(&bad) == -1);
    bad = p; bad.require_mixed = 0;
    CHECK(nxpw_policy_set(&bad) == -1);
    p.min_length = 8;
    CHECK(nxpw_policy_set(&p) == 0);
    CHECK(nxpw_policy_check("password", 8, NULL, NULL) != NULL);
    nxpw_policy_defaults(&p);
    CHECK(nxpw_policy_set(&p) == 0);
}

static void test_generator(void) {
    char out[NXPW_GEN_MAX_LEN + 1];
    int counts[128] = { 0 };
    for (int round = 0; round < 2000; round++) {
        CHECK(nxpw_generate(out, sizeof(out), 16, NXPW_GEN_ALL, test_entropy) == 0);
        CHECK(strlen(out) == 16);
        int lo = 0, up = 0, dg = 0, sy = 0;
        for (int i = 0; i < 16; i++) {
            char ch = out[i];
            counts[(unsigned char)ch & 127]++;
            if (ch >= 'a' && ch <= 'z') lo = 1;
            else if (ch >= 'A' && ch <= 'Z') up = 1;
            else if (ch >= '0' && ch <= '9') dg = 1;
            else { sy = 1; CHECK(strchr(nxpw_symbols(), ch) != NULL); }
        }
        if (!(lo && up && dg && sy)) { CHECK(0); break; }
    }
    /* every alphabet character shows up; none is wildly over-represented */
    int used = 0, maxc = 0;
    for (int i = 0; i < 128; i++) { if (counts[i]) used++; if (counts[i] > maxc) maxc = counts[i]; }
    CHECK(used == 26 + 26 + 10 + (int)strlen(nxpw_symbols()));
    CHECK(maxc < 2000 * 16 / used * 2);
    CHECK(nxpw_generate(out, sizeof(out), 8, NXPW_GEN_DIGITS, test_entropy) == 0 && strspn(out, "0123456789") == 8);
    CHECK(nxpw_generate(out, sizeof(out), 7, NXPW_GEN_ALL, test_entropy) == -1);
    CHECK(nxpw_generate(out, sizeof(out), 65, NXPW_GEN_ALL, test_entropy) == -1);
    CHECK(nxpw_generate(out, 10, 16, NXPW_GEN_ALL, test_entropy) == -1);
    CHECK(nxpw_generate(out, sizeof(out), 16, 0, test_entropy) == -1);
    CHECK(nxpw_generate(out, sizeof(out), 16, NXPW_GEN_ALL, NULL) == -1);
    CHECK(nxpw_generate(NULL, 0, 16, NXPW_GEN_ALL, test_entropy) == -1);
    memset(out, 'x', sizeof(out));
    CHECK(nxpw_generate(out, sizeof(out), 16, NXPW_GEN_ALL, broken_entropy) == -2);
    CHECK(out[0] == '\0' && out[15] == '\0');
    CHECK(nxpw_generate(out, sizeof(out), 16, NXPW_GEN_ALL, stuck_entropy) == -2);
    CHECK(out[0] == '\0');
    unsigned char w[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    nxpw_wipe(w, sizeof(w));
    CHECK(w[0] == 0 && w[7] == 0);
    nxpw_wipe(NULL, 4);
}

int main(void) {
    printf("[nxsec_test] policy store and password rules\n");
    test_ids();
    test_defaults();
    test_set_save_roundtrip();
    test_save_failure();
    test_unreadable_file_kept();
    test_hostile_files();
    test_system_view_rule_before_register();
    test_denials();
    test_table_full();
    test_serialize_args();
    test_password_strength();
    test_password_policy();
    test_generator();
    printf("nxsec_test: %d checks, %d failed -> %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    printf("RESULT: %s\n", g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
