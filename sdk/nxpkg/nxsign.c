/*
 * NeolyxOS SDK - .nxpkg signatures (see nxsign.h)
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxsign.h"
#include <nxcrypto/curve25519.h>
#include <nxcrypto/sha2.h>
#include <nxcrypto/common.h>

#define BLOCK_SIGNED_PART 40          /* magic .. key_id */
#define MSG_LEN (BLOCK_SIGNED_PART + 32)

static const char PUB_PREFIX[] = "nxpkg-ed25519-public ";
static const char SEC_PREFIX[] = "nxpkg-ed25519-secret ";

static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static void wr32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }

static void wipe(volatile uint8_t *p, size_t n) { while (n--) *p++ = 0; }

/* Constant-time compare is not needed for public key ids; plain compare */
static int same(const uint8_t *a, const uint8_t *b, size_t n) {
    for (size_t i = 0; i < n; i++) if (a[i] != b[i]) return 0;
    return 1;
}

/* ============ Key text ============ */

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* "<prefix><64 hex>" then optional "\n" or "\r\n", nothing else */
static nxsign_status_t parse_key(const char *text, size_t len, const char *prefix,
                                 size_t prefix_len, uint8_t out[NXSIGN_KEY_LEN]) {
    if (!text || !out) return NXSIGN_ERR_ARG;
    if (len < prefix_len + 64 || len > NXSIGN_KEY_TEXT_MAX) return NXSIGN_ERR_KEY_TEXT;
    for (size_t i = 0; i < prefix_len; i++) {
        if (text[i] != prefix[i]) return NXSIGN_ERR_KEY_TEXT;
    }
    const char *h = text + prefix_len;
    uint8_t tmp[NXSIGN_KEY_LEN];
    for (size_t i = 0; i < NXSIGN_KEY_LEN; i++) {
        int hi = hexval(h[2 * i]), lo = hexval(h[2 * i + 1]);
        if (hi < 0 || lo < 0) { wipe(tmp, sizeof(tmp)); return NXSIGN_ERR_KEY_TEXT; }
        tmp[i] = (uint8_t)((hi << 4) | lo);
    }
    size_t rest = len - prefix_len - 64;
    const char *r = h + 64;
    int ok = (rest == 0) || (rest == 1 && r[0] == '\n') || (rest == 2 && r[0] == '\r' && r[1] == '\n');
    if (!ok) { wipe(tmp, sizeof(tmp)); return NXSIGN_ERR_KEY_TEXT; }
    for (size_t i = 0; i < NXSIGN_KEY_LEN; i++) out[i] = tmp[i];
    wipe(tmp, sizeof(tmp));
    return NXSIGN_OK;
}

nxsign_status_t nxsign_parse_public(const char *text, size_t len, uint8_t pub[NXSIGN_KEY_LEN]) {
    return parse_key(text, len, PUB_PREFIX, sizeof(PUB_PREFIX) - 1, pub);
}

nxsign_status_t nxsign_parse_secret(const char *text, size_t len, uint8_t seed[NXSIGN_KEY_LEN]) {
    return parse_key(text, len, SEC_PREFIX, sizeof(SEC_PREFIX) - 1, seed);
}

static nxsign_status_t format_key(const char *prefix, size_t prefix_len,
                                  const uint8_t key[NXSIGN_KEY_LEN], char *out, size_t cap) {
    static const char hex[] = "0123456789abcdef";
    if (!key || !out || cap < prefix_len + 64 + 2) return NXSIGN_ERR_ARG;
    size_t n = 0;
    for (size_t i = 0; i < prefix_len; i++) out[n++] = prefix[i];
    for (size_t i = 0; i < NXSIGN_KEY_LEN; i++) {
        out[n++] = hex[key[i] >> 4];
        out[n++] = hex[key[i] & 15];
    }
    out[n++] = '\n';
    out[n] = '\0';
    return NXSIGN_OK;
}

