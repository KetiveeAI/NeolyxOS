/*
 * NXBus broker - message checks, routing tables and the default policy
 * (see nxbus_check.h)
 *
 * No syscalls and no libc: the same file is compiled into the desktop and
 * into tests/host/nxbus_check_test.c.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdint.h>
#include <stddef.h>
#include "nxbus_check.h"

#define NXB_NAME_SEGMENTS_MAX  8

/* ============ Small helpers ============ */

static uint32_t c_len(const char *s, uint32_t cap) {
    uint32_t n = 0;
    while (n < cap && s[n] != '\0') n++;
    return n;       /* == cap when there is no NUL inside the field */
}

static int c_eq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static void c_put(char *out, uint32_t cap, const char *in, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) out[i] = in[i];
    for (uint32_t i = n; i < cap; i++) out[i] = '\0';
}

static void c_zero(void *p, uint32_t n) {
    uint8_t *b = (uint8_t *)p;
    for (uint32_t i = 0; i < n; i++) b[i] = 0;
}

static int is_seg_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

static int client_ok(int client) { return client >= 0 && client < NXB_CLIENTS_MAX; }

/* ============ Framing ============ */

const char *nxb_violation_str(int v) {
    switch (v) {
        case NXB_FRAME_OK:       return "ok";
        case NXB_V_SHORT:        return "shorter than the header";
        case NXB_V_MAGIC:        return "bad magic";
        case NXB_V_LEN:          return "length field does not match the message";
        case NXB_V_OP:           return "unknown op";
        case NXB_V_FLAGS:        return "header flags not 0";
        case NXB_V_ID:           return "request id 0";
        case NXB_V_SIZE:         return "length does not match the op";
        case NXB_V_HANDLES:      return "a handle came with a request";
        case NXB_V_BEFORE_HELLO: return "request before HELLO";
        case NXB_V_HELLO_TWICE:  return "second HELLO";
        case NXB_V_FLOOD:        return "kept sending while rate limited";
        case NXB_V_STUCK:        return "does not read its replies";
        default:                 return "unknown violation";
    }
}

/* Exact payload size of a fixed-size request, 0 for PUBLISH and non-requests. */
static uint32_t request_payload(uint16_t op) {
    switch (op) {
        case NXB_OP_HELLO:       return (uint32_t)sizeof(nxb_hello_t);
        case NXB_OP_REGISTER:
        case NXB_OP_UNREGISTER:
        case NXB_OP_LOOKUP:
        case NXB_OP_CONNECT:
        case NXB_OP_SUBSCRIBE:
        case NXB_OP_UNSUBSCRIBE: return (uint32_t)sizeof(nxb_name_req_t);
        case NXB_OP_HANDLE:
        case NXB_OP_UNHANDLE:    return (uint32_t)sizeof(nxb_handle_t);
        case NXB_OP_INVOKE:      return (uint32_t)sizeof(nxb_invoke_t);
        default:                 return 0;
    }
}

int nxb_check_frame(const void *data, uint32_t data_len, uint32_t handle_count,
                    int hello_done, nxb_hdr_t *hdr_out) {
    if (!data || data_len < (uint32_t)sizeof(nxb_hdr_t)) return NXB_V_SHORT;
    if (data_len > NXB_MSG_MAX) return NXB_V_LEN;
    nxb_hdr_t h;
    c_put((char *)&h, (uint32_t)sizeof(h), (const char *)data, (uint32_t)sizeof(h));
    if (h.magic != NXB_MAGIC) return NXB_V_MAGIC;
    if (h.len != data_len - (uint32_t)sizeof(nxb_hdr_t)) return NXB_V_LEN;
    if (h.op < NXB_OP_REQ_FIRST || h.op > NXB_OP_REQ_LAST) return NXB_V_OP;
    if (h.flags != 0) return NXB_V_FLAGS;
    if (h.id == 0) return NXB_V_ID;
    if (h.op == NXB_OP_PUBLISH) {
        if (h.len < (uint32_t)sizeof(nxb_publish_t)) return NXB_V_SIZE;
        /* data_len sits after the 64-byte topic; read it without a cast */
        uint32_t dl = 0;
        const uint8_t *p = (const uint8_t *)data + sizeof(nxb_hdr_t) + NXB_NAME_MAX;
        for (int i = 3; i >= 0; i--) dl = (dl << 8) | p[i];
        if (dl > NXB_EVENT_DATA_MAX) return NXB_V_SIZE;
        if (h.len != (uint32_t)sizeof(nxb_publish_t) + dl) return NXB_V_SIZE;
    } else if (h.len != request_payload(h.op)) {
        return NXB_V_SIZE;
    }
    if (handle_count != 0) return NXB_V_HANDLES;
    if (!hello_done && h.op != NXB_OP_HELLO) return NXB_V_BEFORE_HELLO;
    if (hello_done && h.op == NXB_OP_HELLO) return NXB_V_HELLO_TWICE;
    if (hdr_out) *hdr_out = h;
    return NXB_FRAME_OK;
}

