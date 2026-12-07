/*
 * nxhttp - internal declarations shared by the sources and the host test.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXHTTP_INTERNAL_H
#define NXHTTP_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#ifdef NXH_TESTING
/* Host test hook: when set, an https URL runs over the plain transport
 * with no TLS, so redirect rules that need an https hop can be tested
 * with canned responses. Compiled only with -DNXH_TESTING; "make test"
 * fails if it ever ends up in libnxhttp.a. */
extern int nxh__test_fake_tls;
#endif

#endif /* NXHTTP_INTERNAL_H */
