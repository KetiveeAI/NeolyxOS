/*
 * NeolyxOS - lock screen and sign-in flow (pure logic). See lock_flow.h.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include "../include/lock_flow.h"
#include "../include/nxpassword.h"

/* Iterations between looks at the clock: about 1 ms on current hardware. */
#define LF_SLICE 1000u

static void wipe_password(lf_t *lf) {
    nxpw_wipe(lf->pw, sizeof(lf->pw));
    lf->pw_len = 0;
}

static void say(lf_t *lf, const char *text, int is_error) {
    lf->message = text;
    lf->message_is_error = is_error;
}

static void enter(lf_t *lf) {
    wipe_password(lf);
    lf->state = LF_ENTRY;
    say(lf, 0, 0);
}

/* Ask for the password after the store was read. */
static void enter_loaded(lf_t *lf) {
    enter(lf);
    if (nxacct_using_backup()) say(lf, "Using the backup of a damaged account file.", 0);
}

static void block(lf_t *lf, int status) {
    wipe_password(lf);
    lf->state = LF_BLOCKED;
    lf->store_status = status;
    switch (status) {
    case NXACCT_ERR_CORRUPT:
        say(lf, "The account file is damaged, so no password can be checked.", 1);
        break;
    case NXACCT_ERR_NOT_FOUND:
        say(lf, "The account file is missing, so no password can be checked.", 1);
        break;
    default:
        say(lf, "The account file can't be read, so no password can be checked.", 1);
        break;
    }
}

void lf_init(lf_t *lf) {
    if (!lf) return;
    nxpw_wipe(lf, sizeof(*lf));
    lf->state = LF_OPEN;
}

/* Read the store. 0 with lf->acct set, else the status that stopped it. An
 * account already known stays: another one must not take over its session. */
static int load_account(lf_t *lf) {
    nxacct_info_t list[NXACCT_MAX];
    int n = 0;
    int rc = nxacct_list(list, NXACCT_MAX, &n);
    if (rc != NXACCT_OK) return rc;
    if (n <= 0) return NXACCT_ERR_NOT_FOUND;
    if (!lf->acct.name[0]) lf->acct = list[0];
    return NXACCT_OK;
}

int lf_lock(lf_t *lf) {
    if (!lf) return -1;
    if (lf->state != LF_OPEN) return 0;
    int rc = load_account(lf);
    if (rc == NXACCT_ERR_NOT_FOUND && !lf->acct.name[0]) return -1;
    if (rc == NXACCT_OK) enter_loaded(lf);
    else block(lf, rc);
    return 0;
}

void lf_char(lf_t *lf, char ch) {
    if (!lf || lf->state != LF_ENTRY) return;
    if ((unsigned char)ch < 0x20 || (unsigned char)ch > 0x7E) return;
    if (lf->pw_len >= NXACCT_PASSWORD_MAX) return;
    lf->pw[lf->pw_len++] = ch;
    say(lf, 0, 0);
}

void lf_backspace(lf_t *lf) {
    if (!lf || lf->state != LF_ENTRY || lf->pw_len == 0) return;
    lf->pw[--lf->pw_len] = '\0';
}

void lf_clear(lf_t *lf) {
    if (!lf || lf->state != LF_ENTRY) return;
    enter(lf);
}

/* A final answer from the account store. Returns 1 when it unlocked. */
static int finish(lf_t *lf, int rc, uint64_t now_ms) {
    wipe_password(lf);
    switch (rc) {
    case NXACCT_OK:
        lf->failures = 0;
        lf->state = LF_OPEN;
        /* The password was right whatever this says; it logs a failure. */
        (void)nxacct_sync_copies();
        say(lf, 0, 0);
        return 1;
    case NXACCT_ERR_DENIED: {
        int limit = nxpw_policy()->max_failed_attempts;
        if (lf->failures < 1000) lf->failures++;
        if (lf->failures < limit) {
            lf->state = LF_ENTRY;
            say(lf, "The password is incorrect. Try again.", 1);
            return 0;
        }
        uint32_t wait = LF_WAIT_FIRST_MS;
        for (int i = limit; i < lf->failures && wait < LF_WAIT_MAX_MS; i++) wait *= 2;
        if (wait > LF_WAIT_MAX_MS) wait = LF_WAIT_MAX_MS;
        lf->state = LF_WAIT;
        lf->wait_until = now_ms + wait;
        say(lf, "Too many incorrect passwords.", 1);
        return 0;
    }
    case NXACCT_ERR_NOT_FOUND:
    case NXACCT_ERR_IO:
    case NXACCT_ERR_CORRUPT:
        block(lf, rc);
        return 0;
    default:
        lf->state = LF_ENTRY;
        say(lf, "The password couldn't be checked. Try again.", 1);
        return 0;
    }
}

