/*
 * NeolyxOS - lock screen and sign-in flow (pure logic)
 *
 * What the lock screen shows and does, without drawing: the typed password,
 * the check against the account store (lib/nxaccount.c), the wait after
 * repeated failures and the boot decision. lock_screen.c draws it and feeds
 * it input. Host test: tests/host/lock_flow_test.c.
 *
 * Rules:
 *   - Only NXACCT_OK from the account store opens the screen. Every other
 *     answer, including a missing, unreadable or damaged store, keeps it.
 *   - The account store may answer from its backup copy (nxaccount.h). The
 *     password is still needed; a right one also repairs the damaged file.
 *   - The typed password is wiped as soon as a check starts, and on every
 *     way out. It is never logged.
 *   - Wrong passwords are counted until a right one. From the limit in
 *     System Settings > Passwords on, each one costs a wait: 30 s, then
 *     twice as long each time, up to 15 minutes. The count is kept in
 *     memory only, so a restart clears it.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#ifndef LOCK_FLOW_H
#define LOCK_FLOW_H

#include <stddef.h>
#include <stdint.h>
#include "nxaccount.h"

#define LF_WAIT_FIRST_MS   30000u
#define LF_WAIT_MAX_MS     900000u
#define LF_HINT_AFTER      3        /* wrong passwords before the hint shows */

typedef enum {
    LF_OPEN = 0,        /* not locked */
    LF_ENTRY,           /* typing the password */
    LF_CHECKING,        /* the hash is running */
    LF_WAIT,            /* too many wrong passwords: input refused until wait_until */
    LF_BLOCKED          /* the account store cannot be used; retry only */
} lf_state_t;

typedef struct {
    lf_state_t    state;
    nxacct_info_t acct;             /* acct.name empty: not known yet */
    char          pw[NXACCT_PASSWORD_MAX + 1];
    size_t        pw_len;
    int           failures;         /* wrong passwords since the last right one */
    uint64_t      wait_until;       /* ms, LF_WAIT only */
    const char   *message;          /* static text for the user, or NULL */
    int           message_is_error;
    int           store_status;     /* nxacct status behind LF_BLOCKED */
} lf_t;

void lf_init(lf_t *lf);

/*
 * Lock now, for the account in the store (or the one already signed in).
 * Returns 0 when locked. -1 when this computer has no account, so nothing
 * could unlock it again (state unchanged). A store that exists but cannot
 * be used locks in LF_BLOCKED.
 */
int lf_lock(lf_t *lf);

/* Typing (LF_ENTRY only). lf_char takes what Setup takes: printable ASCII,
 * at most NXACCT_PASSWORD_MAX characters; the rest is ignored. */
void lf_char(lf_t *lf, char ch);
void lf_backspace(lf_t *lf);
void lf_clear(lf_t *lf);

/* Enter: start a check (LF_ENTRY) or read the store again (LF_BLOCKED). */
void lf_submit(lf_t *lf, uint64_t now_ms);

/*
 * Run a check in progress for about budget_ms of clock() time, or end a
 * wait that is over. Returns 1 when this call unlocked the screen.
 */
int lf_poll(lf_t *lf, uint64_t (*clock)(void), uint32_t budget_ms);

/* Seconds left in LF_WAIT, rounded up; 0 in other states. */
uint32_t lf_wait_seconds(const lf_t *lf, uint64_t now_ms);

/* The hint to show now, or NULL. */
const char *lf_hint(const lf_t *lf);

/* ---- boot ---- */

typedef enum {
    LF_MARKER_MISSING = 0,          /* Setup has not finished */
    LF_MARKER_NO_ACCOUNT,           /* finished, and names no account (test images) */
    LF_MARKER_ACCOUNT,              /* finished with an account */
    LF_MARKER_UNREADABLE
} lf_marker_t;

typedef enum {
    LF_BOOT_SIGN_IN = 0,            /* an account exists: ask for its password */
    LF_BOOT_SETUP,                  /* no account, Setup not done: Setup runs */
    LF_BOOT_DESKTOP,                /* no account was ever made: nothing to check */
    LF_BOOT_BLOCKED                 /* there should be an account; it cannot be read */
} lf_boot_t;

/* Whether the text of the Setup marker file names an account. */
lf_marker_t lf_marker_parse(const char *text, size_t len);

/* store_status and count are nxacct_list's answer. */
lf_boot_t lf_boot_decide(int store_status, int count, lf_marker_t marker);

/* Show sign-in (or LF_BLOCKED) as lf_boot_decide said. acct: the account
 * for LF_BOOT_SIGN_IN, else NULL. */
void lf_boot(lf_t *lf, lf_boot_t what, const nxacct_info_t *acct, int store_status);

#endif /* LOCK_FLOW_H */
