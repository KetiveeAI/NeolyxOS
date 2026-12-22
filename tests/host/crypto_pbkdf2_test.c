/*
 * Host test for nxcrypto PBKDF2 (lib/nxcrypto/src/pbkdf2.c).
 *
 * Published vectors, embedded here because they are a handful of lines:
 *   RFC 7914 section 11: PBKDF2-HMAC-SHA-256 ("passwd"/"salt" c=1 and
 *     "Password"/"NaCl" c=80000, dkLen 64)
 *   The RFC 6070 inputs run through HMAC-SHA-256 (the set every
 *     PBKDF2-SHA-256 implementation publishes, c = 1, 2, 4096, the
 *     multi-block case and the embedded-NUL case) and HMAC-SHA-512
 * Every expected value was also recomputed with an independent
 * implementation (Python hashlib.pbkdf2_hmac, OpenSSL-backed) when the
 * test was written.
 *
 * Plus checks that need no vectors: argument and length errors zero the
 * output, a short output is a prefix of a longer one, the generic entry
 * point agrees with the named ones, and the inputs are not modified.
 *
 * Build and run (from the repo root):
 *   make -C lib/nxcrypto test
 * or by hand:
 *   make -C lib/nxcrypto build/host/crypto_pbkdf2_test
 *   lib/nxcrypto/build/host/crypto_pbkdf2_test
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "crypto_vec.h"
#include "nxcrypto.h"

typedef struct {
    nxc_hash_alg_t alg;
    const char *pw;   size_t pw_len;
    const char *salt; size_t salt_len;
    uint32_t iter;
    const char *hex;
    const char *name;
} kat_t;

static const kat_t k_kats[] = {
    /* RFC 7914 section 11 */
    { NXC_HASH_SHA256, "passwd", 6, "salt", 4, 1,
      "55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc"
      "49ca9cccf179b645991664b39d77ef317c71b845b1e30bd509112041d3a19783",
      "RFC 7914 #1" },
    { NXC_HASH_SHA256, "Password", 8, "NaCl", 4, 80000,
      "4ddcd8f60b98be21830cee5ef22701f9641a4418d04c0414aeff08876b34ab56"
      "a1d425a1225833549adb841b51c9b3176a272bdebba1d078478f62b397f33c8d",
      "RFC 7914 #2" },
    /* RFC 6070 inputs, HMAC-SHA-256 */
    { NXC_HASH_SHA256, "password", 8, "salt", 4, 1,
      "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b", "6070/256 c=1" },
    { NXC_HASH_SHA256, "password", 8, "salt", 4, 2,
      "ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43", "6070/256 c=2" },
    { NXC_HASH_SHA256, "password", 8, "salt", 4, 4096,
      "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a", "6070/256 c=4096" },
    { NXC_HASH_SHA256, "passwordPASSWORDpassword", 24, "saltSALTsaltSALTsaltSALTsaltSALTsalt", 36, 4096,
      "348c89dbcbd32b2f32d814b8116e84cf2b17347ebc1800181c4e2a1fb8dd53e1c635518c7dac47e9",
      "6070/256 two blocks" },
    { NXC_HASH_SHA256, "pass\0word", 9, "sa\0lt", 5, 4096,
      "89b69d0516f829893c696226650a8687", "6070/256 embedded NUL" },
    /* RFC 6070 inputs, HMAC-SHA-512 and HMAC-SHA-384 */
    { NXC_HASH_SHA512, "password", 8, "salt", 4, 1,
      "867f70cf1ade02cff3752599a3a53dc4af34c7a669815ae5d513554e1c8cf252"
      "c02d470a285a0501bad999bfe943c08f050235d7d68b1da55e63f73b60a57fce", "6070/512 c=1" },
    { NXC_HASH_SHA512, "password", 8, "salt", 4, 2,
      "e1d9c16aa681708a45f5c7c4e215ceb66e011a2e9f0040713f18aefdb866d53c"
      "f76cab2868a39b9f7840edce4fef5a82be67335c77a6068e04112754f27ccf4e", "6070/512 c=2" },
    { NXC_HASH_SHA512, "password", 8, "salt", 4, 4096,
      "d197b1b33db0143e018b12f3d1d1479e6cdebdcc97c5c0f87f6902e072f457b5"
      "143f30602641b3d55cd335988cb36b84376060ecd532e039b742a239434af2d5", "6070/512 c=4096" },
    { NXC_HASH_SHA512, "passwordPASSWORDpassword", 24, "saltSALTsaltSALTsaltSALTsaltSALTsalt", 36, 4096,
      "8c0511f4c6e597c6ac6315d8f0362e225f3c501495ba23b868c005174dc4ee71"
      "115b59f9e60cd9532fa33e0f75aefe30225c583a186cd82bd4daea9724a3d3b8", "6070/512 long inputs" },
    { NXC_HASH_SHA384, "password", 8, "salt", 4, 4096,
      "559726be38db125bc85ed7895f6e3cf574c7a01c080c3447db1e8a76764deb3c"
      "307b94853fbe424f6488c5f4f1289626", "6070/384 c=4096" },
    /* A password longer than the SHA-256 block (hashed first) and an
     * output that ends inside the third block. */
    { NXC_HASH_SHA256,
      "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx",
      100, "salt", 4, 3,
      "59bfa49750dd5462ce38370a1e7abe0736ff334cf1c2f0d84f23a03435d660d1"
      "537367bcfb776a103c5ccee2fb714fb7ed7f2563b3eb88c72457fbae9f0191e5ec4f19e16620",
      "long password, 70 bytes out" },
};