void lf_submit(lf_t *lf, uint64_t now_ms) {
    if (!lf) return;
    if (lf->state == LF_BLOCKED) {
        int rc = load_account(lf);
        if (rc == NXACCT_OK) enter_loaded(lf);
        else block(lf, rc);
        return;
    }
    if (lf->state != LF_ENTRY) return;
    if (lf->pw_len == 0) { say(lf, "Enter your password.", 0); return; }
    int rc = nxacct_verify_begin(lf->acct.name, lf->pw, lf->pw_len);
    wipe_password(lf);
    if (rc == NXACCT_PENDING) {
        lf->state = LF_CHECKING;
        say(lf, "Checking\xE2\x80\xA6", 0);
        return;
    }
    /* No check started, so this cannot be a yes. */
    (void)finish(lf, rc == NXACCT_OK ? NXACCT_ERR_CRYPTO : rc, now_ms);
}

int lf_poll(lf_t *lf, uint64_t (*clock)(void), uint32_t budget_ms) {
    if (!lf || !clock) return 0;
    uint64_t t0 = clock();
    if (lf->state == LF_WAIT) {
        if (t0 >= lf->wait_until) enter(lf);
        return 0;
    }
    if (lf->state != LF_CHECKING) return 0;
    int rc;
    do rc = nxacct_verify_step(LF_SLICE);
    while (rc == NXACCT_PENDING && clock() - t0 < budget_ms);
    if (rc == NXACCT_PENDING) return 0;
    return finish(lf, rc, clock());
}

uint32_t lf_wait_seconds(const lf_t *lf, uint64_t now_ms) {
    if (!lf || lf->state != LF_WAIT || now_ms >= lf->wait_until) return 0;
    return (uint32_t)((lf->wait_until - now_ms + 999u) / 1000u);
}

const char *lf_hint(const lf_t *lf) {
    if (!lf || (lf->state != LF_ENTRY && lf->state != LF_WAIT)) return 0;
    return lf->failures >= LF_HINT_AFTER && lf->acct.hint[0] ? lf->acct.hint : 0;
}

/* ============ Boot ============ */

static int starts(const char *s, size_t n, const char *what) {
    size_t i = 0;
    for (; what[i]; i++) if (i >= n || s[i] != what[i]) return 0;
    return 1;
}

lf_marker_t lf_marker_parse(const char *text, size_t len) {
    if (!text) return LF_MARKER_UNREADABLE;
    int in_account = 0;
    for (size_t p = 0; p < len; ) {
        size_t e = p;
        while (e < len && text[e] != '\n') e++;
        const char *ln = text + p;
        size_t n = e - p;
        p = e + 1;
        if (n && ln[n - 1] == '\r') n--;
        if (n && ln[0] == '[') { in_account = n == 9 && starts(ln, n, "[account]"); continue; }
        if (in_account && n > 7 && starts(ln, n, "name = ")) return LF_MARKER_ACCOUNT;
    }
    return LF_MARKER_NO_ACCOUNT;
}

lf_boot_t lf_boot_decide(int store_status, int count, lf_marker_t marker) {
    if (store_status == NXACCT_OK && count > 0) return LF_BOOT_SIGN_IN;
    if (store_status == NXACCT_OK || store_status == NXACCT_ERR_NOT_FOUND) {
        if (marker == LF_MARKER_MISSING) return LF_BOOT_SETUP;
        if (marker == LF_MARKER_NO_ACCOUNT) return LF_BOOT_DESKTOP;
    }
    return LF_BOOT_BLOCKED;
}

void lf_boot(lf_t *lf, lf_boot_t what, const nxacct_info_t *acct, int store_status) {
    if (!lf) return;
    lf_init(lf);
    if (what == LF_BOOT_SETUP || what == LF_BOOT_DESKTOP) return;
    if (what == LF_BOOT_SIGN_IN && acct && acct->name[0]) {
        lf->acct = *acct;
        enter_loaded(lf);
        return;
    }
    block(lf, store_status == NXACCT_OK ? NXACCT_ERR_NOT_FOUND : store_status);
}
