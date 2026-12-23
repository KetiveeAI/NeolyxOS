/*
 * NeolyxOS SDK - application manifest (manifest.npa) reader and checker
 *
 * See nxmanifest.h. A small recursive-descent JSON reader: the whole
 * document is checked for syntax, the known top-level fields are captured
 * and validated, everything else is skipped.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxmanifest.h"

const char *const nxmanifest_categories[] = {
    "Utilities", "System", "Games", "Productivity", "Development",
    "Graphics", "Media", NULL
};

const char *const nxmanifest_permissions[] = {
    "filesystem.read", "filesystem.write", "filesystem.delete",
    "storage.volumes", "network", "camera", "microphone", "location",
    "bluetooth", "clipboard", "process.spawn",
    "pty.create", "pty.read", "pty.write", "system.registry", NULL
};

/* ============ Parser state ============ */

typedef struct {
    const char *s;
    size_t len;
    size_t pos;
    char *error;            /* may be NULL */
    nxmanifest_status_t status;
} parser_t;

/* Bits for the fields seen at the top level */
enum {
    SEEN_NAME = 1, SEEN_VERSION = 2, SEEN_BUNDLE_ID = 4, SEEN_CATEGORY = 8,
    SEEN_BINARY = 16, SEEN_PERMISSIONS = 32, SEEN_ICON = 64, SEEN_LANGUAGE = 128
};

/* ============ Helpers (no libc) ============ */

static size_t str_len(const char *s) {
    size_t n = 0;
    while (s[n] != '\0') n++;
    return n;
}

static int str_eq(const char *a, const char *b) {
    while (*a != '\0' && *a == *b) { a++; b++; }
    return *a == *b;
}

static int in_list(const char *const *list, const char *value) {
    for (size_t i = 0; list[i] != NULL; i++) {
        if (str_eq(list[i], value)) return 1;
    }
    return 0;
}

/* Record the first failure: "<what><detail>" cut to the buffer size */
static void fail(parser_t *p, nxmanifest_status_t status, const char *what, const char *detail) {
    if (p->status != NXMANIFEST_OK) return;
    p->status = status;
    if (!p->error) return;
    size_t n = 0;
    for (size_t i = 0; what && what[i] != '\0' && n < NXMANIFEST_ERROR_MAX - 1; i++) {
        p->error[n++] = what[i];
    }
    for (size_t i = 0; detail && detail[i] != '\0' && n < NXMANIFEST_ERROR_MAX - 1; i++) {
        p->error[n++] = detail[i];
    }
    p->error[n] = '\0';
}

static void skip_ws(parser_t *p) {
    while (p->pos < p->len) {
        char c = p->s[p->pos];
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
        p->pos++;
    }
}

static int peek(parser_t *p) {
    return p->pos < p->len ? (unsigned char)p->s[p->pos] : -1;
}