nxsign_status_t nxsign_format_public(const uint8_t pub[NXSIGN_KEY_LEN], char *out, size_t cap) {
    return format_key(PUB_PREFIX, sizeof(PUB_PREFIX) - 1, pub, out, cap);
}

nxsign_status_t nxsign_format_secret(const uint8_t seed[NXSIGN_KEY_LEN], char *out, size_t cap) {
    return format_key(SEC_PREFIX, sizeof(SEC_PREFIX) - 1, seed, out, cap);
}

nxsign_status_t nxsign_key_init(nxsign_key_t *key, const uint8_t pub[NXSIGN_KEY_LEN], const char *name) {
    if (!key || !pub) return NXSIGN_ERR_ARG;
    for (size_t i = 0; i < NXSIGN_KEY_LEN; i++) key->pub[i] = pub[i];
    if (nxc_sha256(pub, NXSIGN_KEY_LEN, key->id) != NXC_OK) return NXSIGN_ERR_CRYPTO;
    size_t n = 0;
    for (; name && name[n] != '\0' && n < NXSIGN_NAME_MAX - 1; n++) key->name[n] = name[n];
    key->name[n] = '\0';
    return NXSIGN_OK;
}

/* ============ Sign and verify ============ */

/* msg = block[0..39] || SHA-256(data) */
static nxsign_status_t make_message(const uint8_t *data, size_t len, const uint8_t *block,
                                    uint8_t msg[MSG_LEN]) {
    for (size_t i = 0; i < BLOCK_SIGNED_PART; i++) msg[i] = block[i];
    if (nxc_sha256(data, len, msg + BLOCK_SIGNED_PART) != NXC_OK) return NXSIGN_ERR_CRYPTO;
    return NXSIGN_OK;
}

nxsign_status_t nxsign_block_make(const char magic[4], const uint8_t *data, size_t len,
                                  const uint8_t seed[NXSIGN_KEY_LEN], uint8_t block[NXSIGN_BLOCK_SIZE]) {
    if (!magic || !data || !seed || !block) return NXSIGN_ERR_ARG;
    uint8_t pub[NXSIGN_KEY_LEN];
    if (nxc_ed25519_public(pub, seed) != NXC_OK) return NXSIGN_ERR_CRYPTO;
    nxsign_key_t key;
    if (nxsign_key_init(&key, pub, "") != NXSIGN_OK) return NXSIGN_ERR_CRYPTO;

    for (size_t i = 0; i < NXSIGN_BLOCK_SIZE; i++) block[i] = 0;
    for (size_t i = 0; i < 4; i++) block[i] = (uint8_t)magic[i];
    wr16(block + 4, NXSIGN_VERSION);
    wr16(block + 6, NXSIGN_ALG_ED25519);
    for (size_t i = 0; i < NXSIGN_ID_LEN; i++) block[8 + i] = key.id[i];

    uint8_t msg[MSG_LEN];
    if (make_message(data, len, block, msg) != NXSIGN_OK) return NXSIGN_ERR_CRYPTO;
    if (nxc_ed25519_sign(block + 40, msg, sizeof(msg), seed) != NXC_OK) return NXSIGN_ERR_CRYPTO;
    /* Never hand out a signature that does not verify */
    if (nxsign_block_verify(magic, data, len, block, &key, 1, 0) != NXSIGN_OK) return NXSIGN_ERR_CRYPTO;
    return NXSIGN_OK;
}

