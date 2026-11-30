// nxtls / nxcrypto from C++: every public header compiles as C++20 and the
// C symbols link without name mangling. Apps such as the Zepra browser are
// C++ and link libnxtls.a and libnxcrypto.a directly.
//
// Build: make -C lib/nxtls test (host).
//
// Copyright (c) 2025 KetiveeAI
// SPDX-License-Identifier: MIT

#include <cstdio>
#include <cstring>

#include "nxcrypto.h"
#include "nxtls/roots.h"
#include "nxtls/tls.h"
#include "nxtls/x509.h"
#include "nxtls/x509_verify.h"
#include "../../kernel/include/core/nx_sock.h"

int main() {
    int fail = 0;

    // SHA-256("abc"), FIPS 180-2
    static const unsigned char want[32] = {
        0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
        0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad };
    uint8_t got[32];
    if (nxc_sha256("abc", 3, got) != NXC_OK || std::memcmp(got, want, 32) != 0) {
        std::printf("  FAIL: nxc_sha256 from C++\n");
        fail++;
    }
    if (std::strlen(nxt_tls_err_str(NXT_TLS_ERR_CERTIFICATE)) == 0 ||
        std::strlen(nxt_x509_err_str(NXT_X509_ERR_HOST_MISMATCH)) == 0) {
        std::printf("  FAIL: nxtls error strings from C++\n");
        fail++;
    }
    uint8_t empty[1] = {0};
    nxt_x509_cert certs[1];
    if (nxt_roots_load(empty, 0, certs, 1, nullptr) != 0) {
        std::printf("  FAIL: nxt_roots_load from C++\n");
        fail++;
    }
    static_assert(sizeof(nx_sockaddr_in_t) == 16, "socket address layout");

    std::printf("[crypto_cxx_link_test] %s\n", fail ? "FAIL" : "PASS");
    return fail ? 1 : 0;
}
