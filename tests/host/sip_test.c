/*
 * Host test: System Integrity Protection rules (kernel/src/fs/sip.c),
 * mainly the SECRET rule for the account store in /System/Security.
 *
 * sip.c is compiled into this file with its kernel dependencies (current
 * process, serial log, boot mode, PIT) replaced by small fakes, so the
 * caller class (kernel thread, system process, ordinary user process) can
 * be switched per check, and refusals can be checked in the log.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include <stdio.h>
#include <string.h>

#include "../../kernel/src/fs/sip.c"

static int g_checks, g_failed;

#define CHECK(cond) do {                                                      \
    g_checks++;                                                               \
    if (!(cond)) { g_failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

/* ---- fakes for sip.c's kernel dependencies ---- */

static process_t g_proc;
static process_t *g_current;
static char g_log[16384];
static int g_boot_mode;

process_t *process_current(void) { return g_current; }
int get_current_pid(void) { return 7; }
uint64_t pit_get_ticks(void) { return 1234; }
int boot_guard_get_mode(void) { return g_boot_mode; }

void serial_puts(const char *s) {
    size_t n = strlen(g_log);
    snprintf(g_log + n, sizeof(g_log) - n, "%s", s ? s : "");
}

void serial_putc(char c) {
    size_t n = strlen(g_log);
    if (n + 1 < sizeof(g_log)) { g_log[n] = c; g_log[n + 1] = '\0'; }
}

enum { AS_KERNEL, AS_SYSTEM, AS_USER };

static void as(int who) {
    memset(&g_proc, 0, sizeof(g_proc));
    if (who == AS_KERNEL) { g_current = NULL; return; }
    g_proc.flags = PROC_FLAG_USER | (who == AS_SYSTEM ? PROC_FLAG_SYSTEM : 0);
    g_current = &g_proc;
}

static int allowed(int who, const char *path, int op) {
    as(who);
    return sip_check_path(path, op) == 0;
}

static const char *const k_store_paths[] = {
    "/System/Security",
    "/System/Security/accounts.nlc",
    "/System/Security/accounts.nlc.new",
    "/System/Security/accounts-backup.nlc",
    "/system/SECURITY/accounts.nlc",                /* the FAT volume ignores case */
    "/Users/../System/./Security//accounts.nlc",    /* resolved before matching */
    "/System/Security/sub/deeper",
};

/* ---- tests ---- */

static void test_secret_store(void) {
    printf("[/System/Security is SECRET]\n");
    for (size_t i = 0; i < sizeof(k_store_paths) / sizeof(k_store_paths[0]); i++) {
        const char *p = k_store_paths[i];
        /* Ordinary user process: nothing, not even a read. */
        CHECK(!allowed(AS_USER, p, SIP_OP_READ));
        CHECK(!allowed(AS_USER, p, SIP_OP_WRITE));
        CHECK(!allowed(AS_USER, p, SIP_OP_CREATE));
        CHECK(!allowed(AS_USER, p, SIP_OP_DELETE));
        CHECK(!allowed(AS_USER, p, SIP_OP_RENAME));
        /* System process (the desktop): reads and writes. */
        CHECK(allowed(AS_SYSTEM, p, SIP_OP_READ));
        CHECK(allowed(AS_SYSTEM, p, SIP_OP_WRITE));
        /* Kernel: always. */
        CHECK(allowed(AS_KERNEL, p, SIP_OP_READ));
        CHECK(allowed(AS_KERNEL, p, SIP_OP_WRITE));
    }
    as(AS_USER);
    CHECK(sip_check_path("/System/Security/accounts.nlc", SIP_OP_READ) == -13);   /* -EACCES */

    /* The desktop may create and replace files inside, not remove the folder. */
    CHECK(allowed(AS_SYSTEM, "/System/Security", SIP_OP_MKDIR));
    CHECK(allowed(AS_SYSTEM, "/System/Security/accounts.nlc", SIP_OP_CREATE));
    CHECK(allowed(AS_SYSTEM, "/System/Security/accounts.nlc", SIP_OP_DELETE));
    CHECK(allowed(AS_SYSTEM, "/System/Security/accounts.nlc.new", SIP_OP_RENAME));
    CHECK(!allowed(AS_SYSTEM, "/System/Security", SIP_OP_DELETE));
    CHECK(!allowed(AS_SYSTEM, "/System/Security", SIP_OP_RENAME));

    /* Names that only start with the folder name are not inside it. */
    CHECK(allowed(AS_USER, "/System/SecurityX", SIP_OP_READ));
    CHECK(allowed(AS_USER, "/System/Securit", SIP_OP_READ));
}

