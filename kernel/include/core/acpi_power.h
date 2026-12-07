/*
 * NeolyxOS ACPI power-off and reset
 *
 * Spec: docs/kernel/proposals/shutdown-flush.md, section 2.
 *
 * Two layers:
 *   - acpi_power_parse(): pure table parsing. It reads firmware memory only
 *     through an accessor that checks every range, never touches hardware
 *     and is built and tested on the host (tests/host/acpi_power_test.c).
 *   - acpi_power_capture() / acpi_power_off() / acpi_power_reset(): kernel
 *     side (kernel/src/core/acpi_power.c), port I/O and logging.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_ACPI_POWER_H
#define NEOLYX_ACPI_POWER_H

#include <stdint.h>

/* Largest table we accept (DSDTs on big servers are a few hundred KiB). */
#define ACPI_TABLE_MAX_LEN      (4u * 1024u * 1024u)

/* Generic Address Structure address spaces (ACPI 6.5, 5.2.3.2) */
#define ACPI_GAS_SYSTEM_MEMORY  0u
#define ACPI_GAS_SYSTEM_IO      1u

/* FADT flags */
#define ACPI_FADT_RESET_REG_SUP (1u << 10)

/* PM1 control register bits */
#define ACPI_PM1_SCI_EN         0x0001u
#define ACPI_PM1_SLP_TYP_SHIFT  10
#define ACPI_PM1_SLP_TYP_MASK   (0x7u << ACPI_PM1_SLP_TYP_SHIFT)
#define ACPI_PM1_SLP_EN         0x2000u

/* What shutdown and reset need from the firmware tables. Fields are only
 * meaningful when their has_* flag is set. */
typedef struct {
    uint32_t has_fadt;
    uint8_t  fadt_revision;
    uint32_t fadt_flags;

    /* PM1 control blocks (I/O ports); pm1b_cnt 0 = none */
    uint32_t has_pm1;
    uint16_t pm1a_cnt;
    uint16_t pm1b_cnt;

    /* Switching the chipset into ACPI mode (0 = already in ACPI mode) */
    uint32_t smi_cmd;
    uint8_t  acpi_enable;

    /* \_S5_ sleep type values, from the DSDT */
    uint32_t has_s5;
    uint8_t  slp_typa;
    uint8_t  slp_typb;

    /* Reset register (FADT 2.0+, RESET_REG_SUP) */
    uint32_t has_reset;
    uint8_t  reset_space;           /* ACPI_GAS_* */
    uint8_t  reset_value;
    uint64_t reset_addr;
} acpi_power_info_t;

/* Parse results (also logged by the kernel side) */
typedef enum {
    ACPI_PARSE_OK = 0,              /* FADT found; check has_* for the rest */
    ACPI_PARSE_NO_RSDP,             /* address 0 or not readable */
    ACPI_PARSE_BAD_RSDP,            /* signature, checksum or revision */
    ACPI_PARSE_BAD_ROOT,            /* XSDT/RSDT unreadable or invalid */
    ACPI_PARSE_NO_FADT,             /* no valid FACP in the root table */
} acpi_parse_result_t;

/*
 * Reads firmware memory: returns a pointer to len readable bytes at
 * physical address phys, or NULL when the range is not allowed (0, above
 * the identity map, wraps around).
 */
typedef const uint8_t *(*acpi_map_fn)(uint64_t phys, uint32_t len, void *ctx);

/*
 * acpi_power_parse - Fill *out from the tables under the RSDP at rsdp_phys.
 *
 * Validates the RSDP (signature, checksum, extended checksum for 2.0+),
 * the XSDT or RSDT and the FADT (signature, length, checksum) and the DSDT
 * before reading them. A missing or invalid DSDT or \_S5_ only leaves
 * has_s5 clear. Never writes anything but *out.
 */
acpi_parse_result_t acpi_power_parse(uint64_t rsdp_phys, acpi_map_fn map, void *ctx,
                                     acpi_power_info_t *out);

/*
 * acpi_find_s5 - Decode \_S5_ from DSDT AML (the whole table, header
 * included). Returns 0 and sets *typa / *typb (each 0-7), or -1 when the
 * object is missing or not a package of at least two small integers.
 */
int acpi_find_s5(const uint8_t *dsdt, uint32_t len, uint8_t *typa, uint8_t *typb);

/* Sum of len bytes is 0 (ACPI checksum rule). */
int acpi_checksum_ok(const uint8_t *p, uint32_t len);

/* ============ Kernel side (kernel/src/core/acpi_power.c) ============ */

/* Read the tables once, before the page allocator may reuse ACPI Reclaim
 * memory. Logs what was found. Never fails the boot. */
void acpi_power_capture(uint64_t rsdp_phys);

/* ACPI S5, then the emulator ports, then halt with a message. Never returns. */
void acpi_power_off(void) __attribute__((noreturn));

/* ACPI reset register, then 0xCF9, then the 8042, then a triple fault.
 * Never returns. */
void acpi_power_reset(void) __attribute__((noreturn));

/* What was captured (for diagnostics). */
const acpi_power_info_t *acpi_power_info(void);

#endif /* NEOLYX_ACPI_POWER_H */
