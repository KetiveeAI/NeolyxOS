/*
 * NeolyxOS - per-app policy store (see nxpolicy.h)
 *
 * File format, version 1 (text, 7-bit ASCII, "\n" line ends):
 *
 *   nxpolicy 1
 *   # comment
 *   rule <permission> <allow|ask|deny> <app id>
 *   ...
 *   checksum crc32 <8 lowercase hex digits>
 *
 * Only overrides are stored: a permission with no rule has its class
 * default, so changing a default in a later release reaches every app
 * the user did not decide about. The checksum line is last and covers
 * every byte before it (CRC-32, IEEE 802.3), so a truncated or
 * hand-edited file is detected. It is an integrity check against
 * accidents, not against an attacker: the protection against apps is
 * that only system processes may write /System/Config.
 *
 * Parsing is strict: any byte outside printable ASCII and "\n", a line
 * over NXPOLICY_LINE_MAX, a bad state, a malformed app id, a duplicate
 * rule, a rule for a system view, more than NXPOLICY_MAX_APPS apps or a
 * wrong checksum rejects the whole file. Two things are skipped with a
 * log line so a file from a newer minor release still loads: a line
 * whose first word is not known, and a rule for a permission this build
 * does not know.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include "nxpolicy.h"
#include "nxsec_platform.h"

#define OV_NONE 0xFFu

typedef struct {
    int              used;
    int              registered;
    nxpolicy_class_t cls;
    char             id[NXPOLICY_ID_MAX];
    char             name[NXPOLICY_NAME_MAX];
    uint8_t          ov[NXPERM_COUNT];      /* nxpolicy_state_t or OV_NONE */
} app_t;

static app_t g_apps[NXPOLICY_MAX_APPS];
static int   g_loaded;
static int   g_load_rc;
static int   g_unsaved;       /* a save failed: the file still has older rules */
static int   g_loading;

static nxpolicy_denial_t g_denials[NXPOLICY_DENIALS];
static int g_denial_head;       /* index of the newest */
static int g_denial_count;

/* ============ Small helpers (no libc) ============ */

static size_t p_len(const char *s) {
    size_t n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

static int p_eq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

/* Compare a length-delimited word with a NUL-terminated one. */
static int p_eqn(const char *a, size_t an, const char *b) {
    size_t i = 0;
    for (; i < an; i++) {
        if (!b[i] || a[i] != b[i]) return 0;
    }
    return b[i] == '\0';
}

static void p_copy(char *dst, const char *src, size_t cap) {
    size_t i = 0;
    if (!dst || cap == 0) return;
    if (src) {
        for (; src[i] && i + 1 < cap; i++) dst[i] = src[i];
    }
    dst[i] = '\0';
}

typedef struct { char *buf; size_t cap, len; int overflow; } sb_t;

static void sb_put(sb_t *b, const char *s) {
    if (!s) return;
    for (; *s; s++) {
        if (b->len + 1 >= b->cap) { b->overflow = 1; return; }
        b->buf[b->len++] = *s;
    }
    b->buf[b->len] = '\0';
}

static void sb_dec(sb_t *b, uint64_t v) {
    char tmp[24];
    int n = 0;
    do { tmp[n++] = (char)('0' + (int)(v % 10u)); v /= 10u; } while (v && n < 22);
    char out[24];
    int i = 0;
    while (n > 0) out[i++] = tmp[--n];
    out[i] = '\0';
    sb_put(b, out);
}

static void sb_hex32(sb_t *b, uint32_t v) {
    static const char hex[] = "0123456789abcdef";
    char out[9];
    for (int i = 0; i < 8; i++) out[i] = hex[(v >> (28 - 4 * i)) & 0xFu];
    out[8] = '\0';
    sb_put(b, out);
}

static uint32_t crc32_ieee(const char *p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= (uint8_t)p[i];
        for (int k = 0; k < 8; k++) c = (c & 1u) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
    }
    return c ^ 0xFFFFFFFFu;
}

static void plog(const char *a, const char *b, const char *c) {
    char line[320];
    sb_t s = { line, sizeof(line), 0, 0 };
    line[0] = '\0';
    sb_put(&s, "[POLICY] ");
    sb_put(&s, a);
    sb_put(&s, b);
    sb_put(&s, c);
    nxsec_log(line);
}