static int is_hex(int c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/*
 * Read a JSON string starting at the opening quote. With @out, the text is
 * copied (escape sequences are not accepted in captured strings, and text
 * longer than @cap - 1 is an error); without it the string is only checked.
 * Returns 1 on success.
 */
static int parse_string(parser_t *p, char *out, size_t cap, const char *field) {
    if (peek(p) != '"') {
        fail(p, out ? NXMANIFEST_ERR_FIELD : NXMANIFEST_ERR_SYNTAX,
             out ? "field must be a string: " : "expected a string", out ? field : NULL);
        return 0;
    }
    p->pos++;
    size_t n = 0;
    while (p->pos < p->len) {
        unsigned char c = (unsigned char)p->s[p->pos++];
        if (c == '"') {
            if (out) out[n] = '\0';
            return 1;
        }
        if (c < 0x20) {
            fail(p, NXMANIFEST_ERR_SYNTAX, "control character inside a string", NULL);
            return 0;
        }
        if (c == '\\') {
            if (out) {
                fail(p, NXMANIFEST_ERR_FIELD, "escape sequences are not allowed in field: ", field);
                return 0;
            }
            int e = peek(p);
            if (e == 'u') {
                p->pos++;
                for (int i = 0; i < 4; i++) {
                    if (!is_hex(peek(p))) {
                        fail(p, NXMANIFEST_ERR_SYNTAX, "bad \\u escape in a string", NULL);
                        return 0;
                    }
                    p->pos++;
                }
            } else if (e == '"' || e == '\\' || e == '/' || e == 'b' || e == 'f' ||
                       e == 'n' || e == 'r' || e == 't') {
                p->pos++;
            } else {
                fail(p, NXMANIFEST_ERR_SYNTAX, "bad escape in a string", NULL);
                return 0;
            }
            continue;
        }
        if (out) {
            if (n + 1 >= cap) {
                fail(p, NXMANIFEST_ERR_FIELD, "value too long in field: ", field);
                return 0;
            }
            out[n++] = (char)c;
        }
    }
    fail(p, NXMANIFEST_ERR_SYNTAX, "unterminated string", NULL);
    return 0;
}

static int parse_literal(parser_t *p, const char *word) {
    size_t n = str_len(word);
    if (p->len - p->pos < n) return 0;
    for (size_t i = 0; i < n; i++) {
        if (p->s[p->pos + i] != word[i]) return 0;
    }
    p->pos += n;
    return 1;
}

static int parse_number(parser_t *p) {
    size_t start = p->pos;
    if (peek(p) == '-') p->pos++;
    if (peek(p) == '0') {
        p->pos++;
    } else if (peek(p) >= '1' && peek(p) <= '9') {
        while (peek(p) >= '0' && peek(p) <= '9') p->pos++;
    } else {
        p->pos = start;
        return 0;
    }
    if (peek(p) == '.') {
        p->pos++;
        if (!(peek(p) >= '0' && peek(p) <= '9')) return 0;
        while (peek(p) >= '0' && peek(p) <= '9') p->pos++;
    }
    if (peek(p) == 'e' || peek(p) == 'E') {
        p->pos++;
        if (peek(p) == '+' || peek(p) == '-') p->pos++;
        if (!(peek(p) >= '0' && peek(p) <= '9')) return 0;
        while (peek(p) >= '0' && peek(p) <= '9') p->pos++;
    }
    return 1;
}

/* Check and skip any JSON value. Returns 1 on success. */
static int skip_value(parser_t *p, int depth) {
    if (depth > NXMANIFEST_MAX_DEPTH) {
        fail(p, NXMANIFEST_ERR_SYNTAX, "manifest is nested too deeply", NULL);
        return 0;
    }
    skip_ws(p);
    int c = peek(p);
    if (c == '"') return parse_string(p, NULL, 0, NULL);
    if (c == '{' || c == '[') {
        char close = (c == '{') ? '}' : ']';
        p->pos++;
        skip_ws(p);
        if (peek(p) == close) { p->pos++; return 1; }
        for (;;) {
            if (c == '{') {
                skip_ws(p);
                if (!parse_string(p, NULL, 0, NULL)) return 0;
                skip_ws(p);
                if (peek(p) != ':') {
                    fail(p, NXMANIFEST_ERR_SYNTAX, "expected ':' after an object key", NULL);
                    return 0;
                }
                p->pos++;
            }
            if (!skip_value(p, depth + 1)) return 0;
            skip_ws(p);
            if (peek(p) == ',') { p->pos++; continue; }
            if (peek(p) == close) { p->pos++; return 1; }
            fail(p, NXMANIFEST_ERR_SYNTAX, "expected ',' or a closing bracket", NULL);
            return 0;
        }
    }
    if (parse_literal(p, "true") || parse_literal(p, "false") || parse_literal(p, "null")) return 1;
    if (parse_number(p)) return 1;
    fail(p, NXMANIFEST_ERR_SYNTAX, "expected a JSON value", NULL);
    return 0;
}

/* "permissions": [ "name", ... ] */
static int parse_permissions(parser_t *p, nxmanifest_t *out) {
    skip_ws(p);
    if (peek(p) != '[') {
        fail(p, NXMANIFEST_ERR_FIELD, "field must be an array of strings: ", "permissions");
        return 0;
    }
    p->pos++;
    skip_ws(p);
    if (peek(p) == ']') { p->pos++; return 1; }
    for (;;) {
        skip_ws(p);
        if (out->permission_count >= NXMANIFEST_MAX_PERMISSIONS) {
            fail(p, NXMANIFEST_ERR_FIELD, "too many entries in field: ", "permissions");
            return 0;
        }
        char *slot = out->permissions[out->permission_count];
        if (!parse_string(p, slot, NXMANIFEST_PERMISSION_MAX, "permissions")) return 0;
        if (!in_list(nxmanifest_permissions, slot)) {
            fail(p, NXMANIFEST_ERR_FIELD, "unknown permission: ", slot);
            return 0;
        }
        for (uint32_t i = 0; i < out->permission_count; i++) {
            if (str_eq(out->permissions[i], slot)) {
                fail(p, NXMANIFEST_ERR_FIELD, "permission listed twice: ", slot);
                return 0;
            }
        }
        out->permission_count++;
        skip_ws(p);
        if (peek(p) == ',') { p->pos++; continue; }
        if (peek(p) == ']') { p->pos++; return 1; }
        fail(p, NXMANIFEST_ERR_SYNTAX, "expected ',' or ']' in permissions", NULL);
        return 0;
    }
}

/* ============ Field rules ============ */

static int valid_name(const char *s) {
    size_t n = str_len(s);
    if (n == 0 || s[0] == ' ' || s[n - 1] == ' ') return 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        int ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                 c == ' ' || c == '.' || c == '_' || c == '-';
        if (!ok) return 0;
    }
    return 1;
}

