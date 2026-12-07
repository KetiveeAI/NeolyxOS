/*
 * Host unit test for ACPI table parsing used by power-off and reset
 * (kernel/src/core/acpi_tables.c).
 *
 * Builds RSDP, XSDT/RSDT, FADT and DSDT images in a fake "physical memory"
 * blob and checks what acpi_power_parse() and acpi_find_s5() accept and
 * reject: checksums, lengths, ranges, ACPI 1.0 vs 2.0+, extended PM1
 * blocks, the reset register rules and \_S5_ AML encodings.
 *
 * Build and run on the development machine:
 *   gcc -std=c11 -Wall -Wextra -Ikernel/include -o /tmp/acpi_power_test \
 *       tests/host/acpi_power_test.c kernel/src/core/acpi_tables.c
 *   /tmp/acpi_power_test
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "core/acpi_power.h"

static int g_fail, g_pass;

#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while (0)

/* ============ Fake physical memory ============ */

#define MEM_BASE  0x10000u
#define MEM_SIZE  0x20000u
static uint8_t g_mem[MEM_SIZE];

static const uint8_t *fake_map(uint64_t phys, uint32_t len, void *ctx) {
    (void)ctx;
    if (phys < MEM_BASE || len == 0) return NULL;
    uint64_t off = phys - MEM_BASE;
    if (off > MEM_SIZE || len > MEM_SIZE - off) return NULL;
    return g_mem + off;
}

static uint8_t *at(uint32_t phys) { return g_mem + (phys - MEM_BASE); }

static void w32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void w64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }

static void fix_sum(uint8_t *p, uint32_t len, uint32_t sum_off) {
    p[sum_off] = 0;
    uint8_t s = 0;
    for (uint32_t i = 0; i < len; i++) s = (uint8_t)(s + p[i]);
    p[sum_off] = (uint8_t)(0 - s);
}

/* Addresses inside the blob */
#define RSDP_AT  0x10000u
#define XSDT_AT  0x10100u
#define RSDT_AT  0x10200u
#define SSDT_AT  0x10300u     /* an unrelated table listed before the FADT */
#define FADT_AT  0x10400u
#define DSDT_AT  0x10600u

static void header(uint32_t phys, const char *sig, uint32_t len, uint8_t rev) {
    uint8_t *h = at(phys);
    memcpy(h, sig, 4);
    w32(h + 4, len);
    h[8] = rev;
    memcpy(h + 10, "NEOLYX", 6);
}

static void seal(uint32_t phys) {
    uint8_t *h = at(phys);
    uint32_t len = (uint32_t)h[4] | ((uint32_t)h[5] << 8) | ((uint32_t)h[6] << 16) | ((uint32_t)h[7] << 24);
    fix_sum(h, len, 9);
}

/* DSDT with the AML bytes given after the header */
static void make_dsdt(const uint8_t *aml, uint32_t n) {
    header(DSDT_AT, "DSDT", 36 + n, 2);
    memcpy(at(DSDT_AT) + 36, aml, n);
    seal(DSDT_AT);
}

/* QEMU-like: Name (_S5, Package (0x04) { 0x05, 0x05, Zero, Zero }) */
static const uint8_t AML_S5_BYTES[] = {
    0x10, 0x05, '_', 'S', 'B', '_',            /* some unrelated scope first */
    0x08, '_', 'S', '5', '_', 0x12, 0x08, 0x04, 0x0A, 0x05, 0x0A, 0x05, 0x00, 0x00,
};

