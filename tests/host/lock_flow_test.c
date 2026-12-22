/*
 * Host test: lock screen and sign-in flow (desktop/shell/lock_flow.c) on the
 * real account store code (desktop/lib/nxaccount.c, PBKDF2 included).
 *
 * The platform seam (nxsec_platform.h) is in memory, so the store can go
 * missing, unreadable or corrupt at any point. The clock is a counter, so
 * the waits are checked without waiting.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>
#include <string.h>

#include "lock_flow.h"
#include "nxpassword.h"
#include "nxsec_platform.h"

static int g_checks, g_failed;

#define CHECK(cond) do {                                                      \
    g_checks++;                                                               \
    if (!(cond)) { g_failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

/* ---- in-memory platform ---- */

static char   g_file[NXACCT_FILE_MAX * 2];
static size_t g_file_len;
static int    g_exists, g_read_error;
static char   g_bak[NXACCT_FILE_MAX * 2];       /* the backup copy */
static size_t g_bak_len;
static int    g_bak_exists;
static char   g_log[65536];

int nxsec_file_read(const char *path, void *buf, size_t cap, size_t *len) {
    *len = 0;
    if (strcmp(path, NXACCT_BACKUP_PATH) == 0 && g_bak_exists && g_bak_len <= cap) {
        memcpy(buf, g_bak, g_bak_len);
        *len = g_bak_len;
        return NXSEC_IO_OK;
    }
    if (strcmp(path, NXACCT_PATH) != 0 || !g_exists) return NXSEC_IO_NOT_FOUND;
    if (g_read_error) return NXSEC_IO_ERROR;
    if (g_file_len > cap) return NXSEC_IO_TOO_LARGE;
    memcpy(buf, g_file, g_file_len);
    *len = g_file_len;
    return NXSEC_IO_OK;
}
int nxsec_file_write(const char *path, const void *buf, size_t len) {
    if (len >= sizeof(g_file)) return NXSEC_IO_ERROR;
    if (strcmp(path, NXACCT_BACKUP_PATH) == 0) {
        memcpy(g_bak, buf, len);
        g_bak_len = len;
        g_bak_exists = 1;
        return NXSEC_IO_OK;
    }
    memcpy(g_file, buf, len);
    g_file[len] = '\0';
    g_file_len = len;
    g_exists = 1;
    return NXSEC_IO_OK;
}
void nxsec_log(const char *line) {
    size_t n = strlen(g_log);
    snprintf(g_log + n, sizeof(g_log) - n, "%s\n", line);
}
uint64_t nxsec_uptime_ms(void) { return 1000; }

static int entropy(uint8_t *out, size_t n) {
    for (size_t i = 0; i < n; i++) out[i] = (uint8_t)(0x5A + i * 7);
    return 0;
}

/* Every look at the clock is one ms later. */
static uint64_t g_now;
static uint64_t tick(void) { return g_now++; }

static const char *PW = "Neolyx-Beta7";

static void make_account(const char *pw) {
    g_exists = g_read_error = g_bak_exists = 0;
    g_file_len = 0;
    nxpw_policy_t p;
    nxpw_policy_defaults(&p);
    nxpw_policy_set(&p);
    CHECK(nxacct_create_first("asha", "Asha", pw, strlen(pw), "the beta one", entropy) == NXACCT_OK);
}

static void type(lf_t *lf, const char *s) { while (*s) lf_char(lf, *s++); }

static int all_zero(const void *p, size_t n) {
    const unsigned char *b = p;
    for (size_t i = 0; i < n; i++) if (b[i]) return 0;
    return 1;
}

/* Run a started check to its end. Returns 1 if it unlocked. */
static int run(lf_t *lf) {
    int open = 0;
    for (long i = 0; lf->state == LF_CHECKING && i < 1000000; i++) open |= lf_poll(lf, tick, 8);
    CHECK(lf->state != LF_CHECKING);
    CHECK(open == (lf->state == LF_OPEN));
    CHECK(all_zero(lf->pw, sizeof(lf->pw)) && lf->pw_len == 0);
    return open;
}