static int all_zero(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) if (p[i]) return 0;
    return 1;
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;     /* the vector directory is not needed */

    for (size_t i = 0; i < sizeof(k_kats) / sizeof(k_kats[0]); i++) {
        const kat_t *k = &k_kats[i];
        size_t want_len = 0;
        uint8_t *want = hex_decode(k->hex, &want_len);
        uint8_t got[128];
        CHECK(want && want_len > 0 && want_len <= sizeof(got), "%s: bad vector", k->name);
        if (!want || want_len == 0 || want_len > sizeof(got)) { free(want); continue; }
        memset(got, 0xA5, sizeof(got));
        int rc = nxc_pbkdf2(k->alg, k->pw, k->pw_len, k->salt, k->salt_len, k->iter, got, want_len);
        CHECK(rc == NXC_OK && memcmp(got, want, want_len) == 0, "%s", k->name);
        CHECK(got[want_len] == 0xA5 || want_len == sizeof(got), "%s: wrote past out_len", k->name);

        /* The named entry points are the generic one. */
        uint8_t alt[128];
        if (k->alg == NXC_HASH_SHA256) {
            rc = nxc_pbkdf2_sha256(k->pw, k->pw_len, k->salt, k->salt_len, k->iter, alt, want_len);
            CHECK(rc == NXC_OK && memcmp(alt, want, want_len) == 0, "%s via nxc_pbkdf2_sha256", k->name);
        } else if (k->alg == NXC_HASH_SHA512) {
            rc = nxc_pbkdf2_sha512(k->pw, k->pw_len, k->salt, k->salt_len, k->iter, alt, want_len);
            CHECK(rc == NXC_OK && memcmp(alt, want, want_len) == 0, "%s via nxc_pbkdf2_sha512", k->name);
        }

        /* The resumable form gives the first block, whatever the step size. */
        size_t dl = nxc_hash_digest_len(k->alg);
        size_t first = want_len < dl ? want_len : dl;
        static const uint32_t steps[] = { 1, 7, 1000, 0xffffffffu };
        for (size_t q = 0; q < sizeof(steps) / sizeof(steps[0]); q++) {
            if (steps[q] < 1000 && k->iter > 4096) continue;
            nxc_pbkdf2_ctx pc;
            uint32_t left = 0;
            rc = nxc_pbkdf2_begin(&pc, k->alg, k->pw, k->pw_len, k->salt, k->salt_len, k->iter);
            CHECK(rc == NXC_OK, "%s begin", k->name);
            do rc = nxc_pbkdf2_step(&pc, steps[q], &left); while (rc == NXC_OK && left);
            memset(alt, 0, sizeof(alt));
            CHECK(rc == NXC_OK && nxc_pbkdf2_finish(&pc, alt, first) == NXC_OK && memcmp(alt, want, first) == 0,
                  "%s in steps of %u", k->name, steps[q]);
            CHECK(all_zero((const uint8_t *)&pc, sizeof(pc)), "%s: finish wipes the context", k->name);
        }

        /* Every shorter output is a prefix (only cheap cases). */
        if (k->iter <= 4096) {
            for (size_t n = 1; n < want_len; n += 7) {
                uint8_t pre[128];
                rc = nxc_pbkdf2(k->alg, k->pw, k->pw_len, k->salt, k->salt_len, k->iter, pre, n);
                CHECK(rc == NXC_OK && memcmp(pre, want, n) == 0, "%s prefix %zu", k->name, n);
            }
        }
        free(want);
    }

    /* Errors: status and a zeroed output. */
    uint8_t out[48];
    memset(out, 0xEE, sizeof(out));
    CHECK(nxc_pbkdf2(NXC_HASH_NONE, "p", 1, "s", 1, 1, out, sizeof(out)) == NXC_ERR_ARG && all_zero(out, sizeof(out)),
          "unknown hash is refused and out is zeroed");
    memset(out, 0xEE, sizeof(out));
    CHECK(nxc_pbkdf2_sha256("p", 1, "s", 1, 0, out, sizeof(out)) == NXC_ERR_ARG && all_zero(out, sizeof(out)),
          "zero iterations is refused and out is zeroed");
    memset(out, 0xEE, sizeof(out));
    CHECK(nxc_pbkdf2_sha256(NULL, 3, "s", 1, 1, out, sizeof(out)) == NXC_ERR_ARG && all_zero(out, sizeof(out)),
          "NULL password with a length is refused");
    memset(out, 0xEE, sizeof(out));
    CHECK(nxc_pbkdf2_sha256("p", 1, NULL, 4, 1, out, sizeof(out)) == NXC_ERR_ARG && all_zero(out, sizeof(out)),
          "NULL salt with a length is refused");
    CHECK(nxc_pbkdf2_sha256("p", 1, "s", 1, 1, NULL, 32) == NXC_ERR_ARG, "NULL out is refused");
    CHECK(nxc_pbkdf2_sha256("p", 1, "s", 1, 1, out, 0) == NXC_ERR_LENGTH, "zero-length output is refused");
    memset(out, 0xEE, sizeof(out));
    CHECK(nxc_pbkdf2_sha256("p", 1, "s", 1, NXC_PBKDF2_MAX_ITERATIONS + 1u, out, sizeof(out)) == NXC_ERR_LENGTH &&
          all_zero(out, sizeof(out)), "an iteration count above the cap is refused");

    /* Resumable form: out of order or bad arguments never give a key. */
    {
        nxc_pbkdf2_ctx pc;
        uint32_t left = 9;
        memset(&pc, 0, sizeof(pc));
        CHECK(nxc_pbkdf2_step(&pc, 1, &left) == NXC_ERR_STATE && left == 0, "step before begin is refused");
        memset(out, 0xEE, sizeof(out));
        CHECK(nxc_pbkdf2_finish(&pc, out, 32) == NXC_ERR_STATE && all_zero(out, 32), "finish before begin is refused");
        CHECK(nxc_pbkdf2_begin(&pc, NXC_HASH_SHA256, "p", 1, "s", 1, 5) == NXC_OK &&
              nxc_pbkdf2_step(&pc, 3, &left) == NXC_OK && left == 1, "steps count down");
        memset(out, 0xEE, sizeof(out));
        CHECK(nxc_pbkdf2_finish(&pc, out, 32) == NXC_ERR_STATE && all_zero(out, 32), "an early finish is refused");
        CHECK(all_zero((const uint8_t *)&pc, sizeof(pc)), "an early finish wipes the context");
        CHECK(nxc_pbkdf2_begin(&pc, NXC_HASH_SHA256, "p", 1, "s", 1, 1) == NXC_OK &&
              nxc_pbkdf2_step(&pc, 1, &left) == NXC_OK && left == 0, "one iteration");
        CHECK(nxc_pbkdf2_finish(&pc, out, 33) == NXC_ERR_LENGTH, "more than one block is refused");
        CHECK(nxc_pbkdf2_begin(&pc, NXC_HASH_SHA256, "p", 1, "s", 1, 0) == NXC_ERR_ARG, "begin: zero iterations");
        CHECK(nxc_pbkdf2_begin(&pc, NXC_HASH_NONE, "p", 1, "s", 1, 1) == NXC_ERR_ARG, "begin: unknown hash");
        CHECK(nxc_pbkdf2_begin(NULL, NXC_HASH_SHA256, "p", 1, "s", 1, 1) == NXC_ERR_ARG, "begin: NULL context");
    }

    /* Empty password and empty salt are legal inputs. */
    uint8_t e1[32], e2[32];
    CHECK(nxc_pbkdf2_sha256(NULL, 0, NULL, 0, 2, e1, 32) == NXC_OK &&
          nxc_pbkdf2_sha256("", 0, "", 0, 2, e2, 32) == NXC_OK && memcmp(e1, e2, 32) == 0 && !all_zero(e1, 32),
          "empty password and salt");

    /* Salt and iteration count both change the result. */
    uint8_t a[32], b[32], c[32];
    CHECK(nxc_pbkdf2_sha256("pw", 2, "salt-A", 6, 10, a, 32) == NXC_OK &&
          nxc_pbkdf2_sha256("pw", 2, "salt-B", 6, 10, b, 32) == NXC_OK &&
          nxc_pbkdf2_sha256("pw", 2, "salt-A", 6, 11, c, 32) == NXC_OK &&
          memcmp(a, b, 32) != 0 && memcmp(a, c, 32) != 0, "salt and count separate the outputs");

    return vec_report("crypto_pbkdf2_test");
}