/* MAJOR.MINOR.PATCH, each 1-9 digits */
static int valid_version(const char *s) {
    int parts = 0;
    size_t i = 0;
    for (;;) {
        size_t digits = 0;
        while (s[i] >= '0' && s[i] <= '9') { i++; digits++; }
        if (digits == 0 || digits > 9) return 0;
        parts++;
        if (s[i] == '\0') break;
        if (s[i] != '.') return 0;
        i++;
    }
    return parts == 3;
}

/* At least three dot-separated parts of [a-z0-9-], none empty */
static int valid_bundle_id(const char *s) {
    int parts = 0;
    size_t i = 0;
    for (;;) {
        size_t n = 0;
        while ((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '-') {
            i++; n++;
        }
        if (n == 0) return 0;
        parts++;
        if (s[i] == '\0') break;
        if (s[i] != '.') return 0;
        i++;
    }
    return parts >= 3;
}

static int valid_language(const char *s) {
    if (s[0] == '\0') return 0;
    for (size_t i = 0; s[i] != '\0'; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '#' || c == '-')) {
            return 0;
        }
    }
    return 1;
}

/* ============ Entry point ============ */

nxmanifest_status_t nxmanifest_parse(const char *json, size_t len,
                                     nxmanifest_t *out, char *error) {
    if (error) error[0] = '\0';
    if (!json || !out || len == 0 || len > NXPKG_MAX_MANIFEST) {
        if (error) {
            const char *msg = "manifest is empty, missing or larger than 64 KB";
            size_t i = 0;
            for (; msg[i] != '\0'; i++) error[i] = msg[i];
            error[i] = '\0';
        }
        return NXMANIFEST_ERR_ARG;
    }

    parser_t p = { json, len, 0, error, NXMANIFEST_OK };
    unsigned seen = 0;

    out->name[0] = out->version[0] = out->bundle_id[0] = out->category[0] = '\0';
    out->binary[0] = out->icon[0] = out->language[0] = '\0';
    out->permission_count = 0;

    skip_ws(&p);
    if (peek(&p) != '{') {
        fail(&p, NXMANIFEST_ERR_SYNTAX, "manifest must be a JSON object", NULL);
        return p.status;
    }
    p.pos++;
    skip_ws(&p);
    if (peek(&p) == '}') {
        p.pos++;
    } else {
        for (;;) {
            char key[32];
            skip_ws(&p);
            /* Keys longer than any known field are skipped, not captured */
            size_t key_start = p.pos;
            if (!parse_string(&p, NULL, 0, NULL)) return p.status;
            size_t key_len = p.pos - key_start - 2;
            key[0] = '\0';
            if (key_len < sizeof(key)) {
                for (size_t i = 0; i < key_len; i++) key[i] = json[key_start + 1 + i];
                key[key_len] = '\0';
            }
            skip_ws(&p);
            if (peek(&p) != ':') {
                fail(&p, NXMANIFEST_ERR_SYNTAX, "expected ':' after an object key", NULL);
                return p.status;
            }
            p.pos++;
            skip_ws(&p);

            static const struct { const char *key; unsigned bit; } fields[] = {
                { "name", SEEN_NAME }, { "version", SEEN_VERSION },
                { "bundle_id", SEEN_BUNDLE_ID }, { "category", SEEN_CATEGORY },
                { "binary", SEEN_BINARY }, { "permissions", SEEN_PERMISSIONS },
                { "icon", SEEN_ICON }, { "language", SEEN_LANGUAGE }
            };
            unsigned bit = 0;
            for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
                if (str_eq(fields[i].key, key)) bit = fields[i].bit;
            }
            if (bit != 0 && (seen & bit)) {
                fail(&p, NXMANIFEST_ERR_FIELD, "field appears twice: ", key);
                return p.status;
            }
            seen |= bit;

            int ok;
            switch (bit) {
                case SEEN_NAME:      ok = parse_string(&p, out->name, sizeof(out->name), key); break;
                case SEEN_VERSION:   ok = parse_string(&p, out->version, sizeof(out->version), key); break;
                case SEEN_BUNDLE_ID: ok = parse_string(&p, out->bundle_id, sizeof(out->bundle_id), key); break;
                case SEEN_CATEGORY:  ok = parse_string(&p, out->category, sizeof(out->category), key); break;
                case SEEN_BINARY:    ok = parse_string(&p, out->binary, sizeof(out->binary), key); break;
                case SEEN_ICON:      ok = parse_string(&p, out->icon, sizeof(out->icon), key); break;
                case SEEN_LANGUAGE:  ok = parse_string(&p, out->language, sizeof(out->language), key); break;
                case SEEN_PERMISSIONS: ok = parse_permissions(&p, out); break;
                default:             ok = skip_value(&p, 1); break;
            }
            if (!ok) return p.status;

            skip_ws(&p);
            if (peek(&p) == ',') { p.pos++; continue; }
            if (peek(&p) == '}') { p.pos++; break; }
            fail(&p, NXMANIFEST_ERR_SYNTAX, "expected ',' or '}' in the manifest", NULL);
            return p.status;
        }
    }
    skip_ws(&p);
    if (p.pos != p.len) {
        fail(&p, NXMANIFEST_ERR_SYNTAX, "unexpected text after the manifest object", NULL);
        return p.status;
    }

    static const struct { unsigned bit; const char *key; } required[] = {
        { SEEN_NAME, "name" }, { SEEN_VERSION, "version" }, { SEEN_BUNDLE_ID, "bundle_id" },
        { SEEN_CATEGORY, "category" }, { SEEN_BINARY, "binary" },
        { SEEN_PERMISSIONS, "permissions" }
    };
    for (size_t i = 0; i < sizeof(required) / sizeof(required[0]); i++) {
        if (!(seen & required[i].bit)) {
            fail(&p, NXMANIFEST_ERR_MISSING, "required field is missing: ", required[i].key);
            return p.status;
        }
    }

    if (!valid_name(out->name)) {
        fail(&p, NXMANIFEST_ERR_FIELD, "name may only use letters, digits, space, '.', '_' and '-': ", out->name);
    } else if (!valid_version(out->version)) {
        fail(&p, NXMANIFEST_ERR_FIELD, "version must be MAJOR.MINOR.PATCH: ", out->version);
    } else if (!valid_bundle_id(out->bundle_id)) {
        fail(&p, NXMANIFEST_ERR_FIELD, "bundle_id must be reverse-DNS with at least three lowercase parts: ", out->bundle_id);
    } else if (!in_list(nxmanifest_categories, out->category)) {
        fail(&p, NXMANIFEST_ERR_FIELD, "unknown category: ", out->category);
    } else if (!nxpkg_path_is_safe(out->binary)) {
        fail(&p, NXMANIFEST_ERR_FIELD, "binary must be a safe relative path: ", out->binary);
    } else if ((seen & SEEN_ICON) && !nxpkg_path_is_safe(out->icon)) {
        fail(&p, NXMANIFEST_ERR_FIELD, "icon must be a safe relative path: ", out->icon);
    } else if ((seen & SEEN_LANGUAGE) && !valid_language(out->language)) {
        fail(&p, NXMANIFEST_ERR_FIELD, "language must be lowercase letters, digits, '+', '#' or '-': ", out->language);
    }
    return p.status;
}