/* ============ Names and defaults ============ */

static const char *const k_perm_key[NXPERM_COUNT] = {
    "files", "network", "audio-out", "microphone", "camera",
    "bus-talk", "bus-service", "notifications", "shell-open", "background",
};

static const char *const k_perm_title[NXPERM_COUNT] = {
    "Files outside its own folder",
    "Network",
    "Play sound",
    "Microphone",
    "Camera",
    "Talk to other apps",
    "Offer a system-wide service",
    "Notifications",
    "Open other apps and files",
    "Run in the background",
};

static const char *const k_state_key[3] = { "allow", "ask", "deny" };

/* Rows: class. Columns: permission, in enum order. */
#define A NXPOLICY_ALLOW
#define Q NXPOLICY_ASK
#define D NXPOLICY_DENY
static const uint8_t k_defaults[3][NXPERM_COUNT] = {
    /*                files net audio mic cam talk service notify open background */
    /* system view */ { A,   A,  A,    A,  A,  A,   A,      A,     A,   A },
    /* built-in    */ { A,   Q,  A,    Q,  Q,  A,   A,      A,     A,   A },
    /* third party */ { Q,   Q,  A,    Q,  Q,  A,   Q,      A,     A,   Q },
};
#undef A
#undef Q
#undef D

static int g_bus_attached;

const char *nxpolicy_perm_key(nxpolicy_perm_t perm) {
    return ((unsigned)perm < NXPERM_COUNT) ? k_perm_key[perm] : 0;
}

const char *nxpolicy_perm_title(nxpolicy_perm_t perm) {
    return ((unsigned)perm < NXPERM_COUNT) ? k_perm_title[perm] : 0;
}

const char *nxpolicy_state_key(nxpolicy_state_t state) {
    return ((unsigned)state <= NXPOLICY_DENY) ? k_state_key[state] : 0;
}

void nxpolicy_bus_attached(int attached) {
    g_bus_attached = attached ? 1 : 0;
    plog("message bus policy callback ", g_bus_attached ? "attached" : "detached", "");
}

nxpolicy_enforcer_t nxpolicy_enforcer(nxpolicy_perm_t perm) {
    switch (perm) {
        case NXPERM_SHELL_OPEN:
            return NXPOLICY_ENFORCER_DESKTOP;
        case NXPERM_BUS_TALK:
        case NXPERM_BUS_SERVICE:
            return g_bus_attached ? NXPOLICY_ENFORCER_BUS : NXPOLICY_ENFORCER_NONE;
        default:
            return NXPOLICY_ENFORCER_NONE;
    }
}

nxpolicy_state_t nxpolicy_default(nxpolicy_class_t cls, nxpolicy_perm_t perm) {
    if ((unsigned)cls > NXPOLICY_CLASS_THIRD_PARTY || (unsigned)perm >= NXPERM_COUNT) return NXPOLICY_DENY;
    return (nxpolicy_state_t)k_defaults[cls][perm];
}

static int id_char_path(char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
           ch == '.' || ch == '_' || ch == '-' || ch == '+' || ch == ' ' || ch == '/';
}

static int id_valid_n(const char *id, size_t n) {
    if (!id || n == 0 || n >= NXPOLICY_ID_MAX) return 0;
    if (id[0] == ' ' || id[n - 1] == ' ') return 0;
    if (id[0] == '/') {
        if (n < 2 || id[n - 1] == '/') return 0;
        size_t seg = 0;                         /* start of the current component */
        for (size_t i = 1; i <= n; i++) {
            if (i < n && !id_char_path(id[i])) return 0;
            if (i == n || id[i] == '/') {
                size_t sl = i - (seg + 1);
                const char *s = id + seg + 1;
                if (sl == 0) return 0;                                  /* "//" */
                if (sl == 1 && s[0] == '.') return 0;                   /* "/./" */
                if (sl == 2 && s[0] == '.' && s[1] == '.') return 0;    /* "/../" */
                if (s[0] == ' ' || s[sl - 1] == ' ') return 0;
                seg = i;
            }
        }
        return 1;
    }
    static const char prefix[] = "view:";
    if (n <= 5) return 0;
    for (size_t i = 0; i < 5; i++) if (id[i] != prefix[i]) return 0;
    for (size_t i = 5; i < n; i++) {
        char ch = id[i];
        if (ch == '/' || !id_char_path(ch)) return 0;
    }
    return id[5] != ' ';
}