/* ============ Text fields ============ */

int nxb_name_check(const char in[NXB_NAME_MAX], char out[NXB_NAME_MAX], int allow_wildcard) {
    if (!in || !out) return -NXB_EINVAL;
    uint32_t n = c_len(in, NXB_NAME_MAX);
    if (n == 0 || n >= NXB_NAME_MAX) return -NXB_EINVAL;
    uint32_t segs = 0, i = 0;
    while (i < n) {
        uint32_t start = i;
        while (i < n && in[i] != '.') i++;
        uint32_t slen = i - start;
        if (slen == 0) return -NXB_EINVAL;                  /* ".x", "x..y" */
        int last = (i == n);
        if (slen == 1 && in[start] == '*') {
            if (!allow_wildcard || !last || segs == 0) return -NXB_EINVAL;
        } else {
            for (uint32_t k = start; k < i; k++) if (!is_seg_char(in[k])) return -NXB_EINVAL;
        }
        segs++;
        if (!last) {
            i++;                                            /* the dot */
            if (i == n) return -NXB_EINVAL;                 /* "x." */
        }
    }
    if (segs < 2 || segs > NXB_NAME_SEGMENTS_MAX) return -NXB_EINVAL;
    c_put(out, NXB_NAME_MAX, in, n);
    return 0;
}

int nxb_verb_check(const char in[NXB_VERB_MAX], char out[NXB_VERB_MAX]) {
    if (!in || !out) return -NXB_EINVAL;
    uint32_t n = c_len(in, NXB_VERB_MAX);
    if (n == 0 || n >= NXB_VERB_MAX) return -NXB_EINVAL;
    for (uint32_t i = 0; i < n; i++) {
        char c = in[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return -NXB_EINVAL;
    }
    c_put(out, NXB_VERB_MAX, in, n);
    return 0;
}

static int is_ext_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '+' || c == '-';
}

static int is_mime_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '+' || c == '-';
}

/* "type/subtype", both parts non-empty */
static int mime_ok(const char *s, uint32_t n) {
    uint32_t slash = n;
    for (uint32_t i = 0; i < n; i++) {
        if (s[i] == '/') {
            if (slash != n) return 0;       /* a second slash */
            slash = i;
        } else if (!is_mime_char(s[i])) {
            return 0;
        }
    }
    return slash != n && slash > 0 && slash + 1 < n;
}

int nxb_pattern_check(const char in[NXB_PATTERN_MAX], char out[NXB_PATTERN_MAX]) {
    if (!in || !out) return -NXB_EINVAL;
    uint32_t n = c_len(in, NXB_PATTERN_MAX);
    if (n == 0 || n >= NXB_PATTERN_MAX) return -NXB_EINVAL;
    if (n == 1 && in[0] == '*') {
        /* any path */
    } else if (in[0] == '.') {
        if (n < 2 || n > 16) return -NXB_EINVAL;
        for (uint32_t i = 1; i < n; i++) if (!is_ext_char(in[i])) return -NXB_EINVAL;
    } else if (!mime_ok(in, n)) {
        return -NXB_EINVAL;
    }
    c_put(out, NXB_PATTERN_MAX, in, n);
    return 0;
}

int nxb_mime_check(const char in[NXB_PATTERN_MAX], char out[NXB_PATTERN_MAX]) {
    if (!in || !out) return -NXB_EINVAL;
    uint32_t n = c_len(in, NXB_PATTERN_MAX);
    if (n >= NXB_PATTERN_MAX) return -NXB_EINVAL;
    if (n != 0 && !mime_ok(in, n)) return -NXB_EINVAL;
    c_put(out, NXB_PATTERN_MAX, in, n);
    return 0;
}

