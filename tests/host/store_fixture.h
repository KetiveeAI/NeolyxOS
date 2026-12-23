/*
 * Key lists, catalogues and packages for the tests of sdk/nxpkg/nxstore.c.
 * All keys come from fixed seeds: test keys that no image trusts.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#ifndef STORE_FIXTURE_H
#define STORE_FIXTURE_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nxstore.h"
#include <nxcrypto/curve25519.h>
#include <nxcrypto/common.h>

__attribute__((unused)) static const uint8_t ROOT[32] = { 1, 1 }, CAT[32] = { 2, 1 }, CAT2[32] = { 2, 2 },
                     PKG[32] = { 3, 1 }, PKG2[32] = { 3, 2 }, OTHER[32] = { 9, 9 };
#define T0  1800000000ull
#define DAY 86400ull

typedef struct { uint8_t b[8192]; size_t len; } blob_t;

static nxsign_key_t key_of(const uint8_t *seed, const char *name) {
    uint8_t pub[32];
    nxsign_key_t k;
    nxc_ed25519_public(pub, seed);
    nxsign_key_init(&k, pub, name);
    return k;
}

/* States of the keys CAT, CAT2, PKG, PKG2 in a list; 0 = not listed */
static blob_t make_keys(uint64_t serial, uint64_t issued, int cat, int cat2, int pkg, int pkg2) {
    static blob_t f;
    nxkeys_t l;
    char err[NXCAT_ERROR_MAX];
    memset(&l, 0, sizeof(l));
    l.serial = serial;
    l.issued = issued;
    l.expires = issued + 90 * DAY;
    const uint8_t *const seeds[4] = { CAT, CAT2, PKG, PKG2 };
    static const char *const names[4] = { "test-cat", "test-cat2", "test-pkg", "test-pkg2" };
    const int states[4] = { cat, cat2, pkg, pkg2 };
    for (int i = 0; i < 4; i++) {
        if (!states[i]) continue;
        l.keys[l.count++] = (nxkeys_entry_t){ key_of(seeds[i], names[i]), (uint8_t)(i < 2 ? NXKEYS_ROLE_CATALOGUE : NXKEYS_ROLE_PACKAGE),
                                              (uint8_t)states[i], 0 };
    }
    if (nxkeys_write(&l, ROOT, f.b, sizeof(f.b), &f.len, err) != NXCAT_OK) {
        printf("key list: %s\nRESULT: FAIL\n", err);
        exit(1);
    }
    return f;
}

/* One app, org.neolyx.paint, from version @min on, signed by @signer. @hash:
 * first byte of the listed package's SHA-256, the rest is 0 */
__attribute__((unused))
static blob_t make_cat(uint64_t serial, uint64_t issued, uint32_t keys_serial, const uint8_t *seed, const char *min,
                       const uint8_t *signer, uint32_t flags, uint8_t hash) {
    static blob_t f;
    nxcat_t h;
    nxcat_app_t a;
    char err[NXCAT_ERROR_MAX];
    memset(&h, 0, sizeof(h));
    memset(&a, 0, sizeof(a));
    h.serial = serial;
    h.issued = issued;
    h.expires = issued + 14 * DAY;
    h.keys_serial = keys_serial;
    a.bundle_id = "org.neolyx.paint";
    a.name = "Paint";
    a.version = "9.0.0";
    a.category = "Utilities";
    a.min_version = min;
    a.developer = "NeolyxOS";
    a.summary = "Draw";
    a.package_sha256[0] = hash;
    memcpy(a.signer, key_of(signer, "x").id, 32);
    a.package_size = 5000;
    a.min_abi = 1u << 16;
    a.flags = flags;
    if (nxcat_write(&h, &a, 1, seed, f.b, sizeof(f.b), &f.len, err) != NXCAT_OK) {
        printf("catalogue: %s\nRESULT: FAIL\n", err);
        exit(1);
    }
    return f;
}

static const char *root_text(void) {
    static char text[NXSIGN_KEY_TEXT_MAX];
    nxsign_key_t k = key_of(ROOT, "test-root");
    if (nxsign_format_public(k.pub, text, sizeof(text)) != NXSIGN_OK) {
        printf("root key text\nRESULT: FAIL\n");
        exit(1);
    }
    return text;
}

#endif /* STORE_FIXTURE_H */
