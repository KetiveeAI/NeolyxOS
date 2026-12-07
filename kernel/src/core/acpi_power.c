/*
 * NeolyxOS ACPI power-off and reset (kernel side)
 *
 * Spec: docs/kernel/proposals/shutdown-flush.md, section 2.
 *
 * acpi_power_capture() reads the firmware tables once at boot, before the
 * page allocator may hand ACPI Reclaim memory out (kernel/src/mm/pmm.c),
 * and keeps the few values shutdown and reset need. Parsing itself is in
 * acpi_tables.c (host-tested).
 *
 * Power-off order: ACPI S5 -> emulator ports (only under a hypervisor) ->
 * halt with "safe to turn off". Reset order: ACPI reset register -> 0xCF9
 * -> 8042 -> triple fault. Every step is logged before it runs, so a
 * machine that stops at one says which.
 *
 * The callers flush every volume first (vfs_sync_all); nothing here
 * touches storage.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "core/acpi_power.h"
#include "video/bootlog.h"

extern void serial_puts(const char *s);
extern void serial_putc(char c);

#define IDENTITY_LIMIT  0x100000000ULL      /* the kernel identity-maps 0-4 GB */

static acpi_power_info_t g_info;
static int g_captured;

/* ============ Port I/O ============ */

static inline void outb(uint16_t port, uint8_t v) { __asm__ volatile("outb %0, %1" :: "a"(v), "Nd"(port)); }
static inline void outw(uint16_t port, uint16_t v) { __asm__ volatile("outw %0, %1" :: "a"(v), "Nd"(port)); }
static inline uint8_t inb(uint16_t port) { uint8_t v; __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port)); return v; }
static inline uint16_t inw(uint16_t port) { uint16_t v; __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(port)); return v; }

/* About 1 us per write to the POST port; works with interrupts off. */
static void delay_us(uint32_t us) {
    for (uint32_t i = 0; i < us; i++) outb(0x80, 0);
}

/* ============ Logging ============ */

static void log_hex(uint64_t v) {
    static const char hex[] = "0123456789ABCDEF";
    serial_puts("0x");
    int started = 0;
    for (int s = 60; s >= 0; s -= 4) {
        uint8_t d = (uint8_t)((v >> s) & 0xF);
        if (d || started || s == 0) { serial_putc(hex[d]); started = 1; }
    }
}

static const char *parse_reason(acpi_parse_result_t r) {
    switch (r) {
    case ACPI_PARSE_OK:       return "ok";
    case ACPI_PARSE_NO_RSDP:  return "no RSDP from the loader";
    case ACPI_PARSE_BAD_RSDP: return "RSDP signature or checksum invalid";
    case ACPI_PARSE_BAD_ROOT: return "XSDT/RSDT missing or invalid";
    case ACPI_PARSE_NO_FADT:  return "no valid FADT";
    }
    return "unknown";
}

/* ============ Capture ============ */

static const uint8_t *kernel_map(uint64_t phys, uint32_t len, void *ctx) {
    (void)ctx;
    if (phys == 0 || len == 0) return 0;
    if (phys >= IDENTITY_LIMIT || len > IDENTITY_LIMIT - phys) return 0;
    return (const uint8_t *)(uintptr_t)phys;
}

void acpi_power_capture(uint64_t rsdp_phys) {
    acpi_parse_result_t r = acpi_power_parse(rsdp_phys, kernel_map, 0, &g_info);
    g_captured = 1;

    if (r != ACPI_PARSE_OK) {
        serial_puts("[ACPI-PWR] WARNING: tables not usable (");
        serial_puts(parse_reason(r));
        serial_puts("); power-off will use fallbacks\n");
        return;
    }
    serial_puts("[ACPI-PWR] FADT rev ");
    log_hex(g_info.fadt_revision);
    if (g_info.has_pm1) {
        serial_puts(", PM1a_CNT ");
        log_hex(g_info.pm1a_cnt);
        if (g_info.pm1b_cnt) { serial_puts(", PM1b_CNT "); log_hex(g_info.pm1b_cnt); }
    } else {
        serial_puts(", no PM1 control block");
    }
    if (g_info.has_s5) {
        serial_puts(", S5 SLP_TYP ");
        log_hex(g_info.slp_typa);
        serial_puts("/");
        log_hex(g_info.slp_typb);
    } else {
        serial_puts(", no \\_S5_ (ACPI power-off unavailable)");
    }
    if (g_info.has_reset) {
        serial_puts(g_info.reset_space == ACPI_GAS_SYSTEM_IO ? ", reset I/O " : ", reset mem ");
        log_hex(g_info.reset_addr);
        serial_puts(" <- ");
        log_hex(g_info.reset_value);
    }
    serial_puts("\n");
}

const acpi_power_info_t *acpi_power_info(void) {
    return g_captured ? &g_info : 0;
}

/* ============ Power-off ============ */

static int under_hypervisor(void) {
    uint32_t a = 1, b, c = 0, d;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    return (c >> 31) & 1;
}