/* Length of the valid UTF-8 sequence at s (at most n bytes), 0 if invalid. */
static uint32_t utf8_seq_len(const uint8_t *s, uint32_t n) {
    uint8_t c = s[0];
    uint32_t len, cp;
    if (c < 0x80u) return 1;
    if ((c & 0xE0u) == 0xC0u) { len = 2; cp = c & 0x1Fu; }
    else if ((c & 0xF0u) == 0xE0u) { len = 3; cp = c & 0x0Fu; }
    else if ((c & 0xF8u) == 0xF0u) { len = 4; cp = c & 0x07u; }
    else return 0;
    if (len > n) return 0;
    for (uint32_t i = 1; i < len; i++) {
        if ((s[i] & 0xC0u) != 0x80u) return 0;
        cp = (cp << 6) | (s[i] & 0x3Fu);
    }
    if ((len == 2 && cp < 0x80u) || (len == 3 && cp < 0x800u) || (len == 4 && cp < 0x10000u)) return 0;
    if (cp >= 0xD800u && cp <= 0xDFFFu) return 0;
    if (cp > 0x10FFFFu) return 0;
    return len;
}

int nxb_path_check(const char in[NXB_PATH_MAX], char out[NXB_PATH_MAX]) {
    if (!in || !out) return -NXB_EINVAL;
    uint32_t n = c_len(in, NXB_PATH_MAX);
    if (n == 0 || n >= NXB_PATH_MAX) return -NXB_EINVAL;
    if (in[0] != '/') return -NXB_EINVAL;
    const uint8_t *s = (const uint8_t *)in;
    uint32_t i = 0;
    while (i < n) {
        uint32_t len = utf8_seq_len(s + i, n - i);
        if (len == 0) return -NXB_EINVAL;
        if (len == 1 && (s[i] < 0x20u || s[i] == 0x7Fu || s[i] == '\\')) return -NXB_EINVAL;
        i += len;
    }
    i = 1;
    while (i <= n) {
        uint32_t start = i;
        while (i < n && s[i] != '/') i++;
        uint32_t clen = i - start;
        if (clen == 0 && i < n) return -NXB_EINVAL;                         /* "//" */
        if (clen == 1 && s[start] == '.') return -NXB_EINVAL;
        if (clen == 2 && s[start] == '.' && s[start + 1] == '.') return -NXB_EINVAL;
        i++;
    }
    c_put(out, NXB_PATH_MAX, in, n);
    return 0;
}

