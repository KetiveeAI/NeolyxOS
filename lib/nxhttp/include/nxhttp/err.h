/*
 * nxhttp - result codes.
 *
 * Every failure has its own code so the caller's log line can say exactly
 * why a request failed; nxh_err_str() gives the text.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXHTTP_ERR_H
#define NXHTTP_ERR_H

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NXH_OK                     =   0,
    NXH_ERR_ARG                =  -1,  /* NULL pointer, bad option, forbidden or invalid request header */
    NXH_ERR_URL                =  -2,  /* malformed URL */
    NXH_ERR_URL_SCHEME         =  -3,  /* scheme is not http or https */
    NXH_ERR_URL_IDN            =  -4,  /* non-ASCII host name (punycode is not supported) */
    NXH_ERR_URL_USERINFO       =  -5,  /* user:password@ in the URL */
    NXH_ERR_URL_IPV6           =  -6,  /* IPv6 literal; the stack is IPv4 only */
    NXH_ERR_RESOLVE            =  -7,  /* the host name did not resolve */
    NXH_ERR_CONNECT            =  -8,  /* every address refused or was unreachable */
    NXH_ERR_TIMEOUT            =  -9,  /* connect, I/O or total time limit reached */
    NXH_ERR_IO                 = -10,  /* send or receive failed (reset, closed) */
    NXH_ERR_TLS                = -11,  /* TLS handshake or record failure; see nxh_response.tls_rc */
    NXH_ERR_NO_ROOTS           = -12,  /* https URL but no trust store was given */
    NXH_ERR_TRUNCATED          = -13,  /* the connection ended before the response was complete */
    NXH_ERR_MALFORMED          = -14,  /* bad status line or header syntax */
    NXH_ERR_HEADER_TOO_LARGE   = -15,  /* status line and headers over the byte limit */
    NXH_ERR_TOO_MANY_HEADERS   = -16,  /* more header fields than the limit */
    NXH_ERR_BODY_TOO_LARGE     = -17,  /* body over the limit or the caller's buffer */
    NXH_ERR_BAD_CHUNK          = -18,  /* malformed chunked transfer coding */
    NXH_ERR_BAD_LENGTH         = -19,  /* bad or conflicting Content-Length / Transfer-Encoding */
    NXH_ERR_UNSUPPORTED        = -20,  /* transfer coding, version or 101 the client does not do */
    NXH_ERR_TOO_MANY_REDIRECTS = -21,  /* redirect limit reached (also catches loops) */
    NXH_ERR_REDIRECT_DOWNGRADE = -22,  /* redirect from https to http refused */
    NXH_ERR_BAD_REDIRECT       = -23,  /* redirect without a usable Location */
    NXH_ERR_SINK               = -24,  /* the caller's body callback asked to stop */
    NXH_ERR_REQUEST_TOO_LARGE  = -25,  /* request line and headers do not fit the request buffer */
    NXH_ERR_UNAVAILABLE        = -26,  /* the socket, DNS or random calls are not available (-ENOSYS) */
    NXH_ERR_RANDOM             = -27   /* the random source failed */
} nxh_err_t;

/* Text for a result code, never NULL. */
const char *nxh_err_str(int err);

#ifdef __cplusplus
}
#endif

#endif /* NXHTTP_ERR_H */
