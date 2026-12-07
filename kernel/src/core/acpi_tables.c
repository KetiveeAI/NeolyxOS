/*
 * NeolyxOS ACPI table parsing for power-off and reset
 *
 * Pure code: no port I/O, no kernel globals, no allocation. Firmware memory
 * is read only through the caller's accessor, which bounds every range.
 * Built into the kernel and into tests/host/acpi_power_test.c.
 *
 * Spec: docs/kernel/proposals/shutdown-flush.md, section 2.
 * Table layouts: ACPI 6.5, sections 5.2.5 (RSDP), 5.2.6 (headers),
 * 5.2.7/5.2.8 (RSDT/XSDT), 5.2.9 (FADT), 7.4.2 (\_S5), 20.2 (AML).
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "core/acpi_power.h"

#define SDT_HEADER_LEN      36u

/* FADT field offsets */
#define FADT_DSDT           40u
#define FADT_SMI_CMD        48u
#define FADT_ACPI_ENABLE    52u
#define FADT_PM1A_CNT       64u
#define FADT_PM1B_CNT       68u
#define FADT_FLAGS          112u
#define FADT_RESET_REG      116u     /* GAS, 12 bytes */
#define FADT_RESET_VALUE    128u
#define FADT_X_DSDT         140u
#define FADT_X_PM1A_CNT     172u     /* GAS */
#define FADT_X_PM1B_CNT     184u     /* GAS */

/* AML opcodes used by \_S5_ */
#define AML_NAME_OP         0x08u
#define AML_PACKAGE_OP      0x12u
#define AML_ZERO_OP         0x00u
#define AML_ONE_OP          0x01u
#define AML_BYTE_PREFIX     0x0Au
#define AML_WORD_PREFIX     0x0Bu
#define AML_DWORD_PREFIX    0x0Cu
#define AML_ROOT_CHAR       0x5Cu    /* '\' */

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }

static int sig_is(const uint8_t *p, const char *sig, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) if (p[i] != (uint8_t)sig[i]) return 0;
    return 1;
}

int acpi_checksum_ok(const uint8_t *p, uint32_t len) {
    if (!p || len == 0) return 0;
    uint8_t sum = 0;
    for (uint32_t i = 0; i < len; i++) sum = (uint8_t)(sum + p[i]);
    return sum == 0;
}

/*
 * Map and validate one System Description Table: header readable, length
 * within [36, ACPI_TABLE_MAX_LEN], whole table readable, checksum ok, and
 * (when sig is not NULL) the signature matches. Returns the table or NULL;
 * *len_out gets its length.
 */
static const uint8_t *map_table(uint64_t phys, const char *sig, acpi_map_fn map, void *ctx,
                                uint32_t *len_out) {
    if (phys == 0) return 0;
    const uint8_t *h = map(phys, SDT_HEADER_LEN, ctx);
    if (!h) return 0;
    if (sig && !sig_is(h, sig, 4)) return 0;
    uint32_t len = rd32(h + 4);
    if (len < SDT_HEADER_LEN || len > ACPI_TABLE_MAX_LEN) return 0;
    const uint8_t *t = map(phys, len, ctx);
    if (!t) return 0;
    if (!acpi_checksum_ok(t, len)) return 0;
    *len_out = len;
    return t;
}

/* Read a 16-bit I/O port from a GAS (12 bytes): 0 when not System I/O or
 * the port does not fit 16 bits. */
static uint16_t gas_io_port(const uint8_t *gas) {
    if (gas[0] != ACPI_GAS_SYSTEM_IO) return 0;
    uint64_t addr = rd64(gas + 4);
    if (addr == 0 || addr > 0xFFFFu) return 0;
    return (uint16_t)addr;
}