void nxb_path_ext(const char *path, char ext[NXB_PATTERN_MAX]) {
    if (!ext) return;
    c_zero(ext, NXB_PATTERN_MAX);
    if (!path) return;
    uint32_t n = c_len(path, NXB_PATH_MAX);
    if (n == 0 || n >= NXB_PATH_MAX) return;
    if (path[n - 1] == '/') return;                 /* a folder spelling: no extension */
    uint32_t comp = n;                              /* start of the last component */
    while (comp > 0 && path[comp - 1] != '/') comp--;
    uint32_t dot = n;
    for (uint32_t i = n; i > comp; i--) {
        if (path[i - 1] == '.') { dot = i - 1; break; }
    }
    if (dot == n || dot == comp) return;            /* none, or a dot file (".profile") */
    uint32_t elen = n - dot;                        /* with the dot */
    if (elen < 2 || elen > 16) return;
    char tmp[NXB_PATTERN_MAX];
    tmp[0] = '.';
    for (uint32_t i = 1; i < elen; i++) {
        char c = path[dot + i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (!is_ext_char(c)) return;
        tmp[i] = c;
    }
    c_put(ext, NXB_PATTERN_MAX, tmp, elen);
}

int nxb_name_space(const char *name) {
    if (!name) return NXB_NS_OTHER;
    if (name[0] == 's' && name[1] == 'y' && name[2] == 's' && name[3] == '.') return NXB_NS_SYS;
    if (name[0] == 'a' && name[1] == 'p' && name[2] == 'p' && name[3] == '.') return NXB_NS_APP;
    if (name[0] == 'u' && name[1] == 's' && name[2] == 'e' && name[3] == 'r' && name[4] == '.') {
        return NXB_NS_USER;
    }
    return NXB_NS_OTHER;
}

int nxb_name_under(const char *name, const char *prefix) {
    if (!name || !prefix || !prefix[0]) return 0;
    uint32_t i = 0;
    while (prefix[i] && name[i] == prefix[i]) i++;
    if (prefix[i]) return 0;
    return name[i] == '\0' || name[i] == '.';
}

int nxb_app_name(const char *app_id, char out[NXB_APPID_MAX]) {
    if (!app_id || !out) return -NXB_EINVAL;
    uint32_t n = c_len(app_id, NXB_APPID_MAX);
    if (n == 0 || n >= NXB_APPID_MAX) return -NXB_EINVAL;
    uint32_t start = n;
    while (start > 0 && app_id[start - 1] != '/') start--;
    uint32_t len = n - start;
    if (len == 0) return -NXB_EINVAL;
    char tmp[NXB_APPID_MAX];
    for (uint32_t i = 0; i < len; i++) {
        char c = app_id[start + i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (!is_seg_char(c)) return -NXB_EINVAL;
        tmp[i] = c;
    }
    c_put(out, NXB_APPID_MAX, tmp, len);
    return 0;
}

/* ============ Rate limit ============ */

int nxb_rate_take(nxb_rate_t *r, uint64_t now_ms) {
    if (!r) return 0;
    if (!r->started) {
        r->started = 1;
        r->tokens = NXB_RATE_BURST;
        r->last_ms = now_ms;
        r->strikes = 0;
    }
    if (now_ms > r->last_ms) {
        uint64_t elapsed = now_ms - r->last_ms;
        /* A long idle time fills the bucket; cap first so the product is small */
        if (elapsed > 60000u) elapsed = 60000u;
        uint64_t add = elapsed * NXB_RATE_PER_SEC / 1000u;
        if (add > 0) {
            if (add >= NXB_RATE_BURST || r->tokens + (uint32_t)add >= NXB_RATE_BURST) {
                r->tokens = NXB_RATE_BURST;
                r->last_ms = now_ms;
            } else {
                r->tokens += (uint32_t)add;
                r->last_ms += add * 1000u / NXB_RATE_PER_SEC;   /* keep the remainder */
            }
        }
    } else if (now_ms < r->last_ms) {
        r->last_ms = now_ms;        /* the clock went back: start counting again */
    }
    if (r->tokens > 0) {
        r->tokens--;
        r->strikes = 0;
        return 1;
    }
    if (r->strikes < 0xFFFFFFFFu) r->strikes++;
    return r->strikes > NXB_RATE_STRIKES ? -1 : 0;
}

/* ============ Routing tables ============ */

void nxb_tables_init(nxb_tables_t *t) {
    if (t) c_zero(t, (uint32_t)sizeof(*t));
}

static void copy_text(char *dst, uint32_t cap, const char *src) {
    uint32_t n = c_len(src, cap - 1);
    c_put(dst, cap, src, n);
}

int nxb_service_add(nxb_tables_t *t, int client, const nxbus_peer_t *owner,
                    const char *name, uint32_t flags) {
    if (!t || !owner || !name || !client_ok(client)) return -NXB_EINVAL;
    if (flags & ~NXB_SVC_FLAGS_ALL) return -NXB_EINVAL;
    int mine = 0, slot = -1;
    for (int i = 0; i < NXB_SERVICES_MAX; i++) {
        const nxb_service_t *s = &t->services[i];
        if (!s->used) { if (slot < 0) slot = i; continue; }
        if (c_eq(s->name, name)) return -NXB_EEXIST;
        if (s->client == client) mine++;
    }
    if (mine >= NXB_SERVICES_PER_CLIENT) return -NXB_EMFILE;
    if (slot < 0) return -NXB_ENOMEM;
    nxb_service_t *s = &t->services[slot];
    c_zero(s, (uint32_t)sizeof(*s));
    s->used = 1;
    s->client = client;
    s->flags = flags;
    s->owner = *owner;
    s->owner.app_id[NXB_APPID_MAX - 1] = '\0';
    copy_text(s->name, NXB_NAME_MAX, name);
    return 0;
}

int nxb_service_remove(nxb_tables_t *t, int client, const char *name) {
    if (!t || !name || !client_ok(client)) return -NXB_EINVAL;
    for (int i = 0; i < NXB_SERVICES_MAX; i++) {
        nxb_service_t *s = &t->services[i];
        if (s->used && s->client == client && c_eq(s->name, name)) {
            c_zero(s, (uint32_t)sizeof(*s));
            return 0;
        }
    }
    return -NXB_ENOENT;
}

const nxb_service_t *nxb_service_find(const nxb_tables_t *t, const char *name) {
    if (!t || !name) return NULL;
    for (int i = 0; i < NXB_SERVICES_MAX; i++) {
        if (t->services[i].used && c_eq(t->services[i].name, name)) return &t->services[i];
    }
    return NULL;
}

const nxb_service_t *nxb_topic_owner(const nxb_tables_t *t, const char *topic) {
    if (!t || !topic) return NULL;
    const nxb_service_t *best = NULL;
    uint32_t best_len = 0;
    for (int i = 0; i < NXB_SERVICES_MAX; i++) {
        const nxb_service_t *s = &t->services[i];
        if (!s->used || !nxb_name_under(topic, s->name)) continue;
        uint32_t len = c_len(s->name, NXB_NAME_MAX);
        if (!best || len > best_len) { best = s; best_len = len; }
    }
    return best;
}

int nxb_sub_add(nxb_tables_t *t, int client, const char *pattern) {
    if (!t || !pattern || !client_ok(client)) return -NXB_EINVAL;
    int mine = 0, slot = -1;
    for (int i = 0; i < NXB_SUBS_MAX; i++) {
        const nxb_sub_t *s = &t->subs[i];
        if (!s->used) { if (slot < 0) slot = i; continue; }
        if (s->client != client) continue;
        if (c_eq(s->pattern, pattern)) return -NXB_EEXIST;
        mine++;
    }
    if (mine >= NXB_SUBS_PER_CLIENT) return -NXB_EMFILE;
    if (slot < 0) return -NXB_ENOMEM;
    nxb_sub_t *s = &t->subs[slot];
    c_zero(s, (uint32_t)sizeof(*s));
    s->used = 1;
    s->client = client;
    copy_text(s->pattern, NXB_NAME_MAX, pattern);
    return 0;
}

int nxb_sub_remove(nxb_tables_t *t, int client, const char *pattern) {
    if (!t || !pattern || !client_ok(client)) return -NXB_EINVAL;
    for (int i = 0; i < NXB_SUBS_MAX; i++) {
        nxb_sub_t *s = &t->subs[i];
        if (s->used && s->client == client && c_eq(s->pattern, pattern)) {
            c_zero(s, (uint32_t)sizeof(*s));
            return 0;
        }
    }
    return -NXB_ENOENT;
}

int nxb_sub_match(const char *pattern, const char *topic) {
    if (!pattern || !topic) return 0;
    uint32_t n = c_len(pattern, NXB_NAME_MAX);
    if (n == 0 || n >= NXB_NAME_MAX) return 0;
    if (n >= 3 && pattern[n - 1] == '*' && pattern[n - 2] == '.') {
        char prefix[NXB_NAME_MAX];
        c_put(prefix, NXB_NAME_MAX, pattern, n - 2);
        return nxb_name_under(topic, prefix);
    }
    return c_eq(pattern, topic);
}

int nxb_sub_wants(const nxb_tables_t *t, int client, const char *topic) {
    if (!t || !topic || !client_ok(client)) return 0;
    for (int i = 0; i < NXB_SUBS_MAX; i++) {
        const nxb_sub_t *s = &t->subs[i];
        if (s->used && s->client == client && nxb_sub_match(s->pattern, topic)) return 1;
    }
    return 0;
}

int nxb_handler_add(nxb_tables_t *t, int client, int identified, const char *verb,
                    const char *pattern, int *replaced) {
    if (!t || !verb || !pattern || !client_ok(client)) return -NXB_EINVAL;
    int mine = 0, slot = -1, same = -1;
    for (int i = 0; i < NXB_HANDLERS_MAX; i++) {
        const nxb_handler_t *h = &t->handlers[i];
        if (!h->used) { if (slot < 0) slot = i; continue; }
        if (h->client == client) mine++;
        if (c_eq(h->verb, verb) && c_eq(h->pattern, pattern)) same = i;
    }
    int took_over = 0;
    if (same >= 0) {
        const nxb_handler_t *h = &t->handlers[same];
        if (h->client == client || h->identified || !identified) return -NXB_EEXIST;
        took_over = 1;
    }
    if (mine >= NXB_HANDLERS_PER_CLIENT) return -NXB_EMFILE;
    if (took_over) {
        if (replaced) *replaced = t->handlers[same].client;
        slot = same;
    }
    if (slot < 0) return -NXB_ENOMEM;
    nxb_handler_t *h = &t->handlers[slot];
    c_zero(h, (uint32_t)sizeof(*h));
    h->used = 1;
    h->client = client;
    h->identified = identified ? 1 : 0;
    copy_text(h->verb, NXB_VERB_MAX, verb);
    copy_text(h->pattern, NXB_PATTERN_MAX, pattern);
    return took_over;
}

int nxb_handler_remove(nxb_tables_t *t, int client, const char *verb, const char *pattern) {
    if (!t || !verb || !pattern || !client_ok(client)) return -NXB_EINVAL;
    for (int i = 0; i < NXB_HANDLERS_MAX; i++) {
        nxb_handler_t *h = &t->handlers[i];
        if (h->used && h->client == client && c_eq(h->verb, verb) && c_eq(h->pattern, pattern)) {
            c_zero(h, (uint32_t)sizeof(*h));
            return 0;
        }
    }
    return -NXB_ENOENT;
}

static const nxb_handler_t *handler_for(const nxb_tables_t *t, const char *verb, const char *pattern) {
    for (int i = 0; i < NXB_HANDLERS_MAX; i++) {
        const nxb_handler_t *h = &t->handlers[i];
        if (h->used && c_eq(h->verb, verb) && c_eq(h->pattern, pattern)) return h;
    }
    return NULL;
}

const nxb_handler_t *nxb_handler_find(const nxb_tables_t *t, const char *verb,
                                      const char *path, const char *mime) {
    if (!t || !verb || !path) return NULL;
    const nxb_handler_t *h;
    char ext[NXB_PATTERN_MAX];
    nxb_path_ext(path, ext);
    if (ext[0] && (h = handler_for(t, verb, ext)) != NULL) return h;
    if (mime && mime[0] && mime[0] != '.' && mime[0] != '*' &&
        c_len(mime, NXB_PATTERN_MAX) < NXB_PATTERN_MAX && (h = handler_for(t, verb, mime)) != NULL) {
        return h;
    }
    return handler_for(t, verb, "*");
}

int nxb_tables_drop_client(nxb_tables_t *t, int client, int *services, int *subs, int *handlers) {
    int ns = 0, nu = 0, nh = 0;
    if (t && client_ok(client)) {
        for (int i = 0; i < NXB_SERVICES_MAX; i++) {
            if (t->services[i].used && t->services[i].client == client) {
                c_zero(&t->services[i], (uint32_t)sizeof(t->services[i]));
                ns++;
            }
        }
        for (int i = 0; i < NXB_SUBS_MAX; i++) {
            if (t->subs[i].used && t->subs[i].client == client) {
                c_zero(&t->subs[i], (uint32_t)sizeof(t->subs[i]));
                nu++;
            }
        }
        for (int i = 0; i < NXB_HANDLERS_MAX; i++) {
            if (t->handlers[i].used && t->handlers[i].client == client) {
                c_zero(&t->handlers[i], (uint32_t)sizeof(t->handlers[i]));
                nh++;
            }
        }
    }
    if (services) *services = ns;
    if (subs) *subs = nu;
    if (handlers) *handlers = nh;
    return ns + nu + nh;
}

/* ============ Policy ============ */

/* What an app (not a system process) may do with a "sys." name. A name
 * that is not listed is for system processes only. */
static const struct {
    const char *prefix;
    uint32_t    ops;
} g_sys_rules[] = {
    { "sys.appearance", NXB_SYS_SUBSCRIBE },
    { "sys.media",      NXB_SYS_SUBSCRIBE | NXB_SYS_CONNECT },
    { "sys.power",      NXB_SYS_SUBSCRIBE },
    { "sys.network",    NXB_SYS_SUBSCRIBE },
};
#define SYS_RULE_COUNT ((int)(sizeof(g_sys_rules) / sizeof(g_sys_rules[0])))

uint32_t nxb_sys_app_ops(const char *name_or_pattern) {
    if (!name_or_pattern) return 0;
    uint32_t n = c_len(name_or_pattern, NXB_NAME_MAX);
    if (n == 0 || n >= NXB_NAME_MAX) return 0;
    char name[NXB_NAME_MAX];
    if (n >= 3 && name_or_pattern[n - 1] == '*' && name_or_pattern[n - 2] == '.') n -= 2;
    c_put(name, NXB_NAME_MAX, name_or_pattern, n);
    uint32_t ops = 0, best = 0;
    for (int i = 0; i < SYS_RULE_COUNT; i++) {
        if (!nxb_name_under(name, g_sys_rules[i].prefix)) continue;
        uint32_t len = c_len(g_sys_rules[i].prefix, NXB_NAME_MAX);
        if (len > best) { best = len; ops = g_sys_rules[i].ops; }
    }
    return ops;
}

static int same_app(const nxbus_peer_t *a, const nxbus_peer_t *b) {
    if (!(a->flags & NXB_PEER_IDENTIFIED) || !(b->flags & NXB_PEER_IDENTIFIED)) return 0;
    if (c_len(a->app_id, NXB_APPID_MAX) >= NXB_APPID_MAX) return 0;
    if (c_len(b->app_id, NXB_APPID_MAX) >= NXB_APPID_MAX) return 0;
    return a->app_id[0] != '\0' && c_eq(a->app_id, b->app_id);
}

int nxb_event_visible(const nxb_service_t *owner, const nxbus_peer_t *subscriber) {
    if (!subscriber) return 0;
    if (!owner) return 1;
    if (owner->flags & NXB_SVC_PUBLIC) return 1;
    if (subscriber->flags & NXB_PEER_SYSTEM) return 1;
    return same_app(&owner->owner, subscriber);
}

int nxb_default_allow(const nxbus_peer_t *caller, int op, const char *target, void *ctx) {
    const nxb_tables_t *t = (const nxb_tables_t *)ctx;
    if (!caller || !target || !t) return 0;
    int sys = (caller->flags & NXB_PEER_SYSTEM) != 0;
    int ns = nxb_name_space(target);
    switch (op) {
        case NXB_OP_REGISTER: {
            if (ns == NXB_NS_USER) return 1;
            if (ns == NXB_NS_SYS) return sys;
            if (ns != NXB_NS_APP) return 0;
            if (sys) return 1;
            if (!(caller->flags & NXB_PEER_IDENTIFIED)) return 0;
            char app[NXB_APPID_MAX];
            if (nxb_app_name(caller->app_id, app) != 0) return 0;
            char prefix[NXB_NAME_MAX];
            uint32_t n = c_len(app, NXB_APPID_MAX);
            if (4u + n >= NXB_NAME_MAX) return 0;
            prefix[0] = 'a'; prefix[1] = 'p'; prefix[2] = 'p'; prefix[3] = '.';
            c_put(prefix + 4, NXB_NAME_MAX - 4, app, n);
            /* "app.<name>" alone is not a service of the app: something under it */
            return nxb_name_under(target, prefix) && target[4u + n] == '.';
        }
        case NXB_OP_LOOKUP:
        case NXB_OP_CONNECT: {
            if (ns == NXB_NS_OTHER) return 0;
            if (sys) return 1;
            const nxb_service_t *s = nxb_service_find(t, target);
            if (!s) return 1;       /* nothing to protect: the broker answers "no such service" */
            if (ns == NXB_NS_SYS && !(nxb_sys_app_ops(target) & NXB_SYS_CONNECT)) return 0;
            if (s->flags & NXB_SVC_PUBLIC) return 1;
            return same_app(&s->owner, caller);
        }
        case NXB_OP_SUBSCRIBE:
            if (ns == NXB_NS_SYS) return sys || (nxb_sys_app_ops(target) & NXB_SYS_SUBSCRIBE) != 0;
            return ns == NXB_NS_APP || ns == NXB_NS_USER;
        case NXB_OP_PUBLISH:
            if (ns == NXB_NS_SYS) return sys;
            return ns == NXB_NS_APP || ns == NXB_NS_USER;
        case NXB_OP_HANDLE:
            /* "install" always goes to the system installer (the desktop):
             * no app may stand in for it */
            if (c_eq(target, NXB_VERB_INSTALL)) return sys;
            return 1;
        case NXB_OP_INVOKE:
            return 1;
        default:
            return 0;
    }
}
