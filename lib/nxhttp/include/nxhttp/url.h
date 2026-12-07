/*
 * nxhttp - URL parsing for the HTTP client.
 *
 * Only absolute http:// and https:// URLs, and relative references
 * resolved against one of them (RFC 3986 section 5, used for redirects).
 * The parser is strict on purpose: a URL that two programs could read
 * differently is refused, not guessed at.
 *
 * Refused (each with its own code):
 *  - any scheme but http and https              NXH_ERR_URL_SCHEME
 *  - a host with a byte >= 0x80 (an IDN)         NXH_ERR_URL_IDN
 *    Punycode (RFC 3492) is left out: Unicode host names are refused,
 *    already encoded A-labels such as "xn--bcher-kva.example" work.
 *  - user:password@ in the authority             NXH_ERR_URL_USERINFO
 *  - an IPv6 literal "[...]" (the stack is IPv4) NXH_ERR_URL_IPV6
 *  - anything else malformed                     NXH_ERR_URL
 *    e.g. a missing host, a port outside 1..65535, a label that is empty,
 *    longer than 63 bytes or starts/ends with '-', a host over 253 bytes,
 *    '%' or '_' in the host, a numeric host that is not exactly four
 *    decimal octets ("010.0.0.1", "0x7f.1" and "2130706433" are refused
 *    instead of being read as octal, hex or a 32-bit number), a space,
 *    control byte, backslash or non-ASCII byte in the path or query, a '%'
 *    not followed by two hex digits, or a URL longer than NXH_URL_MAX.
 *
 * Normalised: the scheme and host are lower-cased, one trailing dot of the
 * host is removed, the fragment ("#...") is dropped, an empty path becomes
 * "/", and "." / ".." path segments are removed (RFC 3986 5.2.4).
 *
 * Freestanding C11: no C library, no allocation.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXHTTP_URL_H
#define NXHTTP_URL_H

#include <stddef.h>
#include <stdint.h>

#include "nxhttp/err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NXH_URL_MAX       2048u   /* longest URL, and longest path + query */
#define NXH_HOST_MAX      253u    /* longest host name (RFC 1035) */

typedef struct {
    uint8_t  https;               /* 1 for https, 0 for http */
    uint8_t  host_is_ip;          /* 1 when host is an IPv4 literal (ip holds it) */
    uint8_t  ip[4];
    uint16_t port;                /* explicit port, or 80 / 443 */
    char     host[NXH_HOST_MAX + 1];      /* lower case, no trailing dot */
    char     target[NXH_URL_MAX + 1];     /* path and query, starts with '/' */
} nxh_url;

/* Parse an absolute http or https URL of len bytes (no NUL needed).
 * Returns NXH_OK or a negative NXH_ERR_URL* code; out is undefined on
 * failure. */
int nxh_url_parse(const char *s, size_t len, nxh_url *out);

/* Resolve the reference ref (len bytes; absolute, "//host...", "/path",
 * "?query", "path" or empty) against base, as a redirect's Location is.
 * out must not be base. Returns NXH_OK or a negative NXH_ERR_URL* code. */
int nxh_url_resolve(const nxh_url *base, const char *ref, size_t len, nxh_url *out);

/* Write "scheme://host[:port]target" with a NUL into buf. Returns the
 * length without the NUL, or 0 when cap is too small (buf is then ""). */
size_t nxh_url_format(const nxh_url *u, char *buf, size_t cap);

/* 1 when a and b have the same scheme, host and port (one origin). */
int nxh_url_same_origin(const nxh_url *a, const nxh_url *b);

#ifdef __cplusplus
}
#endif

#endif /* NXHTTP_URL_H */