int nxpolicy_id_valid(const char *id) {
    if (!id) return 0;
    size_t n = 0;
    while (n < NXPOLICY_ID_MAX && id[n]) n++;
    return id_valid_n(id, n);
}

/* ============ Table ============ */

static app_t *find_app(const char *id) {
    for (int i = 0; i < NXPOLICY_MAX_APPS; i++)
        if (g_apps[i].used && p_eq(g_apps[i].id, id)) return &g_apps[i];
    return 0;
}

static app_t *add_app(const char *id, nxpolicy_class_t cls) {
    for (int i = 0; i < NXPOLICY_MAX_APPS; i++) {
        app_t *a = &g_apps[i];
        if (a->used) continue;
        a->used = 1;
        a->registered = 0;
        a->cls = cls;
        p_copy(a->id, id, sizeof(a->id));
        p_copy(a->name, id, sizeof(a->name));
        for (int k = 0; k < NXPERM_COUNT; k++) a->ov[k] = OV_NONE;
        return a;
    }
    return 0;
}

static int app_overrides(const app_t *a) {
    int n = 0;
    for (int k = 0; k < NXPERM_COUNT; k++) if (a->ov[k] != OV_NONE) n++;
    return n;
}

/* An unregistered app with no override left carries no information. */
static void drop_if_empty(app_t *a) {
    if (a && a->used && !a->registered && app_overrides(a) == 0) a->used = 0;
}

void nxpolicy_reset_store(void) {
    for (int i = 0; i < NXPOLICY_MAX_APPS; i++) g_apps[i].used = 0;
    g_loaded = 0;
    g_load_rc = 0;
    g_unsaved = 0;
    g_loading = 0;
    g_bus_attached = 0;
    nxpolicy_clear_denials();
}

int nxpolicy_register(const char *id, const char *name, nxpolicy_class_t cls) {
    if (!nxpolicy_id_valid(id) || (unsigned)cls > NXPOLICY_CLASS_THIRD_PARTY) return NXPOLICY_ERR_ARG;
    app_t *a = find_app(id);
    if (!a) a = add_app(id, cls);
    if (!a) {
        plog("cannot register ", id, ": app table full");
        return NXPOLICY_ERR_FULL;
    }
    a->registered = 1;
    a->cls = cls;
    if (name && name[0]) p_copy(a->name, name, sizeof(a->name));
    if (cls == NXPOLICY_CLASS_SYSTEM_VIEW && app_overrides(a) > 0) {
        /* A file loaded before registration cannot restrict a system view. */
        for (int k = 0; k < NXPERM_COUNT; k++) a->ov[k] = OV_NONE;
        plog("ignored stored rules for system view ", id, "");
    }
    return NXPOLICY_OK;
}

/* ============ Serialise ============ */

int nxpolicy_serialize(char *out, size_t cap, size_t *len) {
    if (!out || !len || cap < 64) return NXPOLICY_ERR_ARG;
    sb_t b = { out, cap, 0, 0 };
    out[0] = '\0';
    sb_put(&b, "nxpolicy ");
    sb_dec(&b, NXPOLICY_VERSION);
    sb_put(&b, "\n# NeolyxOS app policy. Change it in System Settings > App Permissions.\n");
    for (int i = 0; i < NXPOLICY_MAX_APPS; i++) {
        const app_t *a = &g_apps[i];
        if (!a->used || a->cls == NXPOLICY_CLASS_SYSTEM_VIEW) continue;
        for (int k = 0; k < NXPERM_COUNT; k++) {
            if (a->ov[k] == OV_NONE) continue;
            sb_put(&b, "rule ");
            sb_put(&b, k_perm_key[k]);
            sb_put(&b, " ");
            sb_put(&b, k_state_key[a->ov[k]]);
            sb_put(&b, " ");
            sb_put(&b, a->id);
            sb_put(&b, "\n");
        }
    }
    if (b.overflow) return NXPOLICY_ERR_SIZE;
    uint32_t crc = crc32_ieee(out, b.len);
    sb_put(&b, "checksum crc32 ");
    sb_hex32(&b, crc);
    sb_put(&b, "\n");
    if (b.overflow || b.len > NXPOLICY_FILE_MAX) return NXPOLICY_ERR_SIZE;
    *len = b.len;
    return NXPOLICY_OK;
}

