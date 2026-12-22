/*
 * NeolyxOS - local account store (see nxaccount.h)
 *
 * Security rules this file keeps:
 *   - The password is read only by nxc_pbkdf2_sha256; it is never copied.
 *   - Derived hashes, salts and the file buffer are wiped before return.
 *   - Log lines carry the account name and the outcome, never a password,
 *     hint, salt or hash.
 *   - Hash comparison is constant time (nxc_ct_equal).
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include "nxaccount.h"
#include "nxpassword.h"
#include "nxsec_platform.h"
#include "nxcrypto/pbkdf2.h"
#include "nxcrypto/sha2.h"
#include "nxcrypto/common.h"

/* One parsed record, secrets included. Always wiped after use. */
typedef struct {
    nxacct_info_t info;
    uint32_t      iterations;
    uint8_t       salt[NXACCT_SALT_LEN];
    uint8_t       hash[NXACCT_HASH_LEN];
} acct_rec_t;

typedef struct {
    acct_rec_t rec[NXACCT_MAX];
    int        n;
} acct_db_t;

/* Large buffers live here, not on the desktop's stack. One caller at a
 * time: the desktop is single-threaded. */
static acct_db_t g_db;
static char      g_text[NXACCT_FILE_MAX + 1];
static int       g_from_backup;     /* the last db_load used the backup */

/* ============ Small helpers ============ */

static size_t a_strlen(const char *s) {
    size_t n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

static int a_streq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static void a_copy(char *dst, const char *src, size_t cap) {
    size_t i = 0;
    if (!dst || cap == 0) return;
    if (src) while (src[i] && i + 1 < cap) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

static char a_lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }

static int contains_ci(const char *hay, size_t hn, const char *needle, size_t nn) {
    if (!hay || !needle || nn == 0 || nn > hn) return 0;
    for (size_t i = 0; i + nn <= hn; i++) {
        size_t k = 0;
        while (k < nn && a_lower(hay[i + k]) == a_lower(needle[k])) k++;
        if (k == nn) return 1;
    }
    return 0;
}

static void acct_log(const char *a, const char *b) {
    char line[160];
    size_t n = 0;
    const char *parts[3] = { "[ACCOUNT] ", a, b };
    for (int i = 0; i < 3; i++)
        for (const char *p = parts[i]; p && *p && n + 1 < sizeof(line); p++) line[n++] = *p;
    line[n] = '\0';
    nxsec_log(line);
}

static void db_wipe(void) {
    nxc_memzero(&g_db, sizeof(g_db));
}

static void text_wipe(void) {
    nxc_memzero(g_text, sizeof(g_text));
}

/* ============ Field rules ============ */

static const char *const k_reserved[] = {
    "root", "admin", "administrator", "system", "guest", "daemon",
    "nobody", "kernel", "neolyx", "setup", "user", "users",
};

const char *nxacct_check_name(const char *s) {
    size_t n = a_strlen(s);
    if (n == 0) return "Enter an account name.";
    if (n > NXACCT_NAME_CAP - 1) return "Use 31 characters or fewer.";
    if (!(s[0] >= 'a' && s[0] <= 'z')) return "Start with a lowercase letter.";
    for (size_t i = 0; i < n; i++) {
        char ch = s[i];
        int ok = (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
                 ch == '.' || ch == '_' || ch == '-';
        if (!ok) return "Use lowercase letters, numbers, . _ or -";
    }
    for (size_t i = 0; i < sizeof(k_reserved) / sizeof(k_reserved[0]); i++)
        if (a_streq(s, k_reserved[i])) return "That name is reserved by the system.";
    return 0;
}

/* Printable 7-bit ASCII, at most cap - 1 bytes. Empty allowed only when
 * allow_empty. '=' and '[' at the start are fine: values run to the end of
 * the line and only key lines are parsed. */
static int text_ok(const char *s, size_t cap, int allow_empty) {
    size_t n = a_strlen(s);
    if (n == 0) return allow_empty;
    if (n > cap - 1) return 0;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)s[i] < 0x20 || (unsigned char)s[i] > 0x7E) return 0;
    /* Leading or trailing spaces would not survive the trim on read. */
    if (s[0] == ' ' || s[n - 1] == ' ') return 0;
    return 1;
}