static void make_fadt(uint8_t rev, uint32_t len, uint32_t pm1a, uint32_t flags, int with_reset) {
    memset(at(FADT_AT), 0, 0x200);
    header(FADT_AT, "FACP", len, rev);
    uint8_t *f = at(FADT_AT);
    w32(f + 40, DSDT_AT);
    w32(f + 48, 0xB2);          /* SMI_CMD */
    f[52] = 0xF1;               /* ACPI_ENABLE */
    w32(f + 64, pm1a);
    if (len >= 116) w32(f + 112, flags);
    if (with_reset && len >= 129) {
        f[116] = ACPI_GAS_SYSTEM_IO;
        f[117] = 8;
        w64(f + 120, 0xCF9);
        f[128] = 0x06;
    }
    if (len >= 148) w64(f + 140, DSDT_AT);
    seal(FADT_AT);
}

static void make_xsdt(int with_ssdt) {
    uint32_t n = with_ssdt ? 2 : 1;
    header(XSDT_AT, "XSDT", 36 + 8 * n, 1);
    uint8_t *x = at(XSDT_AT);
    if (with_ssdt) { w64(x + 36, SSDT_AT); w64(x + 44, FADT_AT); }
    else           { w64(x + 36, FADT_AT); }
    seal(XSDT_AT);
    header(SSDT_AT, "SSDT", 36, 1);
    seal(SSDT_AT);
}

static void make_rsdt(void) {
    header(RSDT_AT, "RSDT", 36 + 4, 1);
    w32(at(RSDT_AT) + 36, FADT_AT);
    seal(RSDT_AT);
}

static void make_rsdp(uint8_t rev) {
    uint8_t *r = at(RSDP_AT);
    memset(r, 0, 36);
    memcpy(r, "RSD PTR ", 8);
    memcpy(r + 9, "NEOLYX", 6);
    r[15] = rev;
    w32(r + 16, RSDT_AT);
    if (rev >= 2) {
        w32(r + 20, 36);
        w64(r + 24, XSDT_AT);
    }
    fix_sum(r, 20, 8);
    if (rev >= 2) fix_sum(r, 36, 32);
}

/* A full, valid ACPI 2.0+ machine (QEMU-like) */
static void make_machine(void) {
    memset(g_mem, 0, sizeof g_mem);
    make_dsdt(AML_S5_BYTES, sizeof AML_S5_BYTES);
    make_fadt(6, 276, 0x604, ACPI_FADT_RESET_REG_SUP, 1);
    make_xsdt(1);
    make_rsdt();
    make_rsdp(2);
}

/* ============ Tests ============ */

static void test_good_v2(void) {
    make_machine();
    acpi_power_info_t info;
    acpi_parse_result_t r = acpi_power_parse(RSDP_AT, fake_map, NULL, &info);
    CHECK(r == ACPI_PARSE_OK, "valid 2.0 tables parse");
    CHECK(info.has_fadt && info.fadt_revision == 6, "FADT revision read");
    CHECK(info.has_pm1 && info.pm1a_cnt == 0x604 && info.pm1b_cnt == 0, "PM1a control port");
    CHECK(info.smi_cmd == 0xB2 && info.acpi_enable == 0xF1, "SMI_CMD and ACPI_ENABLE");
    CHECK(info.has_s5 && info.slp_typa == 5 && info.slp_typb == 5, "\\_S5_ decoded");
    CHECK(info.has_reset && info.reset_space == ACPI_GAS_SYSTEM_IO &&
          info.reset_addr == 0xCF9 && info.reset_value == 0x06, "reset register");
}

static void test_v1(void) {
    make_machine();
    make_fadt(1, 116, 0x404, 0, 0);
    make_rsdp(0);
    acpi_power_info_t info;
    CHECK(acpi_power_parse(RSDP_AT, fake_map, NULL, &info) == ACPI_PARSE_OK, "ACPI 1.0 via RSDT");
    CHECK(info.pm1a_cnt == 0x404, "1.0 PM1a");
    CHECK(info.has_s5, "1.0 DSDT \\_S5_ via 32-bit pointer");
    CHECK(!info.has_reset, "1.0 FADT has no reset register");
}

