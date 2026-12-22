/*
 * nxtls root store loader test (lib/nxtls/src/roots.c).
 *
 *   1. PEM: three generated CA certificates, with CRLF line ends, a
 *      non-certificate block between them and text around them, load
 *      byte-identical to the DER they came from.
 *   2. DER: the same certificates back to back.
 *   3. cap smaller than the file: the rest is counted as dropped.
 *   4. A block that is not a certificate nxtls accepts is skipped and
 *      counted, not fatal.
 *   5. Damaged armour or base64 (missing END line, bad character, data
 *      after padding, truncated DER) fails with NXT_X509_ERR_ENCODING.
 *   6. If the host has the Mozilla bundle (/etc/ssl/certs/ca-certificates.crt),
 *      it is loaded and the counts printed; more than 100 roots must load.
 *
 * Build: make -C lib/nxtls test (host, with the C library).
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nxtls/roots.h"
#include "crypto_certgen.h"

static int g_checks, g_fail;

#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { g_fail++; printf("  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* Append der as a PEM CERTIFICATE block (64-column lines, CRLF if crlf) */
static size_t pem_put(char *out, size_t pos, const uint8_t *der, size_t n, int crlf) {
    const char *nl = crlf ? "\r\n" : "\n";
    pos += (size_t)sprintf(out + pos, "-----BEGIN CERTIFICATE-----%s", nl);
    size_t col = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)der[i] << 16;
        if (i + 1 < n) v |= (uint32_t)der[i + 1] << 8;
        if (i + 2 < n) v |= der[i + 2];
        char q[4] = { B64[(v >> 18) & 63], B64[(v >> 12) & 63],
                      i + 1 < n ? B64[(v >> 6) & 63] : '=', i + 2 < n ? B64[v & 63] : '=' };
        for (int k = 0; k < 4; k++) {
            out[pos++] = q[k];
            if (++col == 64) { pos += (size_t)sprintf(out + pos, "%s", nl); col = 0; }
        }
    }
    if (col) pos += (size_t)sprintf(out + pos, "%s", nl);
    pos += (size_t)sprintf(out + pos, "-----END CERTIFICATE-----%s", nl);
    return pos;
}

static uint8_t g_der[3][1024];
static size_t g_der_len[3];

static void make_certs(void) {
    static const uint8_t seeds[3][32] = { {1}, {2}, {3} };
    static const char *names[3] = { "Root A", "Root B", "Root C" };
    for (int i = 0; i < 3; i++) {
        certgen_spec s = { names[i], names[i], seeds[i], seeds[i], 1, NULL,
                           "200101000000Z", "491231235959Z", (uint8_t)(i + 1) };
        g_der_len[i] = certgen_make(&s, g_der[i], sizeof(g_der[i]));
    }
}

