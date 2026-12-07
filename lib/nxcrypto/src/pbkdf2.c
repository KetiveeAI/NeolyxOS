/*
 * nxcrypto - PBKDF2 (RFC 8018 section 5.2).
 *
 *   DK = T_1 | T_2 | ... | T_l
 *   T_i = U_1 ^ U_2 ^ ... ^ U_c
 *   U_1 = HMAC(P, S | INT_32_BE(i)),  U_j = HMAC(P, U_{j-1})
 *
 * The HMAC key schedule (the two padded-key blocks) is absorbed once and
 * the keyed context is copied for every U_j, so one iteration costs two
 * compression calls for SHA-256 instead of four.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxcrypto/pbkdf2.h"
#include "internal.h"

int nxc_pbkdf2(nxc_hash_alg_t alg,
               const void *password, size_t password_len,
               const void *salt, size_t salt_len,
               uint32_t iterations,
               uint8_t *out, size_t out_len) {
    if (out == NULL) return NXC_ERR_ARG;
    size_t dl = nxc_hash_digest_len(alg);
    int rc = NXC_OK;
    if (dl == 0 || iterations == 0 ||
        (password == NULL && password_len != 0) || (salt == NULL && salt_len != 0)) {
        rc = NXC_ERR_ARG;
    } else if (out_len == 0 || iterations > NXC_PBKDF2_MAX_ITERATIONS ||
               (out_len - 1) / dl >= 0xffffffffu) {      /* more than 2^32 - 1 blocks */
        rc = NXC_ERR_LENGTH;
    }
    if (rc != NXC_OK) {
        nxc_memzero(out, out_len);
        return rc;
    }

    nxc_hmac_ctx keyed, work;
    uint8_t u[NXC_HASH_MAX_DIGEST_LEN];
    uint8_t t[NXC_HASH_MAX_DIGEST_LEN];
    uint8_t be[4];

    rc = nxc_hmac_init(&keyed, alg, password, password_len);

    size_t done = 0;
    uint32_t block = 1;
    while (rc == NXC_OK && done < out_len) {
        nxc_store32_be(be, block);
        work = keyed;
        rc = nxc_hmac_update(&work, salt, salt_len);
        if (rc == NXC_OK) rc = nxc_hmac_update(&work, be, sizeof(be));
        if (rc == NXC_OK) rc = nxc_hmac_final(&work, u, sizeof(u));
        if (rc != NXC_OK) break;
        nxc_copy(t, u, dl);

        for (uint32_t j = 1; j < iterations; j++) {
            work = keyed;
            rc = nxc_hmac_update(&work, u, dl);
            if (rc == NXC_OK) rc = nxc_hmac_final(&work, u, sizeof(u));
            if (rc != NXC_OK) break;
            for (size_t k = 0; k < dl; k++) t[k] ^= u[k];
        }
        if (rc != NXC_OK) break;

        size_t take = out_len - done < dl ? out_len - done : dl;
        nxc_copy(out + done, t, take);
        done += take;
        block++;
    }

    nxc_hmac_wipe(&keyed);
    nxc_hmac_wipe(&work);
    nxc_memzero(u, sizeof(u));
    nxc_memzero(t, sizeof(t));
    if (rc != NXC_OK) nxc_memzero(out, out_len);
    return rc;
}

int nxc_pbkdf2_sha256(const void *password, size_t password_len,
                      const void *salt, size_t salt_len,
                      uint32_t iterations,
                      uint8_t *out, size_t out_len) {
    return nxc_pbkdf2(NXC_HASH_SHA256, password, password_len, salt, salt_len,
                      iterations, out, out_len);
}

int nxc_pbkdf2_sha512(const void *password, size_t password_len,
                      const void *salt, size_t salt_len,
                      uint32_t iterations,
                      uint8_t *out, size_t out_len) {
    return nxc_pbkdf2(NXC_HASH_SHA512, password, password_len, salt, salt_len,
                      iterations, out, out_len);
}