static void test_reads_elsewhere(void) {
    printf("[reads elsewhere are unchanged]\n");
    /* Reads were always allowed; only SECRET paths changed. */
    CHECK(allowed(AS_USER, "/System/Config/system.nlc", SIP_OP_READ));
    CHECK(allowed(AS_USER, "/System", SIP_OP_READ));
    CHECK(allowed(AS_USER, "/apps/fdtest", SIP_OP_READ));
    CHECK(allowed(AS_USER, "/Users/testuser/Documents/a.txt", SIP_OP_READ));
    CHECK(allowed(AS_USER, "relative/path", SIP_OP_READ));     /* unjudgeable, but not secret */
    CHECK(allowed(AS_USER, "/", SIP_OP_READ));
    /* And writes keep their old answers. */
    CHECK(!allowed(AS_USER, "/System/Config/system.nlc", SIP_OP_WRITE));
    CHECK(allowed(AS_SYSTEM, "/System/Config/system.nlc", SIP_OP_WRITE));
    CHECK(!allowed(AS_SYSTEM, "/System/other.txt", SIP_OP_WRITE));
    CHECK(allowed(AS_USER, "/Users/testuser/a.txt", SIP_OP_WRITE));
}

static void test_refusals_logged(void) {
    printf("[refusals are logged]\n");
    g_log[0] = '\0';
    as(AS_USER);
    CHECK(sip_check_path("/system/security/accounts.nlc", SIP_OP_READ) != 0);
    CHECK(strstr(g_log, "VIOLATION") != NULL);
    CHECK(strstr(g_log, "/System/Security/accounts.nlc") != NULL || strstr(g_log, "/system/security/accounts.nlc") != NULL);
    CHECK(strstr(g_log, "Operation: read") != NULL);
    CHECK(strstr(g_log, "PID: 7") != NULL);
    /* Allowed reads leave no trace. */
    g_log[0] = '\0';
    as(AS_SYSTEM);
    CHECK(sip_check_path("/System/Security/accounts.nlc", SIP_OP_READ) == 0);
    as(AS_USER);
    CHECK(sip_check_path("/System/Config/system.nlc", SIP_OP_READ) == 0);
    CHECK(strstr(g_log, "VIOLATION") == NULL);
}

static void test_recovery(void) {
    printf("[recovery mode]\n");
    /* Recovery mode disables SIP for everyone (unchanged behaviour). */
    g_boot_mode = BOOT_MODE_RECOVERY;
    sip_init();
    CHECK(allowed(AS_USER, "/System/Security/accounts.nlc", SIP_OP_READ));
    g_boot_mode = 0;
    sip_init();
    CHECK(!allowed(AS_USER, "/System/Security/accounts.nlc", SIP_OP_READ));
}

static void test_rescue(void) {
    printf("[NeolyxOS Rescue]\n");
    static const char *const hidden[] = {
        "/Users", "/Users/ana", "/Users/ana/Documents/Notes/a.txt", "/users/ANA/x", "/home", "/home/ana/x",
        "/tmp/../Users/ana/x", "//Users//ana"
    };
    static const int ops[] = { SIP_OP_READ, SIP_OP_WRITE, SIP_OP_CREATE, SIP_OP_MKDIR, SIP_OP_DELETE, SIP_OP_RENAME };
    /* A normal start: the user's own files are the user's programs' */
    CHECK(allowed(AS_USER, "/Users/ana/Documents/Notes/a.txt", SIP_OP_READ));
    CHECK(allowed(AS_USER, "/Users/ana/x", SIP_OP_CREATE));

    /* Also when failed starts have put boot_guard into recovery mode */
    for (int mode = 0; mode <= BOOT_MODE_RECOVERY; mode += BOOT_MODE_RECOVERY) {
        g_boot_mode = mode;
        sip_set_rescue();
        sip_init();
        CHECK(sip_disable() != 0 && sip_is_enabled() == SIP_ENABLED);
        for (unsigned i = 0; i < sizeof(hidden) / sizeof(hidden[0]); i++) {
            for (unsigned k = 0; k < sizeof(ops) / sizeof(ops[0]); k++) CHECK(!allowed(AS_USER, hidden[i], ops[k]));
            CHECK(allowed(AS_SYSTEM, hidden[i], SIP_OP_READ));
        }
        CHECK(!allowed(AS_USER, "/System/Security/accounts.nlc", SIP_OP_READ));
        CHECK(allowed(AS_USER, "/tmp/zepra/profile", SIP_OP_CREATE) && allowed(AS_USER, "/tmp/zepra/profile", SIP_OP_READ));
        CHECK(allowed(AS_USER, "/System/Fonts/NXSans.ttf", SIP_OP_READ) && allowed(AS_USER, "/apps/Zepra", SIP_OP_READ));
        CHECK(allowed(AS_USER, "/UsersOther/x", SIP_OP_READ));
    }
}

int main(void) {
    g_boot_mode = 0;
    sip_init();
    test_secret_store();
    test_reads_elsewhere();
    test_refusals_logged();
    test_recovery();
    test_rescue();          /* last: it stays on */
    printf("%d checks, %d failed\n", g_checks, g_failed);
    printf("RESULT: %s\n", g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
