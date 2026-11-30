/*
 * nxlibc - <locale.h>
 *
 * NeolyxOS programs run in the "C" locale only: ASCII character classes,
 * '.' as the decimal point, no grouping. setlocale() accepts "C", "POSIX"
 * and "" (which means "C" on NeolyxOS) for every category and refuses any
 * other name with NULL, as ISO C requires for an unsupported locale.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXLIBC_LOCALE_H
#define NXLIBC_LOCALE_H

#ifdef __cplusplus
extern "C" {
#endif

#ifndef NULL
#ifdef __cplusplus
#define NULL nullptr
#else
#define NULL ((void *)0)
#endif
#endif

#define LC_CTYPE    0
#define LC_NUMERIC  1
#define LC_TIME     2
#define LC_COLLATE  3
#define LC_MONETARY 4
#define LC_MESSAGES 5
#define LC_ALL      6

struct lconv {
    char *decimal_point;
    char *thousands_sep;
    char *grouping;
    char *int_curr_symbol;
    char *currency_symbol;
    char *mon_decimal_point;
    char *mon_thousands_sep;
    char *mon_grouping;
    char *positive_sign;
    char *negative_sign;
    char int_frac_digits;
    char frac_digits;
    char p_cs_precedes;
    char p_sep_by_space;
    char n_cs_precedes;
    char n_sep_by_space;
    char p_sign_posn;
    char n_sign_posn;
    char int_p_cs_precedes;
    char int_p_sep_by_space;
    char int_n_cs_precedes;
    char int_n_sep_by_space;
    char int_p_sign_posn;
    char int_n_sign_posn;
};

/* Returns "C" for name NULL (query), "C", "POSIX" or ""; NULL otherwise
 * or for a bad category. */
char *setlocale(int category, const char *name);
struct lconv *localeconv(void);

#ifdef __cplusplus
}
#endif

#endif /* NXLIBC_LOCALE_H */