static void test_reset_rules(void) {
    acpi_power_info_t info;
    make_machine();
    make_fadt(6, 276, 0x604, 0, 1);              /* RESET_REG_SUP clear */
    acpi_power_parse(RSDP_AT, fake_map, NULL, &info);
    CHECK(!info.has_reset, "reset register ignored without RESET_REG_SUP");

    make_fadt(1, 276, 0x604, ACPI_FADT_RESET_REG_SUP, 1);   /* revision 1 */
    acpi_power_parse(RSDP_AT, fake_map, NULL, &info);
    CHECK(!info.has_reset, "reset register ignored before FADT revision 2");

    make_fadt(6, 276, 0x604, ACPI_FADT_RESET_REG_SUP, 1);
    at(FADT_AT)[116] = 3;                         /* PCI config space: not supported */
    seal(FADT_AT);
    acpi_power_parse(RSDP_AT, fake_map, NULL, &info);
    CHECK(!info.has_reset, "reset register in an unsupported address space ignored");
}

static void test_x_pm1(void) {
    make_machine();
    make_fadt(6, 276, 0, 0, 0);                   /* 32-bit PM1a field zero */
    uint8_t *f = at(FADT_AT);
    f[172] = ACPI_GAS_SYSTEM_IO; f[173] = 16; w64(f + 176, 0x1804);
    f[184] = ACPI_GAS_SYSTEM_IO; f[185] = 16; w64(f + 188, 0x1904);
    seal(FADT_AT);
    acpi_power_info_t info;
    acpi_power_parse(RSDP_AT, fake_map, NULL, &info);
    CHECK(info.has_pm1 && info.pm1a_cnt == 0x1804 && info.pm1b_cnt == 0x1904, "X_PM1a/b used when PM1a is 0");

    make_fadt(6, 276, 0, 0, 0);
    f[172] = ACPI_GAS_SYSTEM_MEMORY; w64(f + 176, 0xFED00000ull);
    seal(FADT_AT);
    acpi_power_parse(RSDP_AT, fake_map, NULL, &info);
    CHECK(!info.has_pm1, "memory-mapped PM1 block not used as a port");
}

static void test_bad_rsdp(void) {
    acpi_power_info_t info;
    make_machine();
    CHECK(acpi_power_parse(0, fake_map, NULL, &info) == ACPI_PARSE_NO_RSDP, "RSDP address 0");
    CHECK(acpi_power_parse(0x900000, fake_map, NULL, &info) == ACPI_PARSE_NO_RSDP, "RSDP outside memory");
    CHECK(acpi_power_parse(RSDP_AT, NULL, NULL, &info) == ACPI_PARSE_NO_RSDP, "no accessor");

    at(RSDP_AT)[8] ^= 1;
    CHECK(acpi_power_parse(RSDP_AT, fake_map, NULL, &info) == ACPI_PARSE_BAD_RSDP, "RSDP checksum");
    CHECK(!info.has_fadt && !info.has_s5 && !info.has_pm1, "output cleared on failure");

    make_machine();
    at(RSDP_AT)[0] = 'X';
    fix_sum(at(RSDP_AT), 20, 8);
    CHECK(acpi_power_parse(RSDP_AT, fake_map, NULL, &info) == ACPI_PARSE_BAD_RSDP, "RSDP signature");

    make_machine();
    at(RSDP_AT)[30] ^= 0x55;                      /* breaks only the extended checksum */
    CHECK(acpi_power_parse(RSDP_AT, fake_map, NULL, &info) == ACPI_PARSE_BAD_RSDP, "RSDP extended checksum");

    make_machine();
    w32(at(RSDP_AT) + 20, 0x10000000);            /* absurd RSDP length */
    fix_sum(at(RSDP_AT), 20, 8);
    fix_sum(at(RSDP_AT), 36, 32);
    CHECK(acpi_power_parse(RSDP_AT, fake_map, NULL, &info) == ACPI_PARSE_BAD_RSDP, "RSDP length");
}

