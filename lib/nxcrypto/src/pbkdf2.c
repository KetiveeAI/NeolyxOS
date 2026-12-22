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

/* U_1 for output block number block, into u and t. */
static int first_round(const nxc_hmac_ctx *keyed, const void *salt, size_t salt_len,
                       uint32_t block, size_t dl, uint8_t *u, uint8_t *t) {
    nxc_hmac_ctx work = *keyed;
    uint8_t be[4];
    nxc_store32_be(be, block);
    int rc = nxc_hmac_update(&work, salt, salt_len);
    if (rc == NXC_OK) rc = nxc_hmac_update(&work, be, sizeof(be));
    if (rc == NXC_OK) rc = nxc_hmac_final(&work, u, NXC_HASH_MAX_DIGEST_LEN);
    if (rc == NXC_OK) nxc_copy(t, u, dl);
    nxc_hmac_wipe(&work);
    return rc;
}

/* n more rounds: U_j = HMAC(P, U_{j-1}), t ^= U_j. */
static int more_rounds(const nxc_hmac_ctx *keyed, uint32_t n, size_t dl, uint8_t *u, uint8_t *t) {
    nxc_hmac_ctx work;
    int rc = NXC_OK;
    for (uint32_t j = 0; j < n; j++) {
        work = *keyed;
        rc = nxc_hmac_update(&work, u, dl);
        if (rc == NXC_OK) rc = nxc_hmac_final(&work, u, NXC_HASH_MAX_DIGEST_LEN);
        if (rc != NXC_OK) break;
        for (size_t k = 0; k < dl; k++) t[k] ^= u[k];
    }
    nxc_hmac_wipe(&work);
    return rc;
}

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

    nxc_hmac_ctx keyed;
    uint8_t u[NXC_HASH_MAX_DIGEST_LEN];
    uint8_t t[NXC_HASH_MAX_DIGEST_LEN];

    rc = nxc_hmac_init(&keyed, alg, password, password_len);

    size_t done = 0;
    uint32_t block = 1;
    while (rc == NXC_OK && done < out_len) {
        rc = first_round(&keyed, salt, salt_len, block, dl, u, t);
        if (rc == NXC_OK) rc = more_rounds(&keyed, iterations - 1, dl, u, t);
        if (rc != NXC_OK) break;

        size_t take = out_len - done < dl ? out_len - done : dl;
        nxc_copy(out + done, t, take);
        done += take;
        block++;
    }

    nxc_hmac_wipe(&keyed);
    nxc_memzero(u, sizeof(u));
    nxc_memzero(t, sizeof(t));
    if (rc != NXC_OK) nxc_memzero(out, out_len);
    return rc;
}

/* ---- resumable form (one output block) ---- */

void nxc_pbkdf2_wipe(nxc_pbkdf2_ctx *ctx) {
    if (ctx != NULL) nxc_memzero(ctx, sizeof(*ctx));
}

int nxc_pbkdf2_begin(nxc_pbkdf2_ctx *ctx, nxc_hash_alg_t alg,
                     const void *password, size_t password_len,
                     const void *salt, size_t salt_len, uint32_t iterations) {
    if (ctx == NULL) return NXC_ERR_ARG;
    nxc_memzero(ctx, sizeof(*ctx));
    size_t dl = nxc_hash_digest_len(alg);
    if (dl == 0 || iterations == 0 ||
        (password == NULL && password_len != 0) || (salt == NULL && salt_len != 0))
        return NXC_ERR_ARG;
    if (iterations > NXC_PBKDF2_MAX_ITERATIONS) return NXC_ERR_LENGTH;
    int rc = nxc_hmac_init(&ctx->keyed, alg, password, password_len);
    if (rc == NXC_OK) rc = first_round(&ctx->keyed, salt, salt_len, 1, dl, ctx->u, ctx->t);
    if (rc != NXC_OK) { nxc_pbkdf2_wipe(ctx); return rc; }
    ctx->digest_len = (uint32_t)dl;
    ctx->left = iterations - 1;
    ctx->magic = NXC_CTX_MAGIC;
    return NXC_OK;
}

int nxc_pbkdf2_step(nxc_pbkdf2_ctx *ctx, uint32_t max_iterations, uint32_t *left) {
    if (left != NULL) *left = 0;
    if (ctx == NULL || left == NULL) return NXC_ERR_ARG;
    if (ctx->magic != NXC_CTX_MAGIC) return NXC_ERR_STATE;
    uint32_t n = ctx->left < max_iterations ? ctx->left : max_iterations;
    int rc = more_rounds(&ctx->keyed, n, ctx->digest_len, ctx->u, ctx->t);
    if (rc != NXC_OK) { nxc_pbkdf2_wipe(ctx); return rc; }
    ctx->left -= n;
    *left = ctx->left;
    return NXC_OK;
}

int nxc_pbkdf2_finish(nxc_pbkdf2_ctx *ctx, uint8_t *out, size_t out_len) {
    int rc = NXC_OK;
    if (ctx == NULL || out == NULL) rc = NXC_ERR_ARG;
    else if (ctx->magic != NXC_CTX_MAGIC || ctx->left != 0) rc = NXC_ERR_STATE;
    else if (out_len == 0 || out_len > ctx->digest_len) rc = NXC_ERR_LENGTH;
    if (rc == NXC_OK) nxc_copy(out, ctx->t, out_len);
    else if (out != NULL) nxc_memzero(out, out_len);
    nxc_pbkdf2_wipe(ctx);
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
