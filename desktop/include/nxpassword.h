/*
 * NeolyxOS - password rules shared by the Setup assistant, System
 * Settings and the password vault
 *
 * One place for: the common-password list, the strength estimate, the
 * password policy (minimum length, mixed character classes, common
 * passwords, failed-attempt limit, auto-lock delay) and the password
 * generator. Pure logic, no system calls, host-tested in
 * tests/host/nxsec_test.c.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#ifndef NXPASSWORD_H
#define NXPASSWORD_H

#include <stddef.h>
#include <stdint.h>

/* ---- strength ---- */

/* 1 when pw is on the list of passwords everyone tries first (compared
 * without regard to letter case). */
int nxpw_is_common(const char *pw, size_t len);

/*
 * 0 = too short (under 8), 1 weak, 2 fair, 3 good, 4 strong.
 * A password that contains the account name or a part of the full name
 * (3 letters or more) is never more than weak. account and full_name
 * may be NULL.
 */
int nxpw_strength(const char *pw, size_t len, const char *account, const char *full_name);
/* "Too short", "Weak", "Fair", "Good", "Strong". */
const char *nxpw_strength_label(int score);

/* ---- policy ---- */

#define NXPW_MIN_LENGTH_FLOOR   8     /* the policy can raise the minimum, never lower it */
/* require_mixed and reject_common are what Setup has always enforced, so
 * the policy keeps them on: nxpw_policy_set refuses 0. Letting a user turn
 * them off is a security-vs-usability decision for the project owner. */
#define NXPW_MIN_LENGTH_CEIL   16
#define NXPW_ATTEMPTS_MIN       3
#define NXPW_ATTEMPTS_MAX      10
#define NXPW_AUTOLOCK_MAX_MIN  60     /* minutes; 0 = never */

typedef struct {
    int min_length;             /* 8, 10, 12, 14 or 16 */
    int require_mixed;          /* must be 1: strength must be fair or better */
    int reject_common;          /* must be 1: refuse passwords on the common list */
    int max_failed_attempts;    /* 3..10 wrong passwords before a wait is imposed */
    int auto_lock_minutes;      /* 0 (never), 1..60 */
} nxpw_policy_t;

void nxpw_policy_defaults(nxpw_policy_t *p);
/* The policy in force (never NULL). Defaults until nxpw_policy_set. */
const nxpw_policy_t *nxpw_policy(void);
/* 0 on success, -1 (nothing changed) when any field is out of range. */
int nxpw_policy_set(const nxpw_policy_t *p);

/*
 * Check a new password against the policy in force. Returns NULL when it
 * is acceptable, else a short message for the user (static string).
 */
const char *nxpw_policy_check(const char *pw, size_t len, const char *account, const char *full_name);

/* ---- generator ---- */

#define NXPW_GEN_LOWER    0x1u
#define NXPW_GEN_UPPER    0x2u
#define NXPW_GEN_DIGITS   0x4u
#define NXPW_GEN_SYMBOLS  0x8u
#define NXPW_GEN_ALL      0xFu
#define NXPW_GEN_MIN_LEN   8
#define NXPW_GEN_MAX_LEN  64

/* The symbols the generator uses (all reachable on the NeolyxOS keyboard map). */
const char *nxpw_symbols(void);

/*
 * Fill out with a random password of exactly length characters drawn
 * uniformly (rejection sampling, no modulo bias) from the chosen
 * classes, with at least one character of every chosen class. entropy
 * must fill its buffer with cryptographically strong random bytes and
 * return 0, or return non-zero on failure.
 *
 * Returns 0; -1 for a bad argument (length outside 8..64, no class,
 * cap < length + 1); -2 when entropy failed (out is then wiped).
 */
int nxpw_generate(char *out, size_t cap, size_t length, unsigned classes,
                  int (*entropy)(uint8_t *out, size_t n));

/* Overwrite n bytes so the compiler cannot drop the stores. */
void nxpw_wipe(void *p, size_t n);

#endif /* NXPASSWORD_H */