static int attempt(lf_t *lf, const char *pw) {
    type(lf, pw);
    lf_submit(lf, g_now);
    CHECK(all_zero(lf->pw, sizeof(lf->pw)));    /* wiped before the check runs */
    return run(lf);
}

static void locked(lf_t *lf) {
    lf_init(lf);
    CHECK(lf_lock(lf) == 0);
}

/* ---- tests ---- */

static void test_passwords(void) {
    lf_t lf;
    make_account(PW);
    locked(&lf);
    CHECK(lf.state == LF_ENTRY && strcmp(lf.acct.name, "asha") == 0);

    static const char *const wrong[] = { "x", "neolyx-beta7", "Neolyx-Beta", "Neolyx-Beta77" };
    for (size_t i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
        CHECK(!attempt(&lf, wrong[i]));
        CHECK(lf.state == LF_ENTRY && lf.message_is_error);
    }
    CHECK(lf.failures == 4);
    CHECK(attempt(&lf, PW) && lf.failures == 0);

    /* empty: no check, no failure counted */
    CHECK(lf_lock(&lf) == 0);
    lf_submit(&lf, g_now);
    CHECK(lf.state == LF_ENTRY && lf.failures == 0 && lf.message);

    /* backspace and clear */
    type(&lf, "Neolyx-Beta7!");
    lf_backspace(&lf);
    CHECK(lf.pw[12] == '\0');
    lf_clear(&lf);
    CHECK(all_zero(lf.pw, sizeof(lf.pw)));
    lf_backspace(&lf);
    CHECK(lf.pw_len == 0);
    CHECK(attempt(&lf, PW));

    /* the password is in no log line and not in the file */
    CHECK(!strstr(g_log, PW) && !strstr(g_file, PW));
}

/* Everything Setup accepts can be typed, up to the maximum length. */
static void test_charset_and_length(void) {
    lf_t lf;
    char pw[NXACCT_PASSWORD_MAX + 1];
    for (int first = 0x20; first <= 0x7E; first += NXACCT_PASSWORD_MAX) {
        for (int i = 0; i < NXACCT_PASSWORD_MAX; i++) pw[i] = (char)(0x20 + (first - 0x20 + i) % 95);
        pw[NXACCT_PASSWORD_MAX] = '\0';
        make_account(pw);
        locked(&lf);
        type(&lf, pw);
        CHECK(lf.pw_len == NXACCT_PASSWORD_MAX);
        lf_char(&lf, 'x');                      /* one too many: ignored */
        CHECK(lf.pw_len == NXACCT_PASSWORD_MAX && lf.pw[NXACCT_PASSWORD_MAX] == '\0');
        lf_clear(&lf);
        CHECK(attempt(&lf, pw));
        /* one short is wrong */
        CHECK(lf_lock(&lf) == 0);
        char cut[sizeof(pw)];
        memcpy(cut, pw, sizeof(pw));
        cut[NXACCT_PASSWORD_MAX - 1] = '\0';
        CHECK(!attempt(&lf, cut));
    }
    /* control and non-ASCII bytes are not characters */
    lf_char(&lf, '\0'); lf_char(&lf, '\t'); lf_char(&lf, 0x7F); lf_char(&lf, (char)0xC3);
    CHECK(lf.pw_len == 0);
}