/* One \_S5_ package element: a small integer 0-7. Advances *i. */
static int s5_element(const uint8_t *p, uint32_t end, uint32_t *i, uint8_t *val) {
    if (*i >= end) return -1;
    uint8_t op = p[*i];
    uint32_t v;
    switch (op) {
    case AML_ZERO_OP: v = 0; *i += 1; break;
    case AML_ONE_OP:  v = 1; *i += 1; break;
    case AML_BYTE_PREFIX:
        if (*i + 2 > end) return -1;
        v = p[*i + 1]; *i += 2; break;
    case AML_WORD_PREFIX:
        if (*i + 3 > end) return -1;
        v = rd16(p + *i + 1); *i += 3; break;
    case AML_DWORD_PREFIX:
        if (*i + 5 > end) return -1;
        v = rd32(p + *i + 1); *i += 5; break;
    default:
        return -1;                       /* not a constant we can read without AML */
    }
    if (v > 7) return -1;                /* SLP_TYP is a 3-bit field */
    *val = (uint8_t)v;
    return 0;
}

int acpi_find_s5(const uint8_t *dsdt, uint32_t len, uint8_t *typa, uint8_t *typb) {
    if (!dsdt || !typa || !typb || len <= SDT_HEADER_LEN) return -1;

    for (uint32_t i = SDT_HEADER_LEN; i + 4 <= len; i++) {
        if (!sig_is(dsdt + i, "_S5_", 4)) continue;

        /* Must be "NameOp _S5_" or "NameOp \_S5_" */
        int named = 0;
        if (i >= 1 && dsdt[i - 1] == AML_NAME_OP) named = 1;
        if (i >= 2 && dsdt[i - 1] == AML_ROOT_CHAR && dsdt[i - 2] == AML_NAME_OP) named = 1;
        if (!named) continue;

        uint32_t j = i + 4;
        if (j >= len || dsdt[j] != AML_PACKAGE_OP) continue;
        j++;
        if (j >= len) return -1;

        /* PkgLength: bits 7-6 of the lead byte = number of extra bytes */
        uint32_t extra = (uint32_t)(dsdt[j] >> 6);
        uint32_t pkg_len;
        if (extra == 0) {
            pkg_len = dsdt[j] & 0x3Fu;
        } else {
            if (j + extra >= len) return -1;
            pkg_len = dsdt[j] & 0x0Fu;
            for (uint32_t k = 0; k < extra; k++) pkg_len |= (uint32_t)dsdt[j + 1 + k] << (4 + 8 * k);
        }
        uint32_t pkg_end = j + pkg_len;     /* PkgLength counts itself */
        if (pkg_len < 1 + extra + 1 || pkg_end > len) return -1;
        j += 1 + extra;

        uint8_t count = dsdt[j++];          /* NumElements */
        if (count < 1) return -1;

        uint8_t a, b;
        if (s5_element(dsdt, pkg_end, &j, &a) != 0) return -1;
        if (count >= 2) {
            if (s5_element(dsdt, pkg_end, &j, &b) != 0) return -1;
        } else {
            b = 0;                          /* one element: PM1b unused */
        }
        *typa = a;
        *typb = b;
        return 0;
    }
    return -1;
}

