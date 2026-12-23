/*
 * NeolyxOS SDK - .nxpkg signatures (Ed25519)
 *
 * A signed package is an ordinary version 2 package with
 * NXPKG_FLAG_SIGNED set in its header (the header checksum covers it) and
 * a signature block of NXPKG_SIGNATURE_SIZE (128) bytes right after
 * total_size. The file is exactly total_size + 128 bytes.
 *
 * Signature block (little-endian):
 *
 *   0    4   magic       "NXSG"
 *   4    u16 version     1
 *   6    u16 algorithm   1 = Ed25519
 *   8    32  key_id      SHA-256 of the signer's 32-byte public key
 *   40   64  signature   Ed25519 over the 72-byte message below
 *   104  24  reserved    0
 *
 * Signed message: block bytes 0..39 (magic, version, algorithm, key_id)
 * followed by SHA-256 of package bytes 0 .. total_size-1 (header with the
 * flag set, manifest, table, data). Every byte of the file except the
 * signature itself is therefore covered, including the key that is claimed.
 *
 * The same block, with another magic, signs the store's files
 * (sdk/nxpkg/nxcatalogue.h). The magic is part of the signed message, so a
 * signature of one kind of file can never pass for another kind.
 *
 * Keys are text files, one line each:
 *   public:  "nxpkg-ed25519-public <64 hex digits>"
 *   secret:  "nxpkg-ed25519-secret <64 hex digits of the seed>"
 * Trusted public keys live in /System/Library/Keys/packages/ on NeolyxOS
 * (read-only under System Integrity Protection). Secret keys never enter
 * the repository or the image.
 *
 * Freestanding (no libc, no allocation); needs lib/nxcrypto.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_SDK_NXSIGN_H
#define NEOLYX_SDK_NXSIGN_H

#include <stdint.h>
#include <stddef.h>
#include "nxpkg.h"

#define NXSIGN_MAGIC          "NXSG"
#define NXSIGN_MAGIC_KEYS     "NXKS"  /* key list of the store */
#define NXSIGN_MAGIC_CATALOGUE "NXCS" /* catalogue of the store */
#define NXSIGN_BLOCK_SIZE     NXPKG_SIGNATURE_SIZE
#define NXSIGN_VERSION        1
#define NXSIGN_ALG_ED25519    1
#define NXSIGN_KEY_LEN        32
#define NXSIGN_ID_LEN         32
#define NXSIGN_SIG_LEN        64
#define NXSIGN_NAME_MAX       48
#define NXSIGN_MAX_KEYS       16      /* trusted keys a verifier loads */
#define NXSIGN_KEY_TEXT_MAX   256     /* a key file is never longer */

typedef enum {
    NXSIGN_OK = 0,
    NXSIGN_ERR_ARG,          /* NULL pointer or bad size */
    NXSIGN_ERR_PACKAGE,      /* not a valid package to sign */
    NXSIGN_ERR_UNSIGNED,     /* the package carries no signature */
    NXSIGN_ERR_BLOCK,        /* the signature block is malformed */
    NXSIGN_ERR_UNKNOWN_KEY,  /* signed by a key that is not trusted */
    NXSIGN_ERR_BAD_SIGNATURE,/* the signature does not match */
    NXSIGN_ERR_KEY_TEXT,     /* a key file is malformed */
    NXSIGN_ERR_CRYPTO        /* the crypto library refused (bad key) */
} nxsign_status_t;

typedef struct {
    uint8_t pub[NXSIGN_KEY_LEN];
    uint8_t id[NXSIGN_ID_LEN];        /* SHA-256(pub) */
    char name[NXSIGN_NAME_MAX];       /* for logs: usually the file name */
} nxsign_key_t;

/** Parse a public key file. Returns NXSIGN_OK or NXSIGN_ERR_KEY_TEXT. */
nxsign_status_t nxsign_parse_public(const char *text, size_t len, uint8_t pub[NXSIGN_KEY_LEN]);

/** Parse a secret key file (the 32-byte seed). */
nxsign_status_t nxsign_parse_secret(const char *text, size_t len, uint8_t seed[NXSIGN_KEY_LEN]);

/** Fill @key from a public key and a display name (truncated to fit). */
nxsign_status_t nxsign_key_init(nxsign_key_t *key, const uint8_t pub[NXSIGN_KEY_LEN], const char *name);

/**
 * nxsign_format_public / nxsign_format_secret - The key file text, with a
 * trailing newline and NUL, into @out (at least NXSIGN_KEY_TEXT_MAX bytes).
 */
nxsign_status_t nxsign_format_public(const uint8_t pub[NXSIGN_KEY_LEN], char *out, size_t cap);
nxsign_status_t nxsign_format_secret(const uint8_t seed[NXSIGN_KEY_LEN], char *out, size_t cap);

/**
 * nxsign_sign - Sign an unsigned package.
 * @pkg, @len:  an unsigned package; @len must equal its total_size
 * @seed:       the secret key
 * @out, @cap:  at least @len + NXPKG_SIGNATURE_SIZE bytes; receives the
 *              signed package (the flag set, header checksum updated,
 *              signature block appended)
 * @out_len:    receives the signed size
 * The input must pass nxpkg_open and nxpkg_verify.
 */
nxsign_status_t nxsign_sign(const uint8_t *pkg, size_t len, const uint8_t seed[NXSIGN_KEY_LEN],
                            uint8_t *out, size_t cap, size_t *out_len);

/**
 * nxsign_verify - Check the signature of an opened package.
 * @pkg:        from nxpkg_open() on the whole file
 * @keys, @n:   the trusted keys
 * @which:      optional; receives the index of the key that signed it
 * Returns NXSIGN_OK only for a well-formed block, signed by one of @keys,
 * whose signature verifies. Anything else means "do not trust".
 */
nxsign_status_t nxsign_verify(const nxpkg_t *pkg, const nxsign_key_t *keys, size_t n, size_t *which);

/**
 * nxsign_block_make - Sign @len bytes at @data and write the block.
 * @magic: NXSIGN_MAGIC, NXSIGN_MAGIC_KEYS or NXSIGN_MAGIC_CATALOGUE
 * @block: receives NXSIGN_BLOCK_SIZE bytes; must not overlap @data
 * The block is verified before NXSIGN_OK is returned.
 */
nxsign_status_t nxsign_block_make(const char magic[4], const uint8_t *data, size_t len,
                                  const uint8_t seed[NXSIGN_KEY_LEN], uint8_t block[NXSIGN_BLOCK_SIZE]);

/**
 * nxsign_block_verify - Check a block over @len bytes at @data.
 * @keys, @n, @which: as for nxsign_verify
 */
nxsign_status_t nxsign_block_verify(const char magic[4], const uint8_t *data, size_t len,
                                    const uint8_t block[NXSIGN_BLOCK_SIZE],
                                    const nxsign_key_t *keys, size_t n, size_t *which);

/** nxsign_strerror - Fixed English text for a status. Never NULL. */
const char *nxsign_strerror(nxsign_status_t status);

#endif /* NEOLYX_SDK_NXSIGN_H */