/* Put the chipset in ACPI mode if firmware left it in legacy mode. */
static int acpi_enable_mode(void) {
    if (inw(g_info.pm1a_cnt) & ACPI_PM1_SCI_EN) return 0;
    if (g_info.smi_cmd == 0 || g_info.smi_cmd > 0xFFFFu || g_info.acpi_enable == 0) {
        serial_puts("[ACPI-PWR] SCI_EN clear and no way to enable ACPI mode; trying S5 anyway\n");
        return -1;
    }
    serial_puts("[ACPI-PWR] Enabling ACPI mode\n");
    outb((uint16_t)g_info.smi_cmd, g_info.acpi_enable);
    for (uint32_t ms = 0; ms < 1000; ms++) {
        if (inw(g_info.pm1a_cnt) & ACPI_PM1_SCI_EN) return 0;
        delay_us(1000);
    }
    serial_puts("[ACPI-PWR] ACPI mode did not come on within 1 s; trying S5 anyway\n");
    return -1;
}

static void try_acpi_s5(void) {
    if (!g_captured || !g_info.has_pm1 || !g_info.has_s5) {
        serial_puts("[POWER] Step 1/3: ACPI S5 skipped (no usable FADT or \\_S5_)\n");
        return;
    }
    serial_puts("[POWER] Step 1/3: ACPI S5\n");
    (void)acpi_enable_mode();

    uint16_t a = inw(g_info.pm1a_cnt);
    a = (uint16_t)((a & ~ACPI_PM1_SLP_TYP_MASK) | ((uint16_t)g_info.slp_typa << ACPI_PM1_SLP_TYP_SHIFT));
    if (g_info.pm1b_cnt) {
        uint16_t b = inw(g_info.pm1b_cnt);
        b = (uint16_t)((b & ~ACPI_PM1_SLP_TYP_MASK) | ((uint16_t)g_info.slp_typb << ACPI_PM1_SLP_TYP_SHIFT));
        outw(g_info.pm1b_cnt, (uint16_t)(b | ACPI_PM1_SLP_EN));
    }
    outw(g_info.pm1a_cnt, (uint16_t)(a | ACPI_PM1_SLP_EN));
    delay_us(100000);
    serial_puts("[POWER] ACPI S5 did not turn the machine off\n");
}

static void try_emulator_ports(void) {
    if (!under_hypervisor()) {
        serial_puts("[POWER] Step 2/3: emulator ports skipped (not a virtual machine)\n");
        return;
    }
    serial_puts("[POWER] Step 2/3: emulator power-off ports\n");
    outw(0x604, 0x2000);        /* QEMU PIIX4 / ICH9 */
    delay_us(50000);
    outw(0xB004, 0x2000);       /* Bochs, older QEMU */
    delay_us(50000);
    outw(0x4004, 0x3400);       /* VirtualBox */
    delay_us(50000);
    serial_puts("[POWER] Emulator ports did not turn the machine off\n");
}

void acpi_power_off(void) {
    __asm__ volatile("cli");
    serial_puts("[POWER] Powering off\n");
    try_acpi_s5();
    try_emulator_ports();

    serial_puts("[POWER] Step 3/3: could not power off.\n");
    serial_puts("[POWER] Files are saved. It is now safe to turn off the computer.\n");
    bootlog_set_mirror(1);      /* show the log, ending with the line above */
    for (;;) __asm__ volatile("cli; hlt");
}

/* ============ Reset ============ */

static void kbc_wait_input_empty(void) {
    for (uint32_t i = 0; i < 100000; i++) {
        if (!(inb(0x64) & 0x02)) return;
        delay_us(1);
    }
}

void acpi_power_reset(void) {
    __asm__ volatile("cli");
    serial_puts("[POWER] Restarting\n");

    if (g_captured && g_info.has_reset) {
        serial_puts("[POWER] Step 1/4: ACPI reset register\n");
        if (g_info.reset_space == ACPI_GAS_SYSTEM_IO) {
            outb((uint16_t)g_info.reset_addr, g_info.reset_value);
        } else if (g_info.reset_addr < IDENTITY_LIMIT) {
            *(volatile uint8_t *)(uintptr_t)g_info.reset_addr = g_info.reset_value;
        }
        delay_us(100000);
    } else {
        serial_puts("[POWER] Step 1/4: no ACPI reset register\n");
    }

    serial_puts("[POWER] Step 2/4: PCI reset control (0xCF9)\n");
    outb(0xCF9, 0x02);
    delay_us(10);
    outb(0xCF9, 0x06);
    delay_us(100000);

    serial_puts("[POWER] Step 3/4: keyboard controller reset\n");
    kbc_wait_input_empty();
    outb(0x64, 0xFE);
    delay_us(100000);

    serial_puts("[POWER] Step 4/4: triple fault\n");
    static const struct { uint16_t limit; uint64_t base; } __attribute__((packed)) null_idt = { 0, 0 };
    __asm__ volatile("lidt %0; int3" :: "m"(null_idt));
    for (;;) __asm__ volatile("cli; hlt");
}
