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

#ifdef __cplusplus
}
#endif

#endif /* NXCRYPTO_PBKDF2_H */