static void test_bad_tables(void) {
    acpi_power_info_t info;

    make_machine();
    at(XSDT_AT)[20] ^= 1;                         /* corrupt, checksum not fixed */
    CHECK(acpi_power_parse(RSDP_AT, fake_map, NULL, &info) == ACPI_PARSE_BAD_ROOT, "XSDT checksum");

    make_machine();
    w32(at(XSDT_AT) + 4, 0x7FFFFFFF);             /* length far beyond memory */
    CHECK(acpi_power_parse(RSDP_AT, fake_map, NULL, &info) == ACPI_PARSE_BAD_ROOT, "XSDT length");

    make_machine();
    w32(at(XSDT_AT) + 4, 20);                     /* shorter than a header */
    CHECK(acpi_power_parse(RSDP_AT, fake_map, NULL, &info) == ACPI_PARSE_BAD_ROOT, "XSDT shorter than header");

    make_machine();
    at(FADT_AT)[64] ^= 1;
    CHECK(acpi_power_parse(RSDP_AT, fake_map, NULL, &info) == ACPI_PARSE_NO_FADT, "FADT checksum");

    make_machine();
    w64(at(XSDT_AT) + 44, 0x7000000000ull);       /* FADT pointer outside memory */
    seal(XSDT_AT);
    CHECK(acpi_power_parse(RSDP_AT, fake_map, NULL, &info) == ACPI_PARSE_NO_FADT, "FADT pointer out of range");

    make_machine();
    at(DSDT_AT)[40] ^= 1;
    CHECK(acpi_power_parse(RSDP_AT, fake_map, NULL, &info) == ACPI_PARSE_OK && !info.has_s5 && info.has_pm1,
          "bad DSDT: FADT still used, no S5");

    make_machine();
    memcpy(at(DSDT_AT), "SSDT", 4);
    seal(DSDT_AT);
    acpi_power_parse(RSDP_AT, fake_map, NULL, &info);
    CHECK(!info.has_s5, "DSDT pointer to a table with another signature");

    make_machine();                               /* RSDP 2.0 with XSDT 0 falls back to RSDT */
    w64(at(RSDP_AT) + 24, 0);
    fix_sum(at(RSDP_AT), 20, 8);
    fix_sum(at(RSDP_AT), 36, 32);
    CHECK(acpi_power_parse(RSDP_AT, fake_map, NULL, &info) == ACPI_PARSE_OK && info.has_s5,
          "2.0 RSDP without XSDT uses RSDT");
}

static int s5(const uint8_t *aml, uint32_t n, uint8_t *a, uint8_t *b) {
    static uint8_t t[512];
    memset(t, 0, sizeof t);
    memcpy(t + 36, aml, n);
    return acpi_find_s5(t, 36 + n, a, b);
}

