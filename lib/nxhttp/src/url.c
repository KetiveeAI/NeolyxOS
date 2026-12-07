/*
 * nxhttp - URL parsing and reference resolution (see nxhttp/url.h).
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxhttp/url.h"
#include "internal.h"

/* ============ Character classes ============ */

static int is_alpha(uint8_t c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static int is_digit(uint8_t c) { return c >= '0' && c <= '9'; }
static int is_hex(uint8_t c) {
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
static uint8_t lower(uint8_t c) { return (c >= 'A' && c <= 'Z') ? (uint8_t)(c + 32) : c; }

/* A byte allowed in the path or query: printable ASCII except '\\' (read
 * as '/' by some parsers) and '#' (fragment start, handled by callers). */
static int is_target_byte(uint8_t c) {
    return c > 0x20 && c < 0x7f && c != '\\' && c != '#';
}

/* ============ Host ============ */

/* Validate and copy the host (len bytes). Sets ip/host_is_ip for a
 * dotted-quad literal. */
static int parse_host(const char *s, size_t len, nxh_url *u) {
    if (len == 0) return NXH_ERR_URL;
    for (size_t i = 0; i < len; i++) if ((uint8_t)s[i] >= 0x80) return NXH_ERR_URL_IDN;
    if (s[0] == '[') return NXH_ERR_URL_IPV6;
    if (s[len - 1] == '.') len--;               /* one trailing dot */
    if (len == 0 || len > NXH_HOST_MAX) return NXH_ERR_URL;

    size_t label = 0, labels = 0;
    int all_numeric_last = 1;
    for (size_t i = 0; i <= len; i++) {
        uint8_t c = i < len ? (uint8_t)s[i] : '.';
        if (c == '.') {
            if (label == 0 || label > 63) return NXH_ERR_URL;
            if (s[i - label] == '-' || s[i - 1] == '-') return NXH_ERR_URL;
            labels++;
            label = 0;
            if (i < len) u->host[i] = '.';
            continue;
        }
        if (!(is_alpha(c) || is_digit(c) || c == '-')) return NXH_ERR_URL;
        if (label == 0) all_numeric_last = 1;
        if (!is_digit(c)) all_numeric_last = 0;
        label++;
        u->host[i] = (char)lower(c);
    }
    u->host[len] = 0;

    /* A host whose last label is a number must be a strict dotted quad;
     * anything else numeric ("1.2.3", "0x7f.1", "2130706433", "01.2.3.4")
     * is refused instead of read the way some other parser would. */
    u->host_is_ip = 0;
    if (all_numeric_last) {
        if (labels != 4) return NXH_ERR_URL;
        size_t p = 0;
        for (int k = 0; k < 4; k++) {
            unsigned v = 0, digits = 0;
            while (p < len && u->host[p] != '.') {
                if (!is_digit((uint8_t)u->host[p])) return NXH_ERR_URL;
                if (digits > 0 && v == 0) return NXH_ERR_URL;   /* leading zero */
                v = v * 10 + (unsigned)(u->host[p] - '0');
                if (++digits > 3 || v > 255) return NXH_ERR_URL;
                p++;
            }
            if (digits == 0) return NXH_ERR_URL;
            u->ip[k] = (uint8_t)v;
            p++;
        }
        u->host_is_ip = 1;
    }
    return NXH_OK;
}

/* ============ Path ============ */

/* RFC 3986 5.2.4 remove_dot_segments on the NUL-terminated path in buf
 * (length len, starting with '/'), in place. Returns the new length. */
static size_t remove_dots(char *buf, size_t len) {
    size_t in = 0, out = 0;
    while (in < len) {
        /* buf[in] is '/' here: inputs always start with '/' and each step
         * leaves the input at a '/' or at the end */
        size_t seg_end = in + 1;
        while (seg_end < len && buf[seg_end] != '/') seg_end++;
        size_t seg = seg_end - in - 1;
        int is_dot = seg == 1 && buf[in + 1] == '.';
        int is_dotdot = seg == 2 && buf[in + 1] == '.' && buf[in + 2] == '.';
        if (is_dot || is_dotdot) {
            if (is_dotdot) {                     /* drop the last output segment */
                while (out > 0 && buf[out - 1] != '/') out--;
                if (out > 0) out--;
            }
            if (seg_end == len) buf[out++] = '/';  /* "/a/.." -> "/" */
            in = seg_end;
            continue;
        }
        while (in < seg_end) buf[out++] = buf[in++];
    }
    if (out == 0) buf[out++] = '/';
    buf[out] = 0;
    return out;
}

/* Copy path+query (len bytes, fragment already cut) into u->target after
 * checking every byte; the path part loses its dot segments. */
static int set_target(nxh_url *u, const char *s, size_t len) {
    if (len == 0) { u->target[0] = '/'; u->target[1] = 0; return NXH_OK; }
    if (len > NXH_URL_MAX) return NXH_ERR_URL;
    for (size_t i = 0; i < len; i++) {
        uint8_t c = (uint8_t)s[i];
        if (c >= 0x80) return NXH_ERR_URL;
        if (!is_target_byte(c)) return NXH_ERR_URL;
        if (c == '%' && !(i + 2 < len && is_hex((uint8_t)s[i + 1]) && is_hex((uint8_t)s[i + 2])))
            return NXH_ERR_URL;
    }
    size_t q = 0;
    while (q < len && s[q] != '?') q++;
    size_t o = 0;
    if (s[0] != '/') {                          /* "http://h?x" */
        if (q != 0) return NXH_ERR_URL;
        u->target[o++] = '/';
    }
    for (size_t i = 0; i < q; i++) u->target[o++] = s[i];
    u->target[o] = 0;
    o = remove_dots(u->target, o);
    if (o + (len - q) > NXH_URL_MAX) return NXH_ERR_URL;
    for (size_t i = q; i < len; i++) u->target[o++] = s[i];
    u->target[o] = 0;
    return NXH_OK;
}

/* ============ Scheme and authority ============ */

/* Length of a scheme ("http") before ':' at the start of s, or 0. */
static size_t scheme_len(const char *s, size_t len) {
    if (len == 0 || !is_alpha((uint8_t)s[0])) return 0;
    for (size_t i = 1; i < len; i++) {
        uint8_t c = (uint8_t)s[i];
        if (c == ':') return i;
        if (!(is_alpha(c) || is_digit(c) || c == '+' || c == '-' || c == '.')) return 0;
    }
    return 0;
}

static int ieq(const char *a, size_t n, const char *lit) {
    size_t i = 0;
    for (; i < n; i++) if (!lit[i] || lower((uint8_t)a[i]) != (uint8_t)lit[i]) return 0;
    return lit[i] == 0;
}

/* Parse "host[:port]" then the rest (path, query; fragment cut) of s,
 * which starts right after "//". https decides the default port. */
static int parse_after_slashes(const char *s, size_t len, int https, nxh_url *u) {
    size_t end = 0;
    while (end < len && s[end] != '/' && s[end] != '?' && s[end] != '#') end++;
    for (size_t i = 0; i < end; i++) if (s[i] == '@') return NXH_ERR_URL_USERINFO;
    for (size_t i = 0; i < end; i++) if ((uint8_t)s[i] >= 0x80) return NXH_ERR_URL_IDN;
    if (end > 0 && s[0] == '[') return NXH_ERR_URL_IPV6;
    if (end > 0 && s[end - 1] == '\\') return NXH_ERR_URL;

    size_t colon = end;
    for (size_t i = 0; i < end; i++) {
        if (s[i] == ':') {
            if (colon != end) return NXH_ERR_URL;    /* a second ':' */
            colon = i;
        }
    }
    u->https = (uint8_t)(https ? 1 : 0);
    u->port = https ? 443 : 80;
    if (colon < end) {
        size_t pl = end - colon - 1;
        if (pl > 5) return NXH_ERR_URL;
        if (pl > 0) {
            uint32_t p = 0;
            for (size_t i = colon + 1; i < end; i++) {
                if (!is_digit((uint8_t)s[i])) return NXH_ERR_URL;
                p = p * 10 + (uint32_t)(s[i] - '0');
            }
            if (p == 0 || p > 65535) return NXH_ERR_URL;
            u->port = (uint16_t)p;
        }
    }
    int rc = parse_host(s, colon, u);
    if (rc != NXH_OK) return rc;

    size_t frag = end;
    while (frag < len && s[frag] != '#') frag++;
    return set_target(u, s + end, frag - end);
}

int nxh_url_parse(const char *s, size_t len, nxh_url *out) {
    if (!s || !out) return NXH_ERR_ARG;
    if (len == 0 || len > NXH_URL_MAX) return NXH_ERR_URL;
    for (size_t i = 0; i < len; i++) {
        uint8_t c = (uint8_t)s[i];
        if (c < 0x20 || c == 0x7f || c == ' ') return NXH_ERR_URL;
    }
    size_t sl = scheme_len(s, len);
    if (sl == 0) return NXH_ERR_URL;
    int https;
    if (ieq(s, sl, "https")) https = 1;
    else if (ieq(s, sl, "http")) https = 0;
    else return NXH_ERR_URL_SCHEME;
    if (len < sl + 3 || s[sl + 1] != '/' || s[sl + 2] != '/') return NXH_ERR_URL;
    return parse_after_slashes(s + sl + 3, len - sl - 3, https, out);
}

/* ============ Resolution (RFC 3986 5.2) ============ */

static void copy_authority(const nxh_url *b, nxh_url *u) {
    u->https = b->https;
    u->host_is_ip = b->host_is_ip;
    for (int i = 0; i < 4; i++) u->ip[i] = b->ip[i];
    u->port = b->port;
    size_t i = 0;
    for (; b->host[i] && i < NXH_HOST_MAX; i++) u->host[i] = b->host[i];
    u->host[i] = 0;
}

int nxh_url_resolve(const nxh_url *base, const char *ref, size_t len, nxh_url *out) {
    if (!base || !ref || !out || base == out) return NXH_ERR_ARG;
    if (len > NXH_URL_MAX) return NXH_ERR_URL;
    for (size_t i = 0; i < len; i++) {
        uint8_t c = (uint8_t)ref[i];
        if (c < 0x20 || c == 0x7f || c == ' ') return NXH_ERR_URL;
        if (c >= 0x80) return NXH_ERR_URL;
    }
    size_t frag = 0;
    while (frag < len && ref[frag] != '#') frag++;

    if (scheme_len(ref, len) > 0) return nxh_url_parse(ref, len, out);
    if (frag >= 2 && ref[0] == '/' && ref[1] == '/')
        return parse_after_slashes(ref + 2, len - 2, base->https, out);

    copy_authority(base, out);
    if (frag == 0) {                             /* "" or "#x": the base itself */
        size_t i = 0;
        for (; base->target[i]; i++) out->target[i] = base->target[i];
        out->target[i] = 0;
        return NXH_OK;
    }
    if (ref[0] == '/') return set_target(out, ref, frag);

    /* Base path without its query */
    size_t bq = 0;
    while (base->target[bq] && base->target[bq] != '?') bq++;

    static const size_t cap = NXH_URL_MAX;
    char tmp[NXH_URL_MAX + 1];
    size_t n = 0;
    if (ref[0] == '?') {                         /* same path, new query */
        if (bq + frag > cap) return NXH_ERR_URL;
        for (size_t i = 0; i < bq; i++) tmp[n++] = base->target[i];
    } else {                                     /* merge: base directory + ref */
        size_t dir = bq;
        while (dir > 0 && base->target[dir - 1] != '/') dir--;
        if (dir + frag > cap) return NXH_ERR_URL;
        for (size_t i = 0; i < dir; i++) tmp[n++] = base->target[i];
    }
    for (size_t i = 0; i < frag; i++) tmp[n++] = ref[i];
    return set_target(out, tmp, n);
}

/* ============ Output ============ */

size_t nxh_url_format(const nxh_url *u, char *buf, size_t cap) {
    if (!u || !buf || cap == 0) return 0;
    size_t n = 0;
    int ok = 1;
#define PUT(ch) do { char ch_ = (char)(ch); if (n + 1 < cap) buf[n++] = ch_; else ok = 0; } while (0)
    const char *sch = u->https ? "https://" : "http://";
    for (const char *p = sch; *p; p++) PUT(*p);
    for (const char *p = u->host; *p; p++) PUT(*p);
    if (u->port != (u->https ? 443 : 80)) {
        char d[6];
        int k = 0;
        unsigned v = u->port;
        do { d[k++] = (char)('0' + v % 10); v /= 10; } while (v && k < 5);
        PUT(':');
        while (k > 0) PUT(d[--k]);
    }
    for (const char *p = u->target; *p; p++) PUT(*p);
#undef PUT
    if (!ok) { buf[0] = 0; return 0; }
    buf[n] = 0;
    return n;
}

int nxh_url_same_origin(const nxh_url *a, const nxh_url *b) {
    if (!a || !b) return 0;
    if (a->https != b->https || a->port != b->port) return 0;
    for (size_t i = 0;; i++) {
        if (a->host[i] != b->host[i]) return 0;
        if (!a->host[i]) return 1;
    }
}
