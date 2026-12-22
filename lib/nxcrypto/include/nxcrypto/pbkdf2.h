/*
 * nxcrypto - PBKDF2 (RFC 8018 section 5.2, NIST SP 800-132)
 *
 * Password-based key derivation over HMAC-SHA-256, HMAC-SHA-384 or
 * HMAC-SHA-512. Deliberately slow: the caller chooses the iteration
 * count and stores it next to the salt. OWASP's 2023 guidance is at
 * least 600,000 iterations for HMAC-SHA-256 and 210,000 for
 * HMAC-SHA-512; the library enforces no minimum, because verifying an
 * existing record must use the count that record was made with.
 *
 * The password is secret: the running time depends on its length (as
 * with any HMAC) and on the iteration count and output length, never on
 * its contents. All intermediates are wiped before returning.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXCRYPTO_PBKDF2_H
#define NXCRYPTO_PBKDF2_H

#include "nxcrypto/hmac.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Largest iteration count accepted (a guard against a corrupt or hostile
 * stored count turning one derivation into hours of work). */
#define NXC_PBKDF2_MAX_ITERATIONS 100000000u

/*
 * Fills out[0..out_len) with PBKDF2-HMAC-<alg>(password, salt, iterations).
 *
 * password may be NULL only when password_len is 0, salt only when
 * salt_len is 0. Returns NXC_ERR_ARG for a NULL out, an unknown alg, or
 * iterations == 0; NXC_ERR_LENGTH when out_len is 0, iterations is above
 * NXC_PBKDF2_MAX_ITERATIONS, or out_len is above (2^32 - 1) * digest
 * length. On any failure out is zeroed.
 */
int nxc_pbkdf2(nxc_hash_alg_t alg,
               const void *password, size_t password_len,
               const void *salt, size_t salt_len,
               uint32_t iterations,
               uint8_t *out, size_t out_len);

/* PBKDF2-HMAC-SHA-256, the form the NeolyxOS vault and account store use. */
int nxc_pbkdf2_sha256(const void *password, size_t password_len,
                      const void *salt, size_t salt_len,
                      uint32_t iterations,
                      uint8_t *out, size_t out_len);

/* PBKDF2-HMAC-SHA-512. */
int nxc_pbkdf2_sha512(const void *password, size_t password_len,
                      const void *salt, size_t salt_len,
                      uint32_t iterations,
                      uint8_t *out, size_t out_len);

/*
 * Resumable form for callers that must stay responsive (a window server
 * checking a password between frames): the same result as nxc_pbkdf2, one
 * output block at most.
 *
 *   nxc_pbkdf2_begin(&c, alg, pw, pw_len, salt, salt_len, iterations);
 *   do rc = nxc_pbkdf2_step(&c, 2000, &left); while (rc == NXC_OK && left);
 *   nxc_pbkdf2_finish(&c, out, out_len);
 *
 * password and salt are not needed after begin; the caller can wipe them.
 * The context is as secret as the password: finish wipes it whatever it
 * returns, as does any failing step, and nxc_pbkdf2_wipe ends a derivation
 * early.
 */
typedef struct {
    nxc_hmac_ctx keyed;
    uint8_t      u[NXC_HASH_MAX_DIGEST_LEN];
    uint8_t      t[NXC_HASH_MAX_DIGEST_LEN];
    uint32_t     digest_len;
    uint32_t     left;              /* iterations still to run */
    uint32_t     magic;             /* set by begin, cleared by wipe */
} nxc_pbkdf2_ctx;

/* NXC_ERR_ARG and NXC_ERR_LENGTH as for nxc_pbkdf2. */
int  nxc_pbkdf2_begin(nxc_pbkdf2_ctx *ctx, nxc_hash_alg_t alg,
                      const void *password, size_t password_len,
                      const void *salt, size_t salt_len, uint32_t iterations);
/* Run at most max_iterations; *left is how many remain. NXC_ERR_STATE when
 * the context was not begun. */
int  nxc_pbkdf2_step(nxc_pbkdf2_ctx *ctx, uint32_t max_iterations, uint32_t *left);
/* NXC_ERR_STATE while iterations remain; NXC_ERR_LENGTH when out_len is 0
 * or above one digest. out is zeroed on failure. */
int  nxc_pbkdf2_finish(nxc_pbkdf2_ctx *ctx, uint8_t *out, size_t out_len);
void nxc_pbkdf2_wipe(nxc_pbkdf2_ctx *ctx);

#ifdef __cplusplus
}
#endif

#endif /* NXCRYPTO_PBKDF2_H */