static void test_s5_aml(void) {
    uint8_t a = 9, b = 9;

    const uint8_t zero_one[] = { 0x08, '_', 'S', '5', '_', 0x12, 0x04, 0x02, 0x00, 0x01 };
    CHECK(s5(zero_one, sizeof zero_one, &a, &b) == 0 && a == 0 && b == 1, "ZeroOp/OneOp elements");

    const uint8_t rooted[] = { 0x08, '\\', '_', 'S', '5', '_', 0x12, 0x06, 0x02, 0x0A, 0x07, 0x0A, 0x00 };
    CHECK(s5(rooted, sizeof rooted, &a, &b) == 0 && a == 7 && b == 0, "\\_S5_ with root prefix");

    const uint8_t word[] = { 0x08, '_', 'S', '5', '_', 0x12, 0x07, 0x02, 0x0B, 0x03, 0x00, 0x0A, 0x03 };
    CHECK(s5(word, sizeof word, &a, &b) == 0 && a == 3 && b == 3, "WordPrefix element");

    /* Two-byte PkgLength: lead 0x40 | low nibble, next byte << 4 -> 0x07 */
    const uint8_t long_pkg[] = { 0x08, '_', 'S', '5', '_', 0x12, 0x47, 0x00, 0x02, 0x0A, 0x02, 0x0A, 0x02, 0x00 };
    CHECK(s5(long_pkg, sizeof long_pkg, &a, &b) == 0 && a == 2 && b == 2, "two-byte PkgLength");

    const uint8_t one_elem[] = { 0x08, '_', 'S', '5', '_', 0x12, 0x04, 0x01, 0x0A, 0x05 };
    CHECK(s5(one_elem, sizeof one_elem, &a, &b) == 0 && a == 5 && b == 0, "one element: SLP_TYPb 0");

    /* A reference to _S5_ that is not its definition, then the real one */
    const uint8_t ref_first[] = { 0x70, '_', 'S', '5', '_', 0x60,
                                  0x08, '_', 'S', '5', '_', 0x12, 0x04, 0x02, 0x01, 0x01 };
    CHECK(s5(ref_first, sizeof ref_first, &a, &b) == 0 && a == 1 && b == 1, "non-NameOp reference skipped");

    const uint8_t too_big[] = { 0x08, '_', 'S', '5', '_', 0x12, 0x06, 0x02, 0x0A, 0x08, 0x0A, 0x00 };
    CHECK(s5(too_big, sizeof too_big, &a, &b) != 0, "SLP_TYP above 7 rejected");

    const uint8_t method[] = { 0x08, '_', 'S', '5', '_', 0x12, 0x05, 0x02, 0x72, 0x00, 0x00 };
    CHECK(s5(method, sizeof method, &a, &b) != 0, "non-constant element rejected");

    const uint8_t truncated[] = { 0x08, '_', 'S', '5', '_', 0x12, 0x06, 0x02, 0x0A };
    CHECK(s5(truncated, sizeof truncated, &a, &b) != 0, "package past the table end rejected");

    const uint8_t pkg_short[] = { 0x08, '_', 'S', '5', '_', 0x12, 0x03, 0x02, 0x0A, 0x05, 0x0A, 0x05 };
    CHECK(s5(pkg_short, sizeof pkg_short, &a, &b) != 0, "elements past PkgLength rejected");

    const uint8_t not_pkg[] = { 0x08, '_', 'S', '5', '_', 0x0A, 0x05 };
    CHECK(s5(not_pkg, sizeof not_pkg, &a, &b) != 0, "_S5_ that is not a package");

    const uint8_t none[] = { 0x08, '_', 'S', '4', '_', 0x12, 0x04, 0x02, 0x00, 0x00 };
    CHECK(s5(none, sizeof none, &a, &b) != 0, "no _S5_ at all");

    const uint8_t at_end[] = { 0x08, '_', 'S', '5', '_' };
    CHECK(s5(at_end, sizeof at_end, &a, &b) != 0, "_S5_ at the very end");

    CHECK(acpi_find_s5(NULL, 100, &a, &b) != 0, "NULL table");
    uint8_t hdr_only[36] = { 0 };
    CHECK(acpi_find_s5(hdr_only, sizeof hdr_only, &a, &b) != 0, "header-only table");
}

static void test_checksum(void) {
    uint8_t p[4] = { 1, 2, 3, (uint8_t)(0 - 6) };
    CHECK(acpi_checksum_ok(p, 4), "checksum sums to 0");
    p[0] = 2;
    CHECK(!acpi_checksum_ok(p, 4), "checksum mismatch");
    CHECK(!acpi_checksum_ok(p, 0), "zero length is not valid");
    CHECK(!acpi_checksum_ok(NULL, 4), "NULL is not valid");
}

int main(void) {
    test_checksum();
    test_good_v2();
    test_v1();
    test_reset_rules();
    test_x_pm1();
    test_bad_rsdp();
    test_bad_tables();
    test_s5_aml();

    printf("[acpi_power_test] %d passed, %d failed\n", g_pass, g_fail);
    printf("RESULT: %s\n", g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
