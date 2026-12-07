/*
 * NeolyxOS - password rules (see nxpassword.h)
 *
 * The strength estimate is the one the Setup assistant has always used
 * (it moved here from shell/views/setup_store.c so the vault and
 * Settings apply the same rules); the common-password list is longer.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include "nxpassword.h"

void nxpw_wipe(void *p, size_t n) {
    if (!p) return;
    volatile uint8_t *v = (volatile uint8_t *)p;
    for (size_t i = 0; i < n; i++) v[i] = 0;
#if defined(__GNUC__)
    __asm__ __volatile__("" : : "r"(p) : "memory");
#endif
}

static size_t pw_strlen(const char *s) {
    size_t n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }

/* Case-insensitive substring test over explicit lengths. */
static int contains_ci(const char *hay, size_t hn, const char *needle, size_t nn) {
    if (!hay || !needle || nn == 0 || nn > hn) return 0;
    for (size_t i = 0; i + nn <= hn; i++) {
        size_t k = 0;
        while (k < nn && lower(hay[i + k]) == lower(needle[k])) k++;
        if (k == nn) return 1;
    }
    return 0;
}

/* Eight characters or more only: shorter ones fail the length rule first. */
static const char *const k_common[] = {
    "password", "password1", "password12", "password123", "passw0rd", "p@ssw0rd",
    "12345678", "123456789", "1234567890", "87654321", "11111111", "00000000", "12341234",
    "qwerty123", "qwertyuiop", "qwertyui", "asdfghjk", "asdfghjkl", "1q2w3e4r", "1qaz2wsx",
    "abcd1234", "abc12345", "iloveyou", "iloveyou1", "letmein1", "letmein123",
    "welcome1", "welcome123", "changeme", "trustno1", "sunshine", "princess",
    "football", "baseball", "superman", "starwars", "whatever", "computer",
    "neolyxos", "neolyx123", "admin123", "administrator", "master123",
};

int nxpw_is_common(const char *pw, size_t len) {
    if (!pw) return 0;
    for (size_t i = 0; i < sizeof(k_common) / sizeof(k_common[0]); i++) {
        size_t cn = pw_strlen(k_common[i]);
        if (cn == len && contains_ci(pw, len, k_common[i], cn)) return 1;
    }
    return 0;
}

int nxpw_strength(const char *pw, size_t len, const char *account, const char *full_name) {
    if (!pw || len < 8) return 0;
    if (nxpw_is_common(pw, len)) return 1;
    int lo = 0, up = 0, dg = 0, sy = 0;
    for (size_t i = 0; i < len; i++) {
        char ch = pw[i];
        if (ch >= 'a' && ch <= 'z') lo = 1;
        else if (ch >= 'A' && ch <= 'Z') up = 1;
        else if (ch >= '0' && ch <= '9') dg = 1;
        else sy = 1;
    }
    int classes = lo + up + dg + sy;
    int score = 1;
    if (len >= 10 && classes >= 2) score++;
    if (len >= 12 && classes >= 3) score++;
    if ((len >= 14 && classes >= 3) || (len >= 20 && classes >= 2)) score++;
    if (classes == 1 && len < 16) score = 1;
    /* One repeated character is weak at any length. */
    int same = 1;
    for (size_t i = 1; i < len; i++) if (pw[i] != pw[0]) { same = 0; break; }
    if (same) score = 1;
    /* Containing the account name or a name part makes it guessable. */
    size_t an = pw_strlen(account);
    if (an >= 3 && contains_ci(pw, len, account, an)) score = 1;
    if (full_name) {
        const char *p = full_name;
        while (*p) {
            while (*p == ' ') p++;
            const char *w = p;
            while (*p && *p != ' ') p++;
            size_t wn = (size_t)(p - w);
            if (wn >= 3 && contains_ci(pw, len, w, wn)) score = 1;
        }
    }
    if (score > 4) score = 4;
    return score;
}

const char *nxpw_strength_label(int score) {
    static const char *const names[5] = { "Too short", "Weak", "Fair", "Good", "Strong" };
    if (score < 0) score = 0;
    if (score > 4) score = 4;
    return names[score];
}

/* ============ Policy ============ */

static nxpw_policy_t g_policy = { 8, 1, 1, 5, 5 };

void nxpw_policy_defaults(nxpw_policy_t *p) {
    if (!p) return;
    p->min_length = 8;
    p->require_mixed = 1;
    p->reject_common = 1;
    p->max_failed_attempts = 5;
    p->auto_lock_minutes = 5;
}

const nxpw_policy_t *nxpw_policy(void) { return &g_policy; }