nxsign_status_t nxsign_block_verify(const char magic[4], const uint8_t *data, size_t len,
                                    const uint8_t block[NXSIGN_BLOCK_SIZE],
                                    const nxsign_key_t *keys, size_t n, size_t *which) {
    if (!magic || !data || !block || (n > 0 && !keys)) return NXSIGN_ERR_ARG;
    const uint8_t *b = block;
    for (size_t i = 0; i < 4; i++) {
        if (b[i] != (uint8_t)magic[i]) return NXSIGN_ERR_BLOCK;
    }
    if (rd16(b + 4) != NXSIGN_VERSION || rd16(b + 6) != NXSIGN_ALG_ED25519) return NXSIGN_ERR_BLOCK;
    for (size_t i = 104; i < NXSIGN_BLOCK_SIZE; i++) {
        if (b[i] != 0) return NXSIGN_ERR_BLOCK;
    }

    size_t k = 0;
    for (; k < n; k++) {
        if (same(keys[k].id, b + 8, NXSIGN_ID_LEN)) break;
    }
    if (k == n) return NXSIGN_ERR_UNKNOWN_KEY;

    uint8_t msg[MSG_LEN];
    if (make_message(data, len, b, msg) != NXSIGN_OK) return NXSIGN_ERR_CRYPTO;
    if (nxc_ed25519_verify(b + 40, msg, sizeof(msg), keys[k].pub) != NXC_OK) return NXSIGN_ERR_BAD_SIGNATURE;
    if (which) *which = k;
    return NXSIGN_OK;
}

nxsign_status_t nxsign_sign(const uint8_t *pkg, size_t len, const uint8_t seed[NXSIGN_KEY_LEN],
                            uint8_t *out, size_t cap, size_t *out_len) {
    if (!pkg || !seed || !out || !out_len) return NXSIGN_ERR_ARG;
    nxpkg_t p;
    if (nxpkg_open(pkg, len, &p) != NXPKG_OK || nxpkg_verify(&p) != NXPKG_OK) return NXSIGN_ERR_PACKAGE;
    if (p.flags != 0 || (size_t)p.total_size != len) return NXSIGN_ERR_PACKAGE;   /* already signed or trailing bytes */
    if (cap < len + NXPKG_SIGNATURE_SIZE) return NXSIGN_ERR_ARG;

    for (size_t i = 0; i < len; i++) out[i] = pkg[i];
    /* Set the flag and refresh the header checksum (bytes 0..43) */
    wr16(out + 6, (uint16_t)(rd16(out + 6) | NXPKG_FLAG_SIGNED));
    wr32(out + 44, nxpkg_crc32(0, out, 44));

    nxsign_status_t st = nxsign_block_make(NXSIGN_MAGIC, out, len, seed, out + len);
    if (st != NXSIGN_OK) return st;

    /* Read back: never hand out a package that does not open */
    nxpkg_t check;
    *out_len = len + NXPKG_SIGNATURE_SIZE;
    if (nxpkg_open(out, *out_len, &check) != NXPKG_OK || !check.signature) return NXSIGN_ERR_PACKAGE;
    return NXSIGN_OK;
}

nxsign_status_t nxsign_verify(const nxpkg_t *pkg, const nxsign_key_t *keys, size_t n, size_t *which) {
    if (!pkg || !pkg->base || (n > 0 && !keys)) return NXSIGN_ERR_ARG;
    if (!(pkg->flags & NXPKG_FLAG_SIGNED) || !pkg->signature) return NXSIGN_ERR_UNSIGNED;
    return nxsign_block_verify(NXSIGN_MAGIC, pkg->base, pkg->total_size, pkg->signature, keys, n, which);
}

const char *nxsign_strerror(nxsign_status_t status) {
    switch (status) {
    case NXSIGN_OK:                return "signed by a trusted key";
    case NXSIGN_ERR_ARG:           return "invalid argument";
    case NXSIGN_ERR_PACKAGE:       return "not a valid unsigned package";
    case NXSIGN_ERR_UNSIGNED:      return "the package is not signed";
    case NXSIGN_ERR_BLOCK:         return "the signature block is malformed";
    case NXSIGN_ERR_UNKNOWN_KEY:   return "signed by a key that is not trusted";
    case NXSIGN_ERR_BAD_SIGNATURE: return "the signature does not match the package";
    case NXSIGN_ERR_KEY_TEXT:      return "malformed key file";
    case NXSIGN_ERR_CRYPTO:        return "the cryptography library refused the key";
    }
    return "unknown error";
}