/* ============ Parse ============ */

typedef struct {
    char    id[NXPOLICY_ID_MAX];
    uint8_t ov[NXPERM_COUNT];
} parsed_t;

static parsed_t g_parsed[NXPOLICY_MAX_APPS];

/* Next space-delimited word of [*p, end). Returns its length, 0 if none. */
static size_t next_word(const char **p, const char *end, const char **word) {
    const char *s = *p;
    while (s < end && *s == ' ') s++;
    *word = s;
    while (s < end && *s != ' ') s++;
    *p = s;
    return (size_t)(s - *word);
}

static int parse_hex32(const char *s, size_t n, uint32_t *out) {
    if (n != 8) return -1;
    uint32_t v = 0;
    for (size_t i = 0; i < 8; i++) {
        char ch = s[i];
        uint32_t d;
        if (ch >= '0' && ch <= '9') d = (uint32_t)(ch - '0');
        else if (ch >= 'a' && ch <= 'f') d = (uint32_t)(ch - 'a') + 10u;
        else return -1;
        v = (v << 4) | d;
    }
    *out = v;
    return 0;
}

static int parse_fail(const char *why, int rc) {
    plog("policy file rejected: ", why, "");
    return rc;
}

int nxpolicy_parse(const char *text, size_t len) {
    if (!text) return NXPOLICY_ERR_ARG;
    if (len == 0) return parse_fail("empty file", NXPOLICY_ERR_FORMAT);
    if (len > NXPOLICY_FILE_MAX) return parse_fail("larger than the size limit", NXPOLICY_ERR_SIZE);
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)text[i];
        if (ch != '\n' && (ch < 0x20 || ch > 0x7E)) return parse_fail("byte outside printable ASCII", NXPOLICY_ERR_FORMAT);
    }
    if (text[len - 1] != '\n') return parse_fail("last line is cut short", NXPOLICY_ERR_CHECKSUM);

    int napps = 0, header = 0, sum_seen = 0;
    size_t pos = 0;
    while (pos < len) {
        size_t ls = pos;
        while (pos < len && text[pos] != '\n') pos++;
        const char *line = text + ls, *end = text + pos;
        size_t ll = pos - ls;
        pos++;                                          /* past "\n" */
        if (sum_seen) return parse_fail("data after the checksum line", NXPOLICY_ERR_FORMAT);
        if (ll > NXPOLICY_LINE_MAX) return parse_fail("line too long", NXPOLICY_ERR_FORMAT);
        if (ll == 0 || line[0] == '#') continue;

        const char *p = line, *w;
        size_t wn = next_word(&p, end, &w);
        if (!header) {
            /* First line that is not a comment: "nxpolicy <version>" */
            const char *v;
            size_t vn = next_word(&p, end, &v);
            const char *x;
            if (!p_eqn(w, wn, "nxpolicy") || vn == 0 || next_word(&p, end, &x) != 0)
                return parse_fail("missing nxpolicy header", NXPOLICY_ERR_FORMAT);
            uint32_t ver = 0;
            for (size_t i = 0; i < vn; i++) {
                if (v[i] < '0' || v[i] > '9' || vn > 6) return parse_fail("bad version", NXPOLICY_ERR_FORMAT);
                ver = ver * 10u + (uint32_t)(v[i] - '0');
            }
            if (ver != NXPOLICY_VERSION) return parse_fail("unsupported version", NXPOLICY_ERR_VERSION);
            header = 1;
            continue;
        }
        if (p_eqn(w, wn, "checksum")) {
            const char *alg, *hex, *x;
            size_t an = next_word(&p, end, &alg);
            size_t hn = next_word(&p, end, &hex);
            uint32_t want = 0;
            if (!p_eqn(alg, an, "crc32") || parse_hex32(hex, hn, &want) != 0 || next_word(&p, end, &x) != 0)
                return parse_fail("malformed checksum line", NXPOLICY_ERR_FORMAT);
            if (crc32_ieee(text, ls) != want)
                return parse_fail("checksum does not match (truncated or edited)", NXPOLICY_ERR_CHECKSUM);
            sum_seen = 1;
            continue;
        }
        if (!p_eqn(w, wn, "rule")) {
            char word[24];
            size_t cn = wn < sizeof(word) - 1 ? wn : sizeof(word) - 1;
            for (size_t i = 0; i < cn; i++) word[i] = w[i];
            word[cn] = '\0';
            plog("policy file: skipped unknown line '", word, "'");
            continue;
        }
        const char *pk, *sk;
        size_t pkn = next_word(&p, end, &pk);
        size_t skn = next_word(&p, end, &sk);
        if (pkn == 0 || skn == 0 || p >= end || *p != ' ') return parse_fail("incomplete rule", NXPOLICY_ERR_FORMAT);
        const char *id = p + 1;                         /* exactly one space, then the id to the line end */
        size_t idn = (size_t)(end - id);
        int state = -1;
        for (int s = 0; s < 3; s++) if (p_eqn(sk, skn, k_state_key[s])) state = s;
        if (state < 0) return parse_fail("rule with a state that is not allow, ask or deny", NXPOLICY_ERR_FORMAT);
        if (!id_valid_n(id, idn)) return parse_fail("rule with a malformed app id", NXPOLICY_ERR_FORMAT);
        int perm = -1;
        for (int k = 0; k < NXPERM_COUNT; k++) if (p_eqn(pk, pkn, k_perm_key[k])) perm = k;
        if (perm < 0) {
            char word[24];
            size_t cn = pkn < sizeof(word) - 1 ? pkn : sizeof(word) - 1;
            for (size_t i = 0; i < cn; i++) word[i] = pk[i];
            word[cn] = '\0';
            plog("policy file: skipped rule for unknown permission '", word, "'");
            continue;
        }
        if (id[0] != '/') return parse_fail("rule for a system view", NXPOLICY_ERR_FORMAT);
        parsed_t *e = 0;
        for (int i = 0; i < napps; i++) {
            if (p_len(g_parsed[i].id) == idn && p_eqn(id, idn, g_parsed[i].id)) { e = &g_parsed[i]; break; }
        }
        if (!e) {
            if (napps >= NXPOLICY_MAX_APPS) return parse_fail("too many apps", NXPOLICY_ERR_FORMAT);
            e = &g_parsed[napps++];
            for (size_t i = 0; i < idn; i++) e->id[i] = id[i];
            e->id[idn] = '\0';
            for (int k = 0; k < NXPERM_COUNT; k++) e->ov[k] = OV_NONE;
        }
        if (e->ov[perm] != OV_NONE) return parse_fail("duplicate rule", NXPOLICY_ERR_FORMAT);
        e->ov[perm] = (uint8_t)state;
    }
    if (!header) return parse_fail("missing nxpolicy header", NXPOLICY_ERR_FORMAT);
    if (!sum_seen) return parse_fail("no checksum line (truncated)", NXPOLICY_ERR_CHECKSUM);

    /* Rules for registered system views are refused before anything changes. */
    int unregistered = 0, free_slots = 0;
    for (int i = 0; i < NXPOLICY_MAX_APPS; i++) if (!g_apps[i].used || !g_apps[i].registered) free_slots++;
    for (int i = 0; i < napps; i++) {
        const app_t *a = find_app(g_parsed[i].id);
        if (a && a->registered) {
            if (a->cls == NXPOLICY_CLASS_SYSTEM_VIEW) return parse_fail("rule for a system view", NXPOLICY_ERR_FORMAT);
        } else {
            unregistered++;
        }
    }
    if (unregistered > free_slots) return parse_fail("too many apps", NXPOLICY_ERR_FORMAT);

    /* Commit: the file replaces every override. */
    for (int i = 0; i < NXPOLICY_MAX_APPS; i++) {
        app_t *a = &g_apps[i];
        if (!a->used) continue;
        if (!a->registered) { a->used = 0; continue; }
        for (int k = 0; k < NXPERM_COUNT; k++) a->ov[k] = OV_NONE;
    }
    for (int i = 0; i < napps; i++) {
        app_t *a = find_app(g_parsed[i].id);
        if (!a) a = add_app(g_parsed[i].id, NXPOLICY_CLASS_THIRD_PARTY);
        if (!a) return parse_fail("too many apps", NXPOLICY_ERR_FORMAT);    /* cannot happen: counted above */
        for (int k = 0; k < NXPERM_COUNT; k++) {
            /* A stored value equal to the default is not an override. */
            if (g_parsed[i].ov[k] != OV_NONE && g_parsed[i].ov[k] != k_defaults[a->cls][k]) a->ov[k] = g_parsed[i].ov[k];
        }
        drop_if_empty(a);
    }
    return NXPOLICY_OK;
}