/* ============ Hex ============ */

static const char k_hex[] = "0123456789abcdef";

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;   /* upper case is not written, so it is not accepted */
}

static int hex_decode(const char *s, size_t sn, uint8_t *out, size_t n) {
    if (sn != 2 * n) return -1;
    for (size_t i = 0; i < n; i++) {
        int hi = hex_val(s[2 * i]), lo = hex_val(s[2 * i + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (uint8_t)(hi << 4 | lo);
    }
    return 0;
}

/* ============ Writer ============ */

typedef struct { char *buf; size_t cap, len; int overflow; } wbuf_t;

static void w_str(wbuf_t *w, const char *s) {
    while (s && *s) {
        if (w->len + 1 >= w->cap) { w->overflow = 1; return; }
        w->buf[w->len++] = *s++;
    }
    w->buf[w->len] = '\0';
}

static void w_hex(wbuf_t *w, const uint8_t *p, size_t n) {
    char pair[3] = { 0, 0, 0 };
    for (size_t i = 0; i < n; i++) {
        pair[0] = k_hex[p[i] >> 4];
        pair[1] = k_hex[p[i] & 15];
        w_str(w, pair);
    }
    nxc_memzero(pair, sizeof(pair));
}

static void w_u32(wbuf_t *w, uint32_t v) {
    char d[11];
    int i = 10;
    d[i] = '\0';
    do { d[--i] = (char)('0' + v % 10); v /= 10; } while (v && i > 0);
    w_str(w, &d[i]);
}

static void w_kv(wbuf_t *w, const char *k, const char *v) {
    w_str(w, k); w_str(w, " = "); w_str(w, v); w_str(w, "\n");
}

/* Serialize g_db into g_text. Returns the length, or 0 on overflow. */
static size_t db_serialize(void) {
    wbuf_t w = { g_text, sizeof(g_text), 0, 0 };
    g_text[0] = '\0';
    w_str(&w, "# NeolyxOS accounts. Written by the desktop; do not edit.\n");
    w_kv(&w, "version", "1");
    for (int i = 0; i < g_db.n; i++) {
        const acct_rec_t *r = &g_db.rec[i];
        w_str(&w, "[account]\n");
        w_kv(&w, "name", r->info.name);
        w_kv(&w, "full_name", r->info.full_name);
        w_kv(&w, "hint", r->info.hint);
        w_kv(&w, "admin", r->info.admin ? "true" : "false");
        w_kv(&w, "kdf", "pbkdf2-sha256");
        w_str(&w, "iterations = "); w_u32(&w, r->iterations); w_str(&w, "\n");
        w_str(&w, "salt = "); w_hex(&w, r->salt, NXACCT_SALT_LEN); w_str(&w, "\n");
        w_str(&w, "hash = "); w_hex(&w, r->hash, NXACCT_HASH_LEN); w_str(&w, "\n");
    }
    if (w.overflow) return 0;
    uint8_t digest[NXC_SHA256_DIGEST_LEN];
    if (nxc_sha256(g_text, w.len, digest) != NXC_OK) return 0;
    w_str(&w, "check = ");
    w_hex(&w, digest, sizeof(digest));
    w_str(&w, "\n");
    nxc_memzero(digest, sizeof(digest));
    return w.overflow ? 0 : w.len;
}

/* ============ Parser ============ */

/* Which fields a record has seen. */
enum { F_NAME = 1, F_FULL = 2, F_HINT = 4, F_ADMIN = 8, F_KDF = 16, F_ITER = 32,
       F_SALT = 64, F_HASH = 128, F_ALL = 255 };

static int parse_u32(const char *s, size_t n, uint32_t *out) {
    if (n == 0 || n > 10) return -1;
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return -1;
        v = v * 10 + (uint64_t)(s[i] - '0');
    }
    if (v > 0xFFFFFFFFu) return -1;
    *out = (uint32_t)v;
    return 0;
}

/* Copy value [v, v+vn) into dst (cap) as a C string; -1 when it does not fit. */
static int take_text(char *dst, size_t cap, const char *v, size_t vn) {
    if (vn > cap - 1) return -1;
    for (size_t i = 0; i < vn; i++) dst[i] = v[i];
    dst[vn] = '\0';
    return 0;
}

static int key_is(const char *k, size_t kn, const char *want) {
    size_t i = 0;
    for (; i < kn; i++) if (want[i] != k[i]) return 0;
    return want[i] == '\0';
}

/* Parse g_text[0..len) into g_db. NXACCT_OK or NXACCT_ERR_CORRUPT. */
static int db_parse(size_t len) {
    db_wipe();
    /* The last line must be "check = <hex>" over everything before it. */
    if (len < 2 || g_text[len - 1] != '\n') return NXACCT_ERR_CORRUPT;
    size_t last = len - 1;
    while (last > 0 && g_text[last - 1] != '\n') last--;
    static const char ck[] = "check = ";
    for (size_t i = 0; i < sizeof(ck) - 1; i++)
        if (last + i >= len || g_text[last + i] != ck[i]) return NXACCT_ERR_CORRUPT;
    uint8_t want[NXC_SHA256_DIGEST_LEN], got[NXC_SHA256_DIGEST_LEN];
    if (hex_decode(&g_text[last + sizeof(ck) - 1], len - 1 - (last + sizeof(ck) - 1),
                   want, sizeof(want)) != 0) return NXACCT_ERR_CORRUPT;
    if (nxc_sha256(g_text, last, got) != NXC_OK) return NXACCT_ERR_CORRUPT;
    int same = nxc_ct_equal(want, got, sizeof(want));
    nxc_memzero(got, sizeof(got));
    if (!same) return NXACCT_ERR_CORRUPT;

    int version_seen = 0;
    int cur = -1;
    unsigned seen = 0;
    size_t p = 0;
    while (p < last) {
        size_t e = p;
        while (e < last && g_text[e] != '\n') e++;
        const char *ln = &g_text[p];
        size_t n = e - p;
        p = e + 1;
        if (n == 0 || ln[0] == '#') continue;
        for (size_t i = 0; i < n; i++)
            if ((unsigned char)ln[i] < 0x20 || (unsigned char)ln[i] > 0x7E) return NXACCT_ERR_CORRUPT;
        if (n == 9 && key_is(ln, n, "[account]")) {
            if (!version_seen) return NXACCT_ERR_CORRUPT;
            if (cur >= 0 && seen != F_ALL) return NXACCT_ERR_CORRUPT;
            if (g_db.n >= NXACCT_MAX) return NXACCT_ERR_CORRUPT;
            cur = g_db.n++;
            seen = 0;
            continue;
        }
        /* key = value: the separator is the first " = ". */
        size_t s = 0;
        while (s + 3 <= n && !(ln[s] == ' ' && ln[s + 1] == '=' && ln[s + 2] == ' ')) s++;
        if (s + 3 > n) {
            /* "hint = " with an empty value ends in " =" after trimming by editors; we write "hint = ". */
            return NXACCT_ERR_CORRUPT;
        }
        const char *k = ln, *v = ln + s + 3;
        size_t kn = s, vn = n - s - 3;
        if (cur < 0) {
            if (key_is(k, kn, "version") && vn == 1 && v[0] == '1' && !version_seen) { version_seen = 1; continue; }
            return NXACCT_ERR_CORRUPT;
        }
        acct_rec_t *r = &g_db.rec[cur];
        unsigned bit;
        if (key_is(k, kn, "name")) {
            bit = F_NAME;
            if (take_text(r->info.name, sizeof(r->info.name), v, vn) || nxacct_check_name(r->info.name))
                return NXACCT_ERR_CORRUPT;
        } else if (key_is(k, kn, "full_name")) {
            bit = F_FULL;
            if (take_text(r->info.full_name, sizeof(r->info.full_name), v, vn) ||
                !text_ok(r->info.full_name, sizeof(r->info.full_name), 0)) return NXACCT_ERR_CORRUPT;
        } else if (key_is(k, kn, "hint")) {
            bit = F_HINT;
            if (take_text(r->info.hint, sizeof(r->info.hint), v, vn) ||
                !text_ok(r->info.hint, sizeof(r->info.hint), 1)) return NXACCT_ERR_CORRUPT;
        } else if (key_is(k, kn, "admin")) {
            bit = F_ADMIN;
            if (vn == 4 && key_is(v, vn, "true")) r->info.admin = 1;
            else if (vn == 5 && key_is(v, vn, "false")) r->info.admin = 0;
            else return NXACCT_ERR_CORRUPT;
        } else if (key_is(k, kn, "kdf")) {
            bit = F_KDF;
            if (!(vn == 13 && key_is(v, vn, "pbkdf2-sha256"))) return NXACCT_ERR_CORRUPT;
        } else if (key_is(k, kn, "iterations")) {
            bit = F_ITER;
            if (parse_u32(v, vn, &r->iterations) ||
                r->iterations < NXACCT_MIN_ITERATIONS || r->iterations > NXACCT_MAX_ITERATIONS)
                return NXACCT_ERR_CORRUPT;
        } else if (key_is(k, kn, "salt")) {
            bit = F_SALT;
            if (hex_decode(v, vn, r->salt, NXACCT_SALT_LEN)) return NXACCT_ERR_CORRUPT;
        } else if (key_is(k, kn, "hash")) {
            bit = F_HASH;
            if (hex_decode(v, vn, r->hash, NXACCT_HASH_LEN)) return NXACCT_ERR_CORRUPT;
        } else {
            return NXACCT_ERR_CORRUPT;
        }
        if (seen & bit) return NXACCT_ERR_CORRUPT;     /* a key given twice */
        seen |= bit;
    }
    if (!version_seen) return NXACCT_ERR_CORRUPT;
    if (cur >= 0 && seen != F_ALL) return NXACCT_ERR_CORRUPT;
    /* Names are unique. */
    for (int i = 0; i < g_db.n; i++)
        for (int j = i + 1; j < g_db.n; j++)
            if (a_streq(g_db.rec[i].info.name, g_db.rec[j].info.name)) return NXACCT_ERR_CORRUPT;
    return NXACCT_OK;
}

/* Load one copy into g_db. NXACCT_OK, NOT_FOUND, IO or CORRUPT. g_text is
 * wiped before return. */
static int load_file(const char *path) {
    size_t len = 0;
    db_wipe();
    int rc = nxsec_file_read(path, g_text, NXACCT_FILE_MAX, &len);
    if (rc == NXSEC_IO_NOT_FOUND) { text_wipe(); return NXACCT_ERR_NOT_FOUND; }
    if (rc == NXSEC_IO_TOO_LARGE) { text_wipe(); return NXACCT_ERR_CORRUPT; }
    if (rc != NXSEC_IO_OK) { text_wipe(); return NXACCT_ERR_IO; }
    g_text[len] = '\0';
    rc = db_parse(len);
    text_wipe();
    if (rc != NXACCT_OK) db_wipe();
    return rc;
}

/* Load the store: the main file, or the backup when that one is no good.
 * With no good copy the answer is the main file's status, except that a bad
 * backup next to a missing main file is reported: there was an account, so
 * this must not look like a new computer. */
static int db_load(void) {
    g_from_backup = 0;
    int rc = load_file(NXACCT_PATH);
    if (rc == NXACCT_OK) return rc;
    int b = load_file(NXACCT_BACKUP_PATH);
    if (b == NXACCT_OK && g_db.n > 0) {
        g_from_backup = 1;
        acct_log("WARNING: using the backup copy, account file is unusable: ", nxacct_status_str(rc));
        return NXACCT_OK;
    }
    db_wipe();
    if (b == NXACCT_OK) b = NXACCT_ERR_CORRUPT;     /* a store without accounts is never written */
    return rc == NXACCT_ERR_NOT_FOUND ? b : rc;
}

/* Write g_db to one copy. g_text is wiped before return. */
static int save_file(const char *path) {
    size_t len = db_serialize();
    int io = len ? nxsec_file_write(path, g_text, len) : NXSEC_IO_ERROR;
    text_wipe();
    return io == NXSEC_IO_OK ? NXACCT_OK : NXACCT_ERR_IO;
}

/* ============ Public ============ */

static int derive(const char *pw, size_t len, const uint8_t *salt, uint32_t iter, uint8_t *out) {
    int rc = nxc_pbkdf2_sha256(pw, len, salt, NXACCT_SALT_LEN, iter, out, NXACCT_HASH_LEN);
    return rc == NXC_OK ? NXACCT_OK : NXACCT_ERR_CRYPTO;
}

int nxacct_create_first(const char *name, const char *full_name,
                        const char *password, size_t password_len,
                        const char *hint, nxacct_entropy_fn entropy) {
    if (!name || !full_name || !password || !entropy) return NXACCT_ERR_INVALID;
    if (!hint) hint = "";
    if (nxacct_check_name(name)) { acct_log("create refused: invalid account name", ""); return NXACCT_ERR_INVALID; }
    if (!text_ok(full_name, NXACCT_TEXT_CAP, 0) || !text_ok(hint, NXACCT_TEXT_CAP, 1)) {
        acct_log("create refused: invalid full name or hint", "");
        return NXACCT_ERR_INVALID;
    }
    if (password_len == 0 || password_len > NXACCT_PASSWORD_MAX) {
        acct_log("create refused: password length out of range", "");
        return NXACCT_ERR_POLICY;
    }
    if (nxpw_policy_check(password, password_len, name, full_name)) {
        acct_log("create refused: password does not meet the policy", "");
        return NXACCT_ERR_POLICY;
    }
    if (contains_ci(hint, a_strlen(hint), password, password_len)) {
        acct_log("create refused: hint contains the password", "");
        return NXACCT_ERR_INVALID;
    }

    /* First-run only: never replace or add to an existing store here. */
    int rc = db_load();
    if (rc == NXACCT_OK) {
        int n = g_db.n;
        db_wipe();
        if (n > 0) { acct_log("create refused: an account already exists", ""); return NXACCT_ERR_EXISTS; }
    } else if (rc != NXACCT_ERR_NOT_FOUND) {
        acct_log("create refused: existing account file unusable: ", nxacct_status_str(rc));
        return rc;
    }

    db_wipe();
    acct_rec_t *r = &g_db.rec[0];
    a_copy(r->info.name, name, sizeof(r->info.name));
    a_copy(r->info.full_name, full_name, sizeof(r->info.full_name));
    a_copy(r->info.hint, hint, sizeof(r->info.hint));
    r->info.admin = 1;
    r->iterations = NXACCT_ITERATIONS;
    if (entropy(r->salt, NXACCT_SALT_LEN) != 0) {
        db_wipe();
        acct_log("create failed: no random bytes for the salt", "");
        return NXACCT_ERR_RANDOM;
    }
    rc = derive(password, password_len, r->salt, r->iterations, r->hash);
    if (rc != NXACCT_OK) { db_wipe(); acct_log("create failed: key derivation", ""); return rc; }
    g_db.n = 1;

    size_t len = db_serialize();
    db_wipe();
    if (len == 0) { text_wipe(); acct_log("create failed: record too large", ""); return NXACCT_ERR_INVALID; }
    int io = nxsec_file_write(NXACCT_PATH, g_text, len);
    text_wipe();
    if (io != NXSEC_IO_OK) { acct_log("create failed: cannot write ", NXACCT_PATH); return NXACCT_ERR_IO; }

    /* Read it back through the parser: what is on disk must load. */
    rc = db_load();
    int found = rc == NXACCT_OK && !g_from_backup && g_db.n == 1 && a_streq(g_db.rec[0].info.name, name);
    if (found && save_file(NXACCT_BACKUP_PATH) != NXACCT_OK)
        acct_log("WARNING: no backup copy yet, cannot write ", NXACCT_BACKUP_PATH);
    db_wipe();
    if (!found) {
        acct_log("create failed: saved file does not load: ", nxacct_status_str(rc == NXACCT_OK ? NXACCT_ERR_CORRUPT : rc));
        return rc == NXACCT_OK ? NXACCT_ERR_CORRUPT : rc;
    }
    acct_log("created administrator account ", name);
    return NXACCT_OK;
}

/* The check in progress. As secret as the password: wiped as soon as there
 * is an answer. */
static struct {
    nxc_pbkdf2_ctx kdf;
    uint8_t want[NXACCT_HASH_LEN];
    char    name[NXACCT_NAME_CAP];      /* for the log line */
    int     known;                      /* the account exists */
    int     active;
} g_vf;

void nxacct_verify_cancel(void) {
    nxc_memzero(&g_vf, sizeof(g_vf));
}

int nxacct_verify_begin(const char *name, const char *password, size_t password_len) {
    nxacct_verify_cancel();
    if (!name || !password || password_len == 0 || password_len > NXACCT_PASSWORD_MAX)
        return NXACCT_ERR_DENIED;
    int rc = db_load();
    if (rc == NXACCT_ERR_NOT_FOUND) return NXACCT_ERR_NOT_FOUND;
    if (rc != NXACCT_OK) { acct_log("verify: account file unusable: ", nxacct_status_str(rc)); return rc; }
    int idx = -1;
    for (int i = 0; i < g_db.n; i++)
        if (a_streq(g_db.rec[i].info.name, name)) { idx = i; break; }
    /* Unknown name: still run one derivation, so time does not tell. */
    static const uint8_t k_dummy_salt[NXACCT_SALT_LEN] = { 0 };
    const uint8_t *salt = idx >= 0 ? g_db.rec[idx].salt : k_dummy_salt;
    uint32_t iter = idx >= 0 ? g_db.rec[idx].iterations : NXACCT_ITERATIONS;
    int k = nxc_pbkdf2_begin(&g_vf.kdf, NXC_HASH_SHA256, password, password_len, salt, NXACCT_SALT_LEN, iter);
    if (idx >= 0) for (size_t i = 0; i < NXACCT_HASH_LEN; i++) g_vf.want[i] = g_db.rec[idx].hash[i];
    db_wipe();
    if (k != NXC_OK) {
        nxacct_verify_cancel();
        acct_log("verify: key derivation failed", "");
        return NXACCT_ERR_CRYPTO;
    }
    a_copy(g_vf.name, name, sizeof(g_vf.name));
    g_vf.known = idx >= 0;
    g_vf.active = 1;
    return NXACCT_PENDING;
}

int nxacct_verify_step(uint32_t max_iterations) {
    if (!g_vf.active) return NXACCT_ERR_INVALID;
    uint32_t left = 0;
    int k = nxc_pbkdf2_step(&g_vf.kdf, max_iterations, &left);
    if (k == NXC_OK && left > 0) return NXACCT_PENDING;
    uint8_t got[NXACCT_HASH_LEN];
    if (k == NXC_OK) k = nxc_pbkdf2_finish(&g_vf.kdf, got, sizeof(got));
    int rc;
    if (k != NXC_OK) {
        acct_log("verify: key derivation failed", "");
        rc = NXACCT_ERR_CRYPTO;
    } else if (nxc_ct_equal(got, g_vf.want, NXACCT_HASH_LEN) && g_vf.known) {
        acct_log("verified ", g_vf.name);
        rc = NXACCT_OK;
    } else {
        acct_log("verify failed for ", g_vf.name);
        rc = NXACCT_ERR_DENIED;
    }
    nxc_memzero(got, sizeof(got));
    nxacct_verify_cancel();
    return rc;
}

int nxacct_verify(const char *name, const char *password, size_t password_len) {
    int rc = nxacct_verify_begin(name, password, password_len);
    while (rc == NXACCT_PENDING) rc = nxacct_verify_step(0xFFFFFFFFu);
    return rc;
}

int nxacct_list(nxacct_info_t *out, int max, int *count) {
    if (!out || max <= 0 || !count) return NXACCT_ERR_INVALID;
    *count = 0;
    int rc = db_load();
    if (rc != NXACCT_OK) { db_wipe(); return rc; }
    int n = g_db.n < max ? g_db.n : max;
    for (int i = 0; i < n; i++) out[i] = g_db.rec[i].info;
    *count = n;
    db_wipe();
    return NXACCT_OK;
}

int nxacct_using_backup(void) { return g_from_backup; }

/* Load one copy and take the SHA-256 of its text, to compare the two. */
static int copy_digest(const char *path, uint8_t *digest) {
    int rc = load_file(path);
    if (rc != NXACCT_OK) return rc;
    size_t len = db_serialize();
    if (g_db.n == 0 || len == 0) rc = NXACCT_ERR_CORRUPT;
    else if (nxc_sha256(g_text, len, digest) != NXC_OK) rc = NXACCT_ERR_CRYPTO;
    text_wipe();
    return rc;
}

int nxacct_sync_copies(void) {
    uint8_t dm[NXC_SHA256_DIGEST_LEN], db[NXC_SHA256_DIGEST_LEN];
    int m = copy_digest(NXACCT_PATH, dm);
    int b = copy_digest(NXACCT_BACKUP_PATH, db);
    int same = m == NXACCT_OK && b == NXACCT_OK && nxc_ct_equal(dm, db, sizeof(dm));
    nxc_memzero(dm, sizeof(dm));
    nxc_memzero(db, sizeof(db));
    int rc;
    if (same) {
        rc = NXACCT_OK;
    } else if (m == NXACCT_OK) {
        rc = load_file(NXACCT_PATH);
        if (rc == NXACCT_OK) rc = save_file(NXACCT_BACKUP_PATH);
        acct_log(rc == NXACCT_OK ? "backup copy written: " : "ERROR: cannot write the backup copy: ",
                 NXACCT_BACKUP_PATH);
    } else if (b == NXACCT_OK && (m == NXACCT_ERR_NOT_FOUND || m == NXACCT_ERR_CORRUPT)) {
        rc = save_file(NXACCT_PATH);                /* g_db still holds the backup */
        acct_log(rc == NXACCT_OK ? "account file repaired from the backup copy: "
                                 : "ERROR: cannot repair the account file: ", NXACCT_PATH);
    } else {
        rc = m;
        acct_log("ERROR: account file not repaired: ", nxacct_status_str(m));
    }
    db_wipe();
    return rc;
}

const char *nxacct_status_str(int s) {
    switch (s) {
        case NXACCT_PENDING:       return "pending";
        case NXACCT_OK:            return "ok";
        case NXACCT_ERR_INVALID:   return "invalid";
        case NXACCT_ERR_POLICY:    return "password policy";
        case NXACCT_ERR_EXISTS:    return "exists";
        case NXACCT_ERR_NOT_FOUND: return "not found";
        case NXACCT_ERR_DENIED:    return "denied";
        case NXACCT_ERR_IO:        return "i/o error";
        case NXACCT_ERR_CORRUPT:   return "corrupt";
        case NXACCT_ERR_RANDOM:    return "no random";
        case NXACCT_ERR_CRYPTO:    return "crypto";
        default:                   return "unknown";
    }
}

const char *nxacct_status_message(int s) {
    switch (s) {
        case NXACCT_OK:            return "Your account was created.";
        case NXACCT_ERR_INVALID:   return "Some account details aren't valid. Check them and try again.";
        case NXACCT_ERR_POLICY:    return "The password doesn't meet the password rules. Choose another.";
        case NXACCT_ERR_EXISTS:    return "This computer already has an account.";
        case NXACCT_ERR_DENIED:    return "The password is incorrect.";
        case NXACCT_ERR_IO:        return "Your account couldn't be saved to the disk.";
        case NXACCT_ERR_CORRUPT:   return "The saved account file is damaged.";
        case NXACCT_ERR_RANDOM:    return "The system couldn't make a secure random value.";
        case NXACCT_ERR_CRYPTO:    return "The password couldn't be processed.";
        default:                   return "Your account couldn't be created.";
    }
}