static void test_waits(void) {
    lf_t lf;
    make_account(PW);
    locked(&lf);
    int limit = nxpw_policy()->max_failed_attempts;
    CHECK(limit == 5);
    for (int i = 1; i < limit; i++) {
        CHECK(!attempt(&lf, "wrong") && lf.state == LF_ENTRY);
        CHECK((lf_hint(&lf) != 0) == (i >= LF_HINT_AFTER));
    }
    static const uint32_t secs[] = { 30, 60, 120, 240, 480, 900, 900 };
    for (size_t i = 0; i < sizeof(secs) / sizeof(secs[0]); i++) {
        CHECK(!attempt(&lf, "wrong"));
        CHECK(lf.state == LF_WAIT);
        CHECK(lf_wait_seconds(&lf, lf.wait_until - secs[i] * 1000u) == secs[i]);
        CHECK(lf_wait_seconds(&lf, g_now) + 1 >= secs[i]);

        /* the right password does not get past the wait; locking again neither */
        type(&lf, PW);
        CHECK(lf.pw_len == 0);
        lf_submit(&lf, g_now);
        CHECK(lf.state == LF_WAIT);
        CHECK(lf_lock(&lf) == 0 && lf.state == LF_WAIT);
        g_now = lf.wait_until - 1;
        CHECK(!lf_poll(&lf, tick, 8) && lf.state == LF_WAIT);
        CHECK(!lf_poll(&lf, tick, 8) && lf.state == LF_ENTRY);
    }
    CHECK(attempt(&lf, PW));
    CHECK(lf_lock(&lf) == 0 && lf.failures == 0 && !lf_hint(&lf));
}

/* A check yields to the desktop, and nothing typed meanwhile counts. */
static void test_checking(void) {
    lf_t lf;
    make_account(PW);
    locked(&lf);
    type(&lf, "wrong");
    lf_submit(&lf, g_now);
    CHECK(lf.state == LF_CHECKING);
    CHECK(lf_poll(&lf, tick, 8) == 0 && lf.state == LF_CHECKING);
    type(&lf, PW);
    lf_submit(&lf, g_now);
    CHECK(lf.state == LF_CHECKING && lf.pw_len == 0);
    CHECK(!run(&lf) && lf.failures == 1);
}

/* Missing, unreadable and corrupt stores never unlock without a good backup. */
static void test_bad_stores(void) {
    lf_t lf;
    for (int when = 0; when < 2; when++) {              /* before the lock; before the check */
        for (int bad = 0; bad < 4; bad++) {
            make_account(PW);
            lf_init(&lf);
            if (when) CHECK(lf_lock(&lf) == 0);
            else { CHECK(lf_lock(&lf) == 0); CHECK(attempt(&lf, PW)); }
            g_bak_exists = 0;
            char keep[sizeof(g_file)];
            size_t keep_len = g_file_len;
            memcpy(keep, g_file, sizeof(keep));
            int want = NXACCT_ERR_CORRUPT;
            switch (bad) {
            case 0: g_exists = 0; want = NXACCT_ERR_NOT_FOUND; break;
            case 1: g_read_error = 1; want = NXACCT_ERR_IO; break;
            case 2: g_file[g_file_len / 2] ^= 1; break;
            case 3: g_file_len = 0; break;
            }
            if (when) CHECK(!attempt(&lf, PW));
            else CHECK(lf_lock(&lf) == 0);
            CHECK(lf.state == LF_BLOCKED && lf.store_status == want && lf.message_is_error);

            /* typing and Try Again do not open it */
            type(&lf, PW);
            CHECK(lf.pw_len == 0);
            lf_submit(&lf, g_now);
            CHECK(lf.state == LF_BLOCKED);
            CHECK(!lf_poll(&lf, tick, 8) && lf.state == LF_BLOCKED);

            /* the store is back: Try Again asks for the password */
            memcpy(g_file, keep, sizeof(keep));
            g_file_len = keep_len;
            g_exists = 1;
            g_read_error = 0;
            lf_submit(&lf, g_now);
            CHECK(lf.state == LF_ENTRY);
            CHECK(!attempt(&lf, "wrong"));
            CHECK(attempt(&lf, PW));
        }
    }
    /* another account's file must not open this session */
    make_account(PW);
    locked(&lf);
    g_exists = g_bak_exists = 0;
    CHECK(nxacct_create_first("mallory", "M", "Other-Pass9", 11, "", entropy) == NXACCT_OK);
    CHECK(!attempt(&lf, "Other-Pass9"));
    CHECK(lf.state == LF_ENTRY && strcmp(lf.acct.name, "asha") == 0);

    /* no account at all: nothing could unlock it, so it does not lock */
    g_exists = g_bak_exists = 0;
    lf_init(&lf);
    CHECK(lf_lock(&lf) == -1 && lf.state == LF_OPEN);
}