/* ============ Load and save ============ */

static char g_io[NXPOLICY_FILE_MAX + 1];

static void clear_overrides(void) {
    for (int i = 0; i < NXPOLICY_MAX_APPS; i++) {
        app_t *a = &g_apps[i];
        if (!a->used) continue;
        if (!a->registered) { a->used = 0; continue; }
        for (int k = 0; k < NXPERM_COUNT; k++) a->ov[k] = OV_NONE;
    }
}

int nxpolicy_load(void) {
    size_t len = 0;
    g_loading = 1;
    int io = nxsec_file_read(NXPOLICY_PATH, g_io, NXPOLICY_FILE_MAX, &len);
    int rc;
    if (io == NXSEC_IO_NOT_FOUND) {
        clear_overrides();
        plog("no policy file yet; every app has its default permissions", "", "");
        rc = NXPOLICY_NO_FILE;
    } else if (io == NXSEC_IO_TOO_LARGE) {
        clear_overrides();
        rc = parse_fail("larger than the size limit; defaults in use", NXPOLICY_ERR_SIZE);
    } else if (io != NXSEC_IO_OK || len > NXPOLICY_FILE_MAX) {
        clear_overrides();
        plog("ERROR: could not read ", NXPOLICY_PATH, "; defaults in use");
        rc = NXPOLICY_ERR_IO;
    } else {
        rc = nxpolicy_parse(g_io, len);
        if (rc != NXPOLICY_OK) {
            clear_overrides();
            plog("ERROR: ", NXPOLICY_PATH, " is damaged; every app is back on its default permissions");
        } else {
            plog("loaded ", NXPOLICY_PATH, "");
        }
    }
    g_loaded = 1;
    g_load_rc = rc;
    g_unsaved = 0;
    g_loading = 0;
    return rc;
}

