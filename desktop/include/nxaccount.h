/*
 * NeolyxOS - local account store (desktop, a system process)
 *
 * Keeps the computer's user accounts in one file, NXACCT_PATH. Each
 * account has a name, a full name, an optional hint and a password
 * verifier: PBKDF2-HMAC-SHA-256 (lib/nxcrypto) over the password with a
 * 16-byte random salt per account. The password itself is never stored
 * or logged, and every copy this module makes is wiped before it returns.
 *
 * Who can touch the file: kernel SIP (kernel/src/fs/sip.c) keeps
 * /System/Security away from ordinary user processes (no read, no list,
 * no write); only system processes such as the desktop reach it.
 *
 * File format (text, written whole with nxsec_file_write: a new copy,
 * read back, then renamed over the old one):
 *
 *   # NeolyxOS accounts. Written by the desktop; do not edit.
 *   version = 1
 *   [account]
 *   name = <a-z first, then a-z 0-9 . _ -, at most 31>
 *   full_name = <printable ASCII, at most 63>
 *   hint = <printable ASCII, at most 63, may be empty>
 *   admin = true|false
 *   kdf = pbkdf2-sha256
 *   iterations = <NXACCT_MIN_ITERATIONS .. NXACCT_MAX_ITERATIONS>
 *   salt = <32 hex digits>
 *   hash = <64 hex digits>
 *   ... more [account] blocks ...
 *   check = <64 hex digits: SHA-256 of every byte before this line>
 *
 * A second copy, NXACCT_BACKUP_PATH, is the recovery path for a damaged or
 * missing file. It has the same format and passes the same checks, and is
 * used only when the main file cannot be. The password is still needed:
 * a copy only replaces what the password is compared with. The bad file is
 * rewritten by nxacct_sync_copies, after a right password. When neither
 * copy is good, every call fails: there is no way in without a password.
 * Whoever adds changing a password must write both files, or the old
 * password stays valid in the copy.
 *
 * The file is untrusted on read: unknown keys, bad values, a missing or
 * wrong check line, or a file larger than NXACCT_FILE_MAX make the whole
 * load fail with NXACCT_ERR_CORRUPT. Nothing is ever guessed.
 *
 * Pure logic over the nxsec_platform.h seam (file I/O, log), so it is
 * host-tested in tests/host/nxaccount_test.c.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#ifndef NXACCOUNT_H
#define NXACCOUNT_H

#include <stddef.h>
#include <stdint.h>

#define NXACCT_PATH            "/System/Security/accounts.nlc"
#define NXACCT_BACKUP_PATH     "/System/Security/accounts-backup.nlc"
#define NXACCT_DIR             "/System/Security"

#define NXACCT_MAX             8      /* accounts in the file */
#define NXACCT_NAME_CAP        32     /* bytes with NUL: names are 1..31 characters */
#define NXACCT_TEXT_CAP        64     /* full name and hint: 0..63 characters */
#define NXACCT_PASSWORD_MAX    63     /* longest password accepted (Setup fields hold 63) */
#define NXACCT_SALT_LEN        16
#define NXACCT_HASH_LEN        32
#define NXACCT_FILE_MAX        4096

/* OWASP 2023 guidance for PBKDF2-HMAC-SHA-256. New accounts always use
 * NXACCT_ITERATIONS; a stored count below the minimum is refused. */
#define NXACCT_ITERATIONS      600000u
#define NXACCT_MIN_ITERATIONS  600000u
#define NXACCT_MAX_ITERATIONS  10000000u