int nxpw_policy_set(const nxpw_policy_t *p) {
    if (!p) return -1;
    if (p->min_length < NXPW_MIN_LENGTH_FLOOR || p->min_length > NXPW_MIN_LENGTH_CEIL || (p->min_length & 1)) return -1;
    if (p->require_mixed != 1 || p->reject_common != 1) return -1;   /* never weaker than Setup's rules */
    if (p->max_failed_attempts < NXPW_ATTEMPTS_MIN || p->max_failed_attempts > NXPW_ATTEMPTS_MAX) return -1;
    if (p->auto_lock_minutes < 0 || p->auto_lock_minutes > NXPW_AUTOLOCK_MAX_MIN) return -1;
    g_policy = *p;
    return 0;
}

const char *nxpw_policy_check(const char *pw, size_t len, const char *account, const char *full_name) {
    if (!pw || len == 0) return "Enter a password.";
    if (len < (size_t)g_policy.min_length) {
        switch (g_policy.min_length) {
            case 10: return "Use at least 10 characters.";
            case 12: return "Use at least 12 characters.";
            case 14: return "Use at least 14 characters.";
            case 16: return "Use at least 16 characters.";
            default: return "Use at least 8 characters.";
        }
    }
    for (size_t i = 0; i < len; i++) {
        if ((unsigned char)pw[i] < 0x20 || (unsigned char)pw[i] > 0x7E) return "Use letters, numbers and symbols only.";
    }
    if (g_policy.reject_common && nxpw_is_common(pw, len)) return "This password is too common.";
    int score = nxpw_strength(pw, len, account, full_name);
    if (g_policy.require_mixed && score < 2) return "Add length, numbers or symbols, and avoid your name.";
    return 0;
}

/* ============ Generator ============ */

static const char k_lower[]   = "abcdefghijklmnopqrstuvwxyz";
static const char k_upper[]   = "ABCDEFGHIJKLMNOPQRSTUVWXYZ";
static const char k_digits[]  = "0123456789";
static const char k_symbols[] = "!@#$%^&*()-_=+[]{};:,.?/";

const char *nxpw_symbols(void) { return k_symbols; }

int nxpw_generate(char *out, size_t cap, size_t length, unsigned classes,
                  int (*entropy)(uint8_t *out, size_t n)) {
    if (!out || !entropy || cap == 0) return -1;
    out[0] = '\0';
    classes &= NXPW_GEN_ALL;
    if (length < NXPW_GEN_MIN_LEN || length > NXPW_GEN_MAX_LEN || classes == 0 || cap < length + 1) return -1;

    char alphabet[96];
    size_t an = 0;
    const char *const sets[4] = { k_lower, k_upper, k_digits, k_symbols };
    for (int s = 0; s < 4; s++) {
        if (!(classes & (1u << s))) continue;
        for (const char *p = sets[s]; *p; p++) alphabet[an++] = *p;
    }
    /* Largest multiple of an that fits a byte: bytes at or above it are
     * thrown away, so every character is equally likely. */
    unsigned limit = 256u - (256u % (unsigned)an);

    uint8_t pool[64];
    size_t pool_n = 0;
    int rc = 0;
    /* A candidate missing one of the chosen classes is thrown away whole
     * (not patched), which keeps the result uniform over all valid
     * passwords. With 8 or more characters this needs few rounds. */
    for (int round = 0; round < 1000; round++) {
        size_t n = 0;
        unsigned draws = 0;
        while (n < length) {
            if (pool_n == 0) {
                if (entropy(pool, sizeof(pool)) != 0) { rc = -2; break; }
                pool_n = sizeof(pool);
            }
            uint8_t b = pool[--pool_n];
            if (++draws > 100000u) { rc = -2; break; }       /* a stuck source, not bad luck */
            if (b >= limit) continue;
            out[n++] = alphabet[b % an];
        }
        if (rc != 0) break;
        out[length] = '\0';
        unsigned have = 0;
        for (size_t i = 0; i < length; i++) {
            char ch = out[i];
            if (ch >= 'a' && ch <= 'z') have |= NXPW_GEN_LOWER;
            else if (ch >= 'A' && ch <= 'Z') have |= NXPW_GEN_UPPER;
            else if (ch >= '0' && ch <= '9') have |= NXPW_GEN_DIGITS;
            else have |= NXPW_GEN_SYMBOLS;
        }
        if (have == classes) {
            nxpw_wipe(pool, sizeof(pool));
            return 0;
        }
        rc = -2;                                           /* until a later round succeeds */
        if (round + 1 < 1000) rc = 0;
    }
    nxpw_wipe(pool, sizeof(pool));
    nxpw_wipe(out, cap);
    return rc != 0 ? rc : -2;
}