int nxpolicy_loaded(int *rc) {
    if (rc) *rc = g_load_rc;
    return g_loaded;
}

static void ensure_loaded(void) {
    if (!g_loaded && !g_loading) (void)nxpolicy_load();
}

int nxpolicy_save(void) {
    /* The file exists but could not be read: writing now would replace the
     * user's rules with whatever is in memory (only this session's changes). */
    if (g_loaded && (g_load_rc == NXPOLICY_ERR_IO || g_load_rc == NXPOLICY_ERR_SIZE)) {
        plog("ERROR: ", NXPOLICY_PATH, " could not be read at start; not overwritten, the change lasts until restart");
        return NXPOLICY_ERR_IO;
    }
    g_unsaved = 1;
    size_t len = 0;
    int rc = nxpolicy_serialize(g_io, sizeof(g_io), &len);
    if (rc != NXPOLICY_OK) {
        plog("ERROR: policy does not fit the file size limit; not saved", "", "");
        return rc;
    }
    if (nxsec_file_write(NXPOLICY_PATH, g_io, len) != NXSEC_IO_OK) {
        plog("ERROR: could not write ", NXPOLICY_PATH, "; the change lasts until restart");
        return NXPOLICY_ERR_IO;
    }
    g_unsaved = 0;
    return NXPOLICY_OK;
}