typedef enum {
    NXACCT_PENDING       =  1,   /* nxacct_verify_step: not finished yet */
    NXACCT_OK            =  0,
    NXACCT_ERR_INVALID   = -1,   /* bad argument or a field breaks the rules */
    NXACCT_ERR_POLICY    = -2,   /* password refused by the password policy */
    NXACCT_ERR_EXISTS    = -3,   /* an account already exists (first-run create) */
    NXACCT_ERR_NOT_FOUND = -4,   /* no account file, or no such account */
    NXACCT_ERR_DENIED    = -5,   /* wrong password */
    NXACCT_ERR_IO        = -6,   /* the file could not be read or written */
    NXACCT_ERR_CORRUPT   = -7,   /* the file is malformed or fails its check */
    NXACCT_ERR_RANDOM    = -8,   /* no random bytes for the salt */
    NXACCT_ERR_CRYPTO    = -9    /* key derivation failed */
} nxacct_status_t;

/* Public fields of one account (no secrets). */
typedef struct {
    char name[NXACCT_NAME_CAP];
    char full_name[NXACCT_TEXT_CAP];
    char hint[NXACCT_TEXT_CAP];
    int  admin;
} nxacct_info_t;

/* Source of random bytes: fill out[0..n), return 0, or non-zero on failure.
 * The desktop passes nxsec_random; host tests pass a fixed source. */
typedef int (*nxacct_entropy_fn)(uint8_t *out, size_t n);

/* NULL when name is a valid account name, else a short user message. */
const char *nxacct_check_name(const char *name);

/*
 * Create the first account on this computer (an administrator).
 *
 * Refused with NXACCT_ERR_EXISTS when the file already holds an account,
 * and with NXACCT_ERR_IO when the file exists but cannot be read (an
 * unreadable file is never overwritten). The password must pass
 * nxpw_policy_check (the policy in force, as Settings > Passwords sets it)
 * and the hint must not contain it. On success the file was written and
 * read back, and the account loads.
 *
 * password is password_len bytes, not NUL-terminated. The caller still
 * owns and wipes its own copy.
 */
int nxacct_create_first(const char *name, const char *full_name,
                        const char *password, size_t password_len,
                        const char *hint, nxacct_entropy_fn entropy);

/*
 * Check a password for an account. NXACCT_OK on a match, NXACCT_ERR_DENIED
 * on a mismatch or an unknown name (the same answer, and a derivation is
 * still run for an unknown name so the timing does not tell them apart),
 * or a load error.
 */
int nxacct_verify(const char *name, const char *password, size_t password_len);

/*
 * The same check in small steps, so the desktop keeps drawing while the
 * slow hash runs (about half a second in one go).
 *
 * begin returns NXACCT_PENDING when a check started, else the final answer
 * (NXACCT_ERR_DENIED for an empty or too long password, or a load error).
 * The password is not needed after begin: the caller wipes its copy then.
 * step runs at most max_iterations and returns NXACCT_PENDING until the
 * final answer. Only NXACCT_OK means the password is right. One check at a
 * time: begin ends an unfinished one, as does cancel. After an answer,
 * step returns NXACCT_ERR_INVALID until the next begin.
 */
int  nxacct_verify_begin(const char *name, const char *password, size_t password_len);
int  nxacct_verify_step(uint32_t max_iterations);
void nxacct_verify_cancel(void);

/*
 * Public fields of the accounts in the file. *count is set to how many
 * were written to out (at most max). NXACCT_ERR_NOT_FOUND when there is
 * no account file.
 */
int nxacct_list(nxacct_info_t *out, int max, int *count);

/* 1 when the last read of the store had to use the backup copy. */
int nxacct_using_backup(void);

/*
 * Make both copies of the store good and equal. Call only after a right
 * password. A good main file is copied over a missing, bad or different
 * backup; a good backup replaces a missing or damaged main file. A main
 * file that cannot be read (NXACCT_ERR_IO) is left alone: it may be fine.
 * NXACCT_OK when both are good afterwards. A failure changes nothing about
 * the sign-in; it is logged and tried again after the next one.
 */
int nxacct_sync_copies(void);

/* Short constant text for a status code, for log lines. */
const char *nxacct_status_str(int status);

/* Text for the person at the screen (static string). */
const char *nxacct_status_message(int status);

#endif /* NXACCOUNT_H */
