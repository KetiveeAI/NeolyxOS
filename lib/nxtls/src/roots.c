/*
 * nxtls - root store loading (see nxtls/roots.h).
 *
 * PEM (RFC 7468): only "CERTIFICATE" blocks are used; other blocks are
 * skipped whole. The base64 body may contain line breaks and spaces;
 * any other character, bad padding or a missing END line is an encoding
 * error for the whole file, because a damaged root file should be
 * noticed, not half used.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxtls/roots.h"

static const char BEGIN_CERT[] = "-----BEGIN CERTIFICATE-----";
static const char END_CERT[]   = "-----END CERTIFICATE-----";
static const char BEGIN_ANY[]  = "-----BEGIN ";
static const char END_ANY[]    = "-----END ";

static int starts_with(const uint8_t *p, size_t avail, const char *lit) {
    size_t i = 0;
    for (; lit[i]; i++) {
        if (i >= avail || p[i] != (uint8_t)lit[i]) return 0;
    }
    return 1;
}

static size_t lit_len(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

static int b64_value(uint8_t c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static int is_space(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/*
 * Decode base64 from in[0..in_len) into out (may alias in: the output is
 * never longer than the input and is written behind the read position).
 * Returns the decoded length or -1.
 */
static long b64_decode(const uint8_t *in, size_t in_len, uint8_t *out) {
    uint32_t acc = 0;
    int bits = 0, pad = 0;
    size_t o = 0;
    for (size_t i = 0; i < in_len; i++) {
        uint8_t c = in[i];
        if (is_space(c)) continue;
        if (c == '=') { pad++; continue; }
        if (pad) return -1;                     /* data after padding */
        int v = b64_value(c);
        if (v < 0) return -1;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[o++] = (uint8_t)(acc >> bits);
        }
    }
    if (pad > 2) return -1;
    if (bits >= 6) return -1;                   /* a lone base64 digit */
    if (bits > 0 && (acc & ((1u << bits) - 1u)) != 0) return -1;  /* non-zero leftover */
    return (long)o;
}

static void report_add(nxt_roots_report *r, int err) {
    r->skipped++;
    if (r->first_error == 0) r->first_error = err;
}

static size_t der_total_len(const uint8_t *p, size_t avail) {
    /* SEQUENCE with a definite length of at most 4 length bytes */
    if (avail < 2 || p[0] != 0x30) return 0;
    if (p[1] < 0x80) return 2u + p[1];
    size_t nlen = p[1] & 0x7Fu;
    if (nlen == 0 || nlen > 4 || avail < 2 + nlen) return 0;
    size_t len = 0;
    for (size_t i = 0; i < nlen; i++) len = (len << 8) | p[2 + i];
    return 2 + nlen + len;
}

int nxt_roots_load(uint8_t *buf, size_t len, nxt_x509_cert *certs, size_t cap,
                   nxt_roots_report *report) {
    nxt_roots_report local = {0, 0, 0, 0};
    nxt_roots_report *rep = report ? report : &local;
    rep->loaded = rep->skipped = rep->dropped = 0;
    rep->first_error = 0;

    if (!buf || (!certs && cap)) return NXT_X509_ERR_ARG;
    size_t pos = 0, n = 0;

    /* DER file: certificates back to back */
    if (len > 0 && buf[0] == 0x30) {
        while (pos < len) {
            size_t total = der_total_len(buf + pos, len - pos);
            if (total == 0 || total > len - pos) return NXT_X509_ERR_ENCODING;
            nxt_x509_cert c;
            int rc = nxt_x509_parse(&c, buf + pos, total);
            if (rc != NXT_X509_OK) report_add(rep, rc);
            else if (n < cap) certs[n++] = c;
            else rep->dropped++;
            pos += total;
        }
        rep->loaded = n;
        return (int)n;
    }

    /* PEM */
    size_t begin_len = lit_len(BEGIN_CERT), end_len = lit_len(END_CERT);
    while (pos < len) {
        /* Find the next armour line */
        while (pos < len && !starts_with(buf + pos, len - pos, BEGIN_ANY)) pos++;
        if (pos >= len) break;

        int is_cert = starts_with(buf + pos, len - pos, BEGIN_CERT);
        size_t body = pos + (is_cert ? begin_len : lit_len(BEGIN_ANY));
        size_t end = body;
        while (end < len && !starts_with(buf + end, len - end, END_ANY)) end++;
        if (end >= len) return NXT_X509_ERR_ENCODING;          /* no END line */

        if (!is_cert) {                                         /* other block: skip */
            pos = end + lit_len(END_ANY);
            continue;
        }
        if (!starts_with(buf + end, len - end, END_CERT)) return NXT_X509_ERR_ENCODING;

        long der_len = b64_decode(buf + body, end - body, buf + pos);
        if (der_len <= 0) return NXT_X509_ERR_ENCODING;

        nxt_x509_cert c;
        int rc = nxt_x509_parse(&c, buf + pos, (size_t)der_len);
        if (rc != NXT_X509_OK) report_add(rep, rc);
        else if (n < cap) certs[n++] = c;
        else rep->dropped++;

        pos = end + end_len;
    }
    rep->loaded = n;
    return (int)n;
}