/* ============ Query, check, set ============ */

nxpolicy_state_t nxpolicy_query(const char *app_id, nxpolicy_perm_t perm) {
    if ((unsigned)perm >= NXPERM_COUNT) return NXPOLICY_DENY;
    ensure_loaded();
    const app_t *a = nxpolicy_id_valid(app_id) ? find_app(app_id) : 0;
    if (!a) return (nxpolicy_state_t)k_defaults[NXPOLICY_CLASS_THIRD_PARTY][perm];
    if (a->cls == NXPOLICY_CLASS_SYSTEM_VIEW) return NXPOLICY_ALLOW;
    if (a->ov[perm] != OV_NONE) return (nxpolicy_state_t)a->ov[perm];
    return (nxpolicy_state_t)k_defaults[a->cls][perm];
}

void nxpolicy_clear_denials(void) {
    g_denial_head = 0;
    g_denial_count = 0;
}

static void record_denial(const char *id, nxpolicy_perm_t perm, nxpolicy_state_t state) {
    uint64_t now = nxsec_uptime_ms();
    if (g_denial_count > 0) {
        nxpolicy_denial_t *last = &g_denials[g_denial_head];
        if (last->perm == perm && p_eq(last->id, id)) {
            last->uptime_ms = now;
            last->state = state;
            if (last->count < 0xFFFFFFFFu) last->count++;
            /* Log repeats at 2, 4, 8, ... so a looping app cannot flood the log. */
            if ((last->count & (last->count - 1u)) != 0) return;
            char what[96];
            sb_t s = { what, sizeof(what), 0, 0 };
            what[0] = '\0';
            sb_put(&s, " ");
            sb_put(&s, k_perm_key[perm]);
            sb_put(&s, " (");
            sb_dec(&s, last->count);
            sb_put(&s, " times in a row)");
            plog("refused ", id, what);
            return;
        }
        g_denial_head = (g_denial_head + 1) % NXPOLICY_DENIALS;
    }
    if (g_denial_count < NXPOLICY_DENIALS) g_denial_count++;
    nxpolicy_denial_t *d = &g_denials[g_denial_head];
    p_copy(d->id, id, sizeof(d->id));
    d->perm = perm;
    d->state = state;
    d->uptime_ms = now;
    d->count = 1;
    char what[96];
    sb_t s = { what, sizeof(what), 0, 0 };
    what[0] = '\0';
    sb_put(&s, " ");
    sb_put(&s, k_perm_key[perm]);
    sb_put(&s, state == NXPOLICY_ASK ? " (policy: ask; no prompt yet, so refused)" : " (policy: deny)");
    plog("refused ", id, what);
}

int nxpolicy_check(const char *app_id, nxpolicy_perm_t perm) {
    if ((unsigned)perm >= NXPERM_COUNT) {
        plog("refused a check for an unknown permission", "", "");
        return 0;
    }
    nxpolicy_state_t st = nxpolicy_query(app_id, perm);
    if (st == NXPOLICY_ALLOW) return 1;
    record_denial(nxpolicy_id_valid(app_id) ? app_id : "(unknown app)", perm, st);
    return 0;
}

int nxpolicy_denial_count(void) { return g_denial_count; }

int nxpolicy_denial_at(int index, nxpolicy_denial_t *out) {
    if (!out || index < 0 || index >= g_denial_count) return NXPOLICY_ERR_ARG;
    int slot = (g_denial_head - index + NXPOLICY_DENIALS * 2) % NXPOLICY_DENIALS;
    *out = g_denials[slot];
    return NXPOLICY_OK;
}