int nxmanifest_name_ok(const char *s) { return s && valid_name(s); }
int nxmanifest_version_ok(const char *s) { return s && valid_version(s); }
int nxmanifest_bundle_id_ok(const char *s) { return s && valid_bundle_id(s); }
int nxmanifest_category_ok(const char *s) { return s && in_list(nxmanifest_categories, s); }

/* One part of a version: skip leading zeros, then measure the digits */
static const char *version_part(const char **s, size_t *len) {
    while (**s == '0') (*s)++;
    const char *start = *s;
    while (**s >= '0' && **s <= '9') (*s)++;
    *len = (size_t)(*s - start);
    if (**s == '.') (*s)++;
    return start;
}

int nxmanifest_version_compare(const char *a, const char *b, int *order) {
    if (!order) return -1;
    *order = 0;
    if (!a || !b || !valid_version(a) || !valid_version(b)) return -1;
    for (int part = 0; part < 3; part++) {
        size_t la, lb;
        const char *pa = version_part(&a, &la);
        const char *pb = version_part(&b, &lb);
        if (la != lb) {
            *order = la < lb ? -1 : 1;
            return 0;
        }
        for (size_t i = 0; i < la; i++) {
            if (pa[i] != pb[i]) {
                *order = pa[i] < pb[i] ? -1 : 1;
                return 0;
            }
        }
    }
    return 0;
}