/* A bad main file with a good backup: the password is still asked for, only
 * the right one opens, and it repairs the main file. */
static void test_backup(void) {
    lf_t lf;
    for (int when = 0; when < 3; when++) {      /* before the lock; before the check; at boot */
        for (int bad = 0; bad < 3; bad++) {
            make_account(PW);
            char keep[sizeof(g_file)];
            size_t keep_len = g_file_len;
            memcpy(keep, g_file, sizeof(keep));
            if (when == 1) locked(&lf);
            if (bad == 0) g_exists = 0;
            if (bad == 1) g_file[g_file_len / 2] ^= 1;
            if (bad == 2) g_read_error = 1;
            if (when == 0) locked(&lf);
            if (when == 2) {
                nxacct_info_t a;
                int n = 0, st = nxacct_list(&a, 1, &n);
                CHECK(lf_boot_decide(st, n, LF_MARKER_ACCOUNT) == LF_BOOT_SIGN_IN);
                lf_boot(&lf, LF_BOOT_SIGN_IN, &a, st);
            }
            CHECK(lf.state == LF_ENTRY && strcmp(lf.acct.name, "asha") == 0);
            if (when != 1) CHECK(lf.message && !lf.message_is_error);
            lf_submit(&lf, g_now);                      /* empty */
            CHECK(lf.state == LF_ENTRY);
            CHECK(!attempt(&lf, "wrong") && lf.failures == 1);
            /* a wrong password repairs nothing */
            CHECK(bad == 0 ? !g_exists : bad == 1 ? memcmp(g_file, keep, keep_len) != 0 : g_read_error);
            CHECK(attempt(&lf, PW));
            if (bad != 2) CHECK(g_exists && g_file_len == keep_len && memcmp(g_file, keep, keep_len) == 0);
        }
    }
    /* an account from before there was a backup gets one at the next unlock */
    make_account(PW);
    g_bak_exists = 0;
    locked(&lf);
    CHECK(!lf.message && !attempt(&lf, "wrong") && !g_bak_exists);
    CHECK(attempt(&lf, PW) && g_bak_exists && g_bak_len == g_file_len && memcmp(g_bak, g_file, g_bak_len) == 0);
}

static lf_marker_t marker(const char *s) { return lf_marker_parse(s, strlen(s)); }

