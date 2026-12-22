/*
 * nxtls - root store loading.
 *
 * Turns a root CA file into the parsed anchors nxt_trust_store needs.
 * The file may hold PEM blocks ("-----BEGIN CERTIFICATE-----", the format
 * of the Mozilla/CCADB bundle) or DER certificates back to back. The root
 * list NeolyxOS ships is config/root-store (owner decision D5); this code
 * only parses the bytes the caller gives it.
 *
 * Freestanding like the rest of nxtls: no allocation, no I/O. PEM is
 * decoded in place, so the buffer is modified and must stay alive (and
 * unchanged) as long as the parsed certificates are used.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXTLS_ROOTS_H
#define NXTLS_ROOTS_H

#include <stddef.h>
#include <stdint.h>
#include "nxtls/x509_verify.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    size_t loaded;          /* certificates parsed into the array */
    size_t skipped;         /* blocks that did not parse (unsupported key, SHA-1, ...) */
    size_t dropped;         /* good certificates that did not fit in cap */
    int first_error;        /* nxt_x509_err_t of the first skipped block, or 0 */
} nxt_roots_report;

/*
 * Parse every certificate in buf[0..len) into certs[0..cap). A block that
 * does not parse is skipped and counted, never fatal: a bundle carries
 * roots with algorithms nxtls refuses, and those simply cannot anchor a
 * path. Returns the number loaded (>= 0) or NXT_X509_ERR_ARG /
 * NXT_X509_ERR_ENCODING (malformed PEM armour or base64). report may be
 * NULL. Afterwards: nxt_trust_store ts = { certs, n };
 */
int nxt_roots_load(uint8_t *buf, size_t len, nxt_x509_cert *certs, size_t cap,
                   nxt_roots_report *report);

#ifdef __cplusplus
}
#endif

#endif /* NXTLS_ROOTS_H */