int nxpolicy_set(const char *app_id, nxpolicy_perm_t perm, nxpolicy_state_t state) {
    if (!nxpolicy_id_valid(app_id) || (unsigned)perm >= NXPERM_COUNT || (unsigned)state > NXPOLICY_DENY) {
        plog("rejected a change: bad app id, permission or state", "", "");
        return NXPOLICY_ERR_ARG;
    }
    ensure_loaded();
    app_t *a = find_app(app_id);
    if (a && a->cls == NXPOLICY_CLASS_SYSTEM_VIEW) {
        plog("rejected a change for ", app_id, ": system views cannot be restricted");
        return NXPOLICY_ERR_FIXED;
    }
    if (!a && app_id[0] != '/') {
        plog("rejected a change for ", app_id, ": not a known system view");
        return NXPOLICY_ERR_ARG;
    }
    nxpolicy_state_t old = nxpolicy_query(app_id, perm);
    if (old == state) return NXPOLICY_OK;
    if (!a) a = add_app(app_id, NXPOLICY_CLASS_THIRD_PARTY);
    if (!a) {
        plog("rejected a change for ", app_id, ": app table full");
        return NXPOLICY_ERR_FULL;
    }
    a->ov[perm] = ((uint8_t)state == k_defaults[a->cls][perm]) ? OV_NONE : (uint8_t)state;
    char what[96];
    sb_t s = { what, sizeof(what), 0, 0 };
    what[0] = '\0';
    sb_put(&s, " ");
    sb_put(&s, k_perm_key[perm]);
    sb_put(&s, ": ");
    sb_put(&s, k_state_key[old]);
    sb_put(&s, " -> ");
    sb_put(&s, k_state_key[state]);
    int rc = nxpolicy_save();
    if (rc != NXPOLICY_OK) sb_put(&s, " (save failed)");
    plog("", app_id, what);
    drop_if_empty(a);
    return rc == NXPOLICY_OK ? NXPOLICY_OK : NXPOLICY_ERR_IO;
}

int nxpolicy_reset_app(const char *app_id) {
    if (!nxpolicy_id_valid(app_id)) return NXPOLICY_ERR_ARG;
    ensure_loaded();
    app_t *a = find_app(app_id);
    if (!a || app_overrides(a) == 0) return NXPOLICY_OK;
    for (int k = 0; k < NXPERM_COUNT; k++) a->ov[k] = OV_NONE;
    int rc = nxpolicy_save();
    plog("", app_id, rc == NXPOLICY_OK ? ": all permissions reset to defaults"
                                       : ": all permissions reset to defaults (save failed)");
    drop_if_empty(a);
    return rc == NXPOLICY_OK ? NXPOLICY_OK : NXPOLICY_ERR_IO;
}

int nxpolicy_forget_apps(int (*gone)(void *ctx, const char *app_id), void *ctx) {
    if (!gone) return NXPOLICY_ERR_ARG;
    ensure_loaded();
    int dropped = 0;
    for (int i = 0; i < NXPOLICY_MAX_APPS; i++) {
        app_t *a = &g_apps[i];
        if (!a->used || a->cls == NXPOLICY_CLASS_SYSTEM_VIEW || app_overrides(a) == 0 || !gone(ctx, a->id)) continue;
        for (int k = 0; k < NXPERM_COUNT; k++) a->ov[k] = OV_NONE;
        plog("", a->id, ": permissions forgotten, the app is not installed");
        drop_if_empty(a);
        dropped = 1;
    }
    return dropped || g_unsaved ? nxpolicy_save() : NXPOLICY_OK;
}

/* ============ Iteration ============ */

int nxpolicy_app_count(void) {
    ensure_loaded();
    int n = 0;
    for (int i = 0; i < NXPOLICY_MAX_APPS; i++) if (g_apps[i].used) n++;
    return n;
}

int nxpolicy_app_at(int index, nxpolicy_app_info_t *out) {
    if (!out || index < 0) return NXPOLICY_ERR_ARG;
    ensure_loaded();
    /* Registered apps first, then apps known only from stored rules. */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < NXPOLICY_MAX_APPS; i++) {
            const app_t *a = &g_apps[i];
            if (!a->used || (a->registered ? 0 : 1) != pass) continue;
            if (index-- > 0) continue;
            p_copy(out->id, a->id, sizeof(out->id));
            p_copy(out->name, a->name, sizeof(out->name));
            out->cls = a->cls;
            out->registered = a->registered;
            out->overrides = app_overrides(a);
            return NXPOLICY_OK;
        }
    }
    return NXPOLICY_ERR_ARG;
}