/* Pull what we need out of a validated FADT. */
static void read_fadt(const uint8_t *f, uint32_t len, acpi_map_fn map, void *ctx,
                      acpi_power_info_t *out) {
    out->has_fadt = 1;
    out->fadt_revision = f[8];

    if (len >= FADT_ACPI_ENABLE + 1) {
        out->smi_cmd = rd32(f + FADT_SMI_CMD);
        out->acpi_enable = f[FADT_ACPI_ENABLE];
    }

    /* PM1 control blocks: 32-bit fields, or the extended GAS when the old
     * field is zero (ACPI 2.0+). */
    uint32_t a = 0, b = 0;
    if (len >= FADT_PM1B_CNT + 4) {
        a = rd32(f + FADT_PM1A_CNT);
        b = rd32(f + FADT_PM1B_CNT);
    }
    if (a == 0 && len >= FADT_X_PM1A_CNT + 12) a = gas_io_port(f + FADT_X_PM1A_CNT);
    if (b == 0 && len >= FADT_X_PM1B_CNT + 12) b = gas_io_port(f + FADT_X_PM1B_CNT);
    if (a != 0 && a <= 0xFFFFu) {
        out->has_pm1 = 1;
        out->pm1a_cnt = (uint16_t)a;
        out->pm1b_cnt = (b <= 0xFFFFu) ? (uint16_t)b : 0;
    }

    if (len >= FADT_FLAGS + 4) out->fadt_flags = rd32(f + FADT_FLAGS);

    /* Reset register: FADT revision 2+, RESET_REG_SUP set, address set,
     * and a space we can drive (I/O, or memory below the identity map). */
    if (len >= FADT_RESET_VALUE + 1 && out->fadt_revision >= 2 &&
        (out->fadt_flags & ACPI_FADT_RESET_REG_SUP)) {
        const uint8_t *g = f + FADT_RESET_REG;
        uint64_t addr = rd64(g + 4);
        if (addr != 0 && (g[0] == ACPI_GAS_SYSTEM_IO || g[0] == ACPI_GAS_SYSTEM_MEMORY) &&
            !(g[0] == ACPI_GAS_SYSTEM_IO && addr > 0xFFFFu)) {
            out->has_reset = 1;
            out->reset_space = g[0];
            out->reset_addr = addr;
            out->reset_value = f[FADT_RESET_VALUE];
        }
    }

    /* DSDT: X_DSDT when present, else the 32-bit field */
    uint64_t dsdt_phys = 0;
    if (len >= FADT_X_DSDT + 8) dsdt_phys = rd64(f + FADT_X_DSDT);
    if (dsdt_phys == 0 && len >= FADT_DSDT + 4) dsdt_phys = rd32(f + FADT_DSDT);
    uint32_t dlen = 0;
    const uint8_t *dsdt = map_table(dsdt_phys, "DSDT", map, ctx, &dlen);
    if (dsdt && acpi_find_s5(dsdt, dlen, &out->slp_typa, &out->slp_typb) == 0) out->has_s5 = 1;
}

acpi_parse_result_t acpi_power_parse(uint64_t rsdp_phys, acpi_map_fn map, void *ctx,
                                     acpi_power_info_t *out) {
    if (!out) return ACPI_PARSE_NO_RSDP;
    uint8_t *o = (uint8_t *)out;
    for (uint32_t i = 0; i < sizeof(*out); i++) o[i] = 0;
    if (!map || rsdp_phys == 0) return ACPI_PARSE_NO_RSDP;

    const uint8_t *r = map(rsdp_phys, 20, ctx);
    if (!r) return ACPI_PARSE_NO_RSDP;
    if (!sig_is(r, "RSD PTR ", 8) || !acpi_checksum_ok(r, 20)) return ACPI_PARSE_BAD_RSDP;

    uint8_t rev = r[15];
    uint64_t root = 0;
    uint32_t entry_size = 4;
    const char *root_sig = "RSDT";
    if (rev >= 2) {
        const uint8_t *r2 = map(rsdp_phys, 36, ctx);
        if (!r2) return ACPI_PARSE_BAD_RSDP;
        uint32_t rlen = rd32(r2 + 20);
        if (rlen < 36 || rlen > 4096) return ACPI_PARSE_BAD_RSDP;
        const uint8_t *rx = map(rsdp_phys, rlen, ctx);
        if (!rx || !acpi_checksum_ok(rx, rlen)) return ACPI_PARSE_BAD_RSDP;
        root = rd64(rx + 24);
        entry_size = 8;
        root_sig = "XSDT";
    }
    if (root == 0) {                     /* ACPI 1.0, or a 2.0 RSDP without XSDT */
        root = rd32(r + 16);
        entry_size = 4;
        root_sig = "RSDT";
    }

    uint32_t root_len = 0;
    const uint8_t *rt = map_table(root, root_sig, map, ctx, &root_len);
    if (!rt) return ACPI_PARSE_BAD_ROOT;

    uint32_t n = (root_len - SDT_HEADER_LEN) / entry_size;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *e = rt + SDT_HEADER_LEN + i * entry_size;
        uint64_t phys = (entry_size == 8) ? rd64(e) : rd32(e);
        uint32_t flen = 0;
        const uint8_t *f = map_table(phys, "FACP", map, ctx, &flen);
        if (!f) continue;                /* another table, or an invalid FADT */
        read_fadt(f, flen, map, ctx, out);
        return ACPI_PARSE_OK;
    }
    return ACPI_PARSE_NO_FADT;
}