static void test_boot(void) {
    CHECK(marker("[setup]\ndone = yes\n") == LF_MARKER_NO_ACCOUNT);
    CHECK(marker("") == LF_MARKER_NO_ACCOUNT);
    CHECK(marker("[account]\nname = asha\n") == LF_MARKER_ACCOUNT);
    CHECK(marker("[setup]\r\n[account]\r\nname = asha\r\n") == LF_MARKER_ACCOUNT);
    CHECK(marker("[account]\nname = asha") == LF_MARKER_ACCOUNT);
    CHECK(marker("[account]\nname = \n") == LF_MARKER_NO_ACCOUNT);
    CHECK(marker("[computer]\nname = desk\n") == LF_MARKER_NO_ACCOUNT);
    CHECK(lf_marker_parse(NULL, 5) == LF_MARKER_UNREADABLE);

    for (int m = LF_MARKER_MISSING; m <= LF_MARKER_UNREADABLE; m++) {
        CHECK(lf_boot_decide(NXACCT_OK, 1, m) == LF_BOOT_SIGN_IN);
        CHECK(lf_boot_decide(NXACCT_ERR_CORRUPT, 0, m) == LF_BOOT_BLOCKED);
        CHECK(lf_boot_decide(NXACCT_ERR_IO, 0, m) == LF_BOOT_BLOCKED);
        lf_boot_t none = m == LF_MARKER_MISSING ? LF_BOOT_SETUP
                       : m == LF_MARKER_NO_ACCOUNT ? LF_BOOT_DESKTOP : LF_BOOT_BLOCKED;
        CHECK(lf_boot_decide(NXACCT_ERR_NOT_FOUND, 0, m) == none);
        CHECK(lf_boot_decide(NXACCT_OK, 0, m) == none);
    }

    lf_t lf;
    nxacct_info_t a;
    int n = 0;
    make_account(PW);
    CHECK(nxacct_list(&a, 1, &n) == NXACCT_OK && n == 1);
    lf_boot(&lf, LF_BOOT_SIGN_IN, &a, NXACCT_OK);
    CHECK(lf.state == LF_ENTRY);
    CHECK(!attempt(&lf, "wrong"));
    CHECK(attempt(&lf, PW));
    lf_boot(&lf, LF_BOOT_SIGN_IN, NULL, NXACCT_OK);         /* a caller's mistake stays locked */
    CHECK(lf.state == LF_BLOCKED);
    lf_boot(&lf, LF_BOOT_BLOCKED, NULL, NXACCT_ERR_CORRUPT);
    CHECK(lf.state == LF_BLOCKED && lf.store_status == NXACCT_ERR_CORRUPT);
    lf_boot(&lf, LF_BOOT_SETUP, NULL, NXACCT_ERR_NOT_FOUND);
    CHECK(lf.state == LF_OPEN);
}

/* The account store's own begin/step/cancel. */
static void test_steps(void) {
    make_account(PW);
    CHECK(nxacct_verify_step(1000) != NXACCT_OK);           /* nothing begun */
    CHECK(nxacct_verify_begin("asha", PW, strlen(PW)) == NXACCT_PENDING);
    CHECK(nxacct_verify_step(1000) == NXACCT_PENDING);
    nxacct_verify_cancel();
    CHECK(nxacct_verify_step(1000000) != NXACCT_OK);        /* cancelled */
    CHECK(nxacct_verify_begin("nobody", PW, strlen(PW)) != NXACCT_OK);
    CHECK(nxacct_verify("nobody", PW, strlen(PW)) == NXACCT_ERR_DENIED);
    CHECK(nxacct_verify_begin("asha", PW, strlen(PW)) == NXACCT_PENDING);
    int rc, parts = 0;
    while ((rc = nxacct_verify_step(50000)) == NXACCT_PENDING) parts++;
    CHECK(rc == NXACCT_OK && parts >= 10);
    CHECK(nxacct_verify_step(1000) != NXACCT_OK);           /* one answer per check */
    CHECK(nxacct_verify("asha", PW, strlen(PW)) == NXACCT_OK);
}

/* Each group runs in its own process, at the same time: one password check
 * is 600,000 hash rounds, and the groups share nothing. */
int main(void) {
    static void (*const tests[])(void) = { test_passwords, test_charset_and_length, test_waits, test_checking,
                                           test_bad_stores, test_backup, test_boot, test_steps };
    enum { N = sizeof(tests) / sizeof(tests[0]) };
    int failed = 0;
    for (int i = 0; i < N; i++) {
        fflush(stdout);
        pid_t pid = fork();
        if (pid < 0) { perror("fork"); return 1; }
        if (pid == 0) {
            tests[i]();
            printf("  group %d: %d checks, %d failed\n", i + 1, g_checks, g_failed);
            fflush(stdout);
            _exit(g_failed || !g_checks ? 1 : 0);
        }
    }
    for (int i = 0; i < N; i++) {
        int st = 0;
        if (wait(&st) < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) failed++;
    }
    printf("lock_flow_test: %d groups, %d failed\n", (int)N, failed);
    return failed ? 1 : 0;
}