static int load_text(const char *text, nxt_x509_cert *certs, size_t cap, nxt_roots_report *rep) {
    size_t n = strlen(text);
    uint8_t *buf = malloc(n + 1);
    memcpy(buf, text, n);
    int r = nxt_roots_load(buf, n, certs, cap, rep);
    /* certs point into buf; the callers here only check counts afterwards */
    free(buf);
    return r;
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    make_certs();
    nxt_x509_cert certs[8];
    nxt_roots_report rep;

    /* 1. PEM with clutter */
    {
        static char pem[16384];
        size_t p = (size_t)sprintf(pem, "Mozilla bundle style header\n# comment\n");
        p = pem_put(pem, p, g_der[0], g_der_len[0], 1);
        p += (size_t)sprintf(pem + p, "-----BEGIN PRIVATE KEY-----\nAAAA\n-----END PRIVATE KEY-----\n");
        p = pem_put(pem, p, g_der[1], g_der_len[1], 0);
        p += (size_t)sprintf(pem + p, "\ntrailing words\n");
        p = pem_put(pem, p, g_der[2], g_der_len[2], 0);

        uint8_t *buf = malloc(p);
        memcpy(buf, pem, p);
        int r = nxt_roots_load(buf, p, certs, 8, &rep);
        CHECK(r == 3, "PEM: loaded %d, want 3", r);
        CHECK(rep.skipped == 0 && rep.dropped == 0, "PEM: skipped %zu dropped %zu",
              rep.skipped, rep.dropped);
        for (int i = 0; i < r && i < 3; i++) {
            CHECK(certs[i].raw.len == g_der_len[i] &&
                  memcmp(certs[i].raw.p, g_der[i], g_der_len[i]) == 0,
                  "PEM: certificate %d differs from its DER", i);
            CHECK(certs[i].is_ca, "PEM: certificate %d not a CA", i);
        }
        nxt_trust_store ts = { certs, (size_t)r };
        CHECK(ts.count == 3, "trust store count");
        free(buf);
    }

    /* 2. DER back to back */
    {
        uint8_t buf[4096];
        size_t p = 0;
        for (int i = 0; i < 3; i++) { memcpy(buf + p, g_der[i], g_der_len[i]); p += g_der_len[i]; }
        int r = nxt_roots_load(buf, p, certs, 8, &rep);
        CHECK(r == 3 && rep.skipped == 0, "DER: loaded %d skipped %zu", r, rep.skipped);

        /* 3. cap smaller than the file */
        r = nxt_roots_load(buf, p, certs, 2, &rep);
        CHECK(r == 2 && rep.dropped == 1, "cap 2: loaded %d dropped %zu", r, rep.dropped);

        /* truncated DER */
        r = nxt_roots_load(buf, p - 1, certs, 8, &rep);
        CHECK(r == NXT_X509_ERR_ENCODING, "truncated DER: %d", r);
    }

    /* 4. A block nxtls refuses (garbage DER inside valid armour) is skipped */
    {
        static char pem[8192];
        uint8_t junk[40];
        junk[0] = 0x30; junk[1] = 38;
        for (int i = 2; i < 40; i++) junk[i] = (uint8_t)i;
        size_t p = pem_put(pem, 0, junk, sizeof(junk), 0);
        p = pem_put(pem, p, g_der[0], g_der_len[0], 0);
        pem[p] = 0;
        int r = load_text(pem, certs, 8, &rep);
        CHECK(r == 1 && rep.skipped == 1 && rep.first_error != 0,
              "skip: loaded %d skipped %zu first_error %d", r, rep.skipped, rep.first_error);
    }

    /* 5. Damaged armour or base64 */
    {
        static const char *bad[] = {
            "-----BEGIN CERTIFICATE-----\nMIIB\n",                                  /* no END */
            "-----BEGIN CERTIFICATE-----\nMI*B\n-----END CERTIFICATE-----\n",       /* bad char */
            "-----BEGIN CERTIFICATE-----\nMA==AA\n-----END CERTIFICATE-----\n",     /* data after pad */
            "-----BEGIN CERTIFICATE-----\nM\n-----END CERTIFICATE-----\n",          /* lone digit */
            "-----BEGIN CERTIFICATE-----\nMA==\n-----END PRIVATE KEY-----\n",       /* wrong END */
        };
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            int r = load_text(bad[i], certs, 8, &rep);
            CHECK(r == NXT_X509_ERR_ENCODING, "bad PEM %zu: got %d", i, r);
        }
        CHECK(nxt_roots_load(NULL, 0, certs, 8, NULL) == NXT_X509_ERR_ARG, "NULL buffer");
        uint8_t empty[1] = {0};
        CHECK(nxt_roots_load(empty, 0, certs, 8, NULL) == 0, "empty file loads 0");
    }

    /* 6. The host's Mozilla bundle, when present */
    {
        FILE *f = fopen("/etc/ssl/certs/ca-certificates.crt", "rb");
        if (!f) {
            printf("  note: /etc/ssl/certs/ca-certificates.crt not found; bundle check skipped\n");
        } else {
            static uint8_t buf[1 << 20];
            size_t n = fread(buf, 1, sizeof(buf), f);
            fclose(f);
            static nxt_x509_cert many[512];
            int r = nxt_roots_load(buf, n, many, 512, &rep);
            printf("  Mozilla bundle: %d loaded, %zu skipped (first error %d), %zu dropped\n",
                   r, rep.skipped, rep.first_error, rep.dropped);
            CHECK(r > 100, "bundle: only %d roots loaded", r);
        }
    }

    /* 7. The roots NeolyxOS ships (config/root-store), when run from
     *    lib/nxtls as "make test" does: every block is either loaded or
     *    skipped for a known reason, and nearly all load. */
    {
        FILE *f = fopen("../../config/root-store/mozilla-roots.pem", "rb");
        CHECK(f != NULL, "config/root-store/mozilla-roots.pem not found (run from lib/nxtls)");
        if (f) {
            static uint8_t buf[512 * 1024];     /* NXH_ROOTS_FILE_MAX */
            size_t n = fread(buf, 1, sizeof(buf), f);
            fclose(f);
            size_t blocks = 0;
            static const char mark[] = "-----BEGIN CERTIFICATE-----";
            for (size_t i = 0; i + sizeof(mark) - 1 <= n; i++)
                if (memcmp(buf + i, mark, sizeof(mark) - 1) == 0) blocks++;
            static nxt_x509_cert many[256];     /* NXH_ROOTS_MAX */
            int r = nxt_roots_load(buf, n, many, 256, &rep);
            printf("  shipped roots: %zu in the file, %d loaded, %zu skipped (first error %d)\n",
                   blocks, r, rep.skipped, rep.first_error);
            CHECK(n < sizeof(buf), "shipped roots do not fit NXH_ROOTS_FILE_MAX");
            CHECK(r > 100 && rep.dropped == 0, "shipped roots: %d loaded, %zu dropped", r, rep.dropped);
            CHECK((size_t)r + rep.skipped == blocks, "shipped roots: %d + %zu != %zu", r, rep.skipped, blocks);
            CHECK(rep.skipped <= 8, "shipped roots: %zu skipped", rep.skipped);
        }
    }

    printf("[crypto_roots_test] %d checks: %s\n", g_checks, g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
