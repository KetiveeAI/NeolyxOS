/*
 * NeolyxOS Boot Firmware
 * 
 * ARCHITECTURE NOTE:
 * This is the BOOT FIRMWARE that provides the graphical boot menu.
 * The boot sequence is:
 *   1. UEFI Firmware loads kernel.bin
 *   2. startup.S calls kernel_main() defined HERE
 *   3. Boot Firmware shows menu (Install, Boot, Restore, etc.)
 *   4. When "Boot NeolyxOS" selected, calls nx_kernel_start() from main.c
 *
 * DO NOT rename kernel_main() - it is called by startup.S!
 * 
 * Copyright (c) 2025 KetiveeAI
 */

#include "core/acpi_power.h"
#include "include/core/boot_image.h"
#include "include/core/installer.h"
#include <stdint.h>
#include "include/utils/nucleus.h"
#include "include/video/splash.h"
#include "include/video/boot_menu.h"
#include "include/video/bootlog.h"
#include "include/storage/write_guard.h"
#include "include/drivers/virtio_gpu.h"
#include "fs/vfs.h"
#include "fs/nxfs.h"
#include "storage/ahci_block.h"
#include "include/config/nlc_config.h"

/* Boot info structure (must match bootloader) */
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint64_t memory_map_addr;
    uint64_t memory_map_size;
    uint64_t memory_map_desc_size;
    uint32_t memory_map_desc_version;
    uint64_t framebuffer_addr;
    uint32_t framebuffer_width;
    uint32_t framebuffer_height;
    uint32_t framebuffer_pitch;
    uint32_t framebuffer_bpp;
    uint64_t kernel_physical_base;
    uint64_t kernel_size;
    uint64_t acpi_rsdp;
    uint64_t reserved[8];
} NeolyxBootInfo;

#define NEOLYX_BOOT_MAGIC 0x4E454F58

/* PS/2 Keyboard ports */
#define KEYBOARD_DATA_PORT 0x60
#define KEYBOARD_STATUS_PORT 0x64

/* Serial port */
#define COM1_PORT 0x3F8

/* I/O functions */
static inline void outb(uint16_t port, uint8_t val) {
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint8_t inb(uint16_t port) {
    uint8_t ret;
    __asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static inline void outw(uint16_t port, uint16_t val) {
    __asm__ volatile("outw %0, %1" : : "a"(val), "Nd"(port));
}

/* Serial functions */
static void serial_init(void) {
    outb(COM1_PORT + 1, 0x00);
    outb(COM1_PORT + 3, 0x80);
    outb(COM1_PORT + 0, 0x03);
    outb(COM1_PORT + 1, 0x00);
    outb(COM1_PORT + 3, 0x03);
    outb(COM1_PORT + 2, 0xC7);
    outb(COM1_PORT + 4, 0x0B);
}

static void serial_putc(char c) {
    bootlog_putc(c);   /* kept for the on-screen boot log and crash screen */
    while ((inb(COM1_PORT + 5) & 0x20) == 0);
    outb(COM1_PORT, c);
}

static void serial_puts(const char *s) {
    while (*s) {
        if (*s == '\n') serial_putc('\r');
        serial_putc(*s++);
    }
}

/* Framebuffer state (boot manager internal) */
/* Framebuffer state (boot manager internal -> now shared global) */
extern volatile uint32_t *framebuffer;
extern uint32_t fb_width;
extern uint32_t fb_height;
extern uint32_t fb_pitch;

/* Exported framebuffer for desktop shell (accessed by main.c) */
volatile uint32_t *boot_framebuffer = 0;
uint32_t boot_fb_width = 0;
uint32_t boot_fb_height = 0;
uint32_t boot_fb_pitch = 0;

/* OS Version - Read from nlc_config or use defaults */
#define NEOLYX_VERSION_STRING "v1.0.1 Alpha"
#define NEOLYX_BOOT_MANAGER_TITLE "NeolyxOS Boot Firmware"

/* Draw pixel */
static void fb_put_pixel(uint32_t x, uint32_t y, uint32_t color) {
    if (framebuffer && x < fb_width && y < fb_height) {
        framebuffer[y * (fb_pitch / 4) + x] = color;
    }
}

/* Fill rectangle */
static void fb_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color) {
    for (uint32_t j = 0; j < h && (y + j) < fb_height; j++) {
        for (uint32_t i = 0; i < w && (x + i) < fb_width; i++) {
            fb_put_pixel(x + i, y + j, color);
        }
    }
}

/* Clear screen */
static void fb_clear(uint32_t color) {
    fb_fill_rect(0, 0, fb_width, fb_height, color);
}

/* Simple 8x16 font for text */
const uint8_t font_basic[95][16] = {
    /* Space ' ' */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* ! */ {0x00,0x00,0x18,0x3C,0x3C,0x3C,0x18,0x18,0x18,0x00,0x18,0x18,0x00,0x00,0x00,0x00},
    /* " - ' */ {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
    /* ( */ {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
    /* 0-9 */
    {0x00,0x00,0x7C,0xC6,0xC6,0xCE,0xDE,0xF6,0xE6,0xC6,0xC6,0x7C,0x00,0x00,0x00,0x00}, /* 0 */
    {0x00,0x00,0x18,0x38,0x78,0x18,0x18,0x18,0x18,0x18,0x18,0x7E,0x00,0x00,0x00,0x00}, /* 1 */
    {0x00,0x00,0x7C,0xC6,0x06,0x0C,0x18,0x30,0x60,0xC0,0xC6,0xFE,0x00,0x00,0x00,0x00}, /* 2 */
    {0x00,0x00,0x7C,0xC6,0x06,0x06,0x3C,0x06,0x06,0x06,0xC6,0x7C,0x00,0x00,0x00,0x00}, /* 3 */
    {0x00,0x00,0x0C,0x1C,0x3C,0x6C,0xCC,0xFE,0x0C,0x0C,0x0C,0x1E,0x00,0x00,0x00,0x00}, /* 4 */
    {0x00,0x00,0xFE,0xC0,0xC0,0xC0,0xFC,0x06,0x06,0x06,0xC6,0x7C,0x00,0x00,0x00,0x00}, /* 5 */
    {0x00,0x00,0x38,0x60,0xC0,0xC0,0xFC,0xC6,0xC6,0xC6,0xC6,0x7C,0x00,0x00,0x00,0x00}, /* 6 */
    {0x00,0x00,0xFE,0xC6,0x06,0x06,0x0C,0x18,0x30,0x30,0x30,0x30,0x00,0x00,0x00,0x00}, /* 7 */
    {0x00,0x00,0x7C,0xC6,0xC6,0xC6,0x7C,0xC6,0xC6,0xC6,0xC6,0x7C,0x00,0x00,0x00,0x00}, /* 8 */
    {0x00,0x00,0x7C,0xC6,0xC6,0xC6,0x7E,0x06,0x06,0x06,0x0C,0x78,0x00,0x00,0x00,0x00}, /* 9 */
    /* : - @ */ {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
    /* A-Z */
    {0x00,0x00,0x10,0x38,0x6C,0xC6,0xC6,0xFE,0xC6,0xC6,0xC6,0xC6,0x00,0x00,0x00,0x00}, /* A */
    {0x00,0x00,0xFC,0x66,0x66,0x66,0x7C,0x66,0x66,0x66,0x66,0xFC,0x00,0x00,0x00,0x00}, /* B */
    {0x00,0x00,0x3C,0x66,0xC2,0xC0,0xC0,0xC0,0xC0,0xC2,0x66,0x3C,0x00,0x00,0x00,0x00}, /* C */
    {0x00,0x00,0xF8,0x6C,0x66,0x66,0x66,0x66,0x66,0x66,0x6C,0xF8,0x00,0x00,0x00,0x00}, /* D */
    {0x00,0x00,0xFE,0x66,0x62,0x68,0x78,0x68,0x60,0x62,0x66,0xFE,0x00,0x00,0x00,0x00}, /* E */
    {0x00,0x00,0xFE,0x66,0x62,0x68,0x78,0x68,0x60,0x60,0x60,0xF0,0x00,0x00,0x00,0x00}, /* F */
    {0x00,0x00,0x3C,0x66,0xC2,0xC0,0xC0,0xDE,0xC6,0xC6,0x66,0x3A,0x00,0x00,0x00,0x00}, /* G */
    {0x00,0x00,0xC6,0xC6,0xC6,0xC6,0xFE,0xC6,0xC6,0xC6,0xC6,0xC6,0x00,0x00,0x00,0x00}, /* H */
    {0x00,0x00,0x3C,0x18,0x18,0x18,0x18,0x18,0x18,0x18,0x18,0x3C,0x00,0x00,0x00,0x00}, /* I */
    {0x00,0x00,0x1E,0x0C,0x0C,0x0C,0x0C,0x0C,0xCC,0xCC,0xCC,0x78,0x00,0x00,0x00,0x00}, /* J */
    {0x00,0x00,0xE6,0x66,0x6C,0x6C,0x78,0x6C,0x6C,0x66,0x66,0xE6,0x00,0x00,0x00,0x00}, /* K */
    {0x00,0x00,0xF0,0x60,0x60,0x60,0x60,0x60,0x60,0x62,0x66,0xFE,0x00,0x00,0x00,0x00}, /* L */
    {0x00,0x00,0xC6,0xEE,0xFE,0xFE,0xD6,0xC6,0xC6,0xC6,0xC6,0xC6,0x00,0x00,0x00,0x00}, /* M */
    {0x00,0x00,0xC6,0xE6,0xF6,0xFE,0xDE,0xCE,0xC6,0xC6,0xC6,0xC6,0x00,0x00,0x00,0x00}, /* N */
    {0x00,0x00,0x7C,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00,0x00,0x00,0x00}, /* O */
    {0x00,0x00,0xFC,0x66,0x66,0x66,0x7C,0x60,0x60,0x60,0x60,0xF0,0x00,0x00,0x00,0x00}, /* P */
    {0x00,0x00,0x7C,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0xD6,0xDE,0x7C,0x00,0x00,0x00,0x00}, /* Q */
    {0x00,0x00,0xFC,0x66,0x66,0x66,0x7C,0x6C,0x66,0x66,0x66,0xE6,0x00,0x00,0x00,0x00}, /* R */
    {0x00,0x00,0x7C,0xC6,0xC6,0x60,0x38,0x0C,0x06,0xC6,0xC6,0x7C,0x00,0x00,0x00,0x00}, /* S */
    {0x00,0x00,0x7E,0x7E,0x5A,0x18,0x18,0x18,0x18,0x18,0x18,0x3C,0x00,0x00,0x00,0x00}, /* T */
    {0x00,0x00,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00,0x00,0x00,0x00}, /* U */
    {0x00,0x00,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x6C,0x38,0x10,0x00,0x00,0x00,0x00}, /* V */
    {0x00,0x00,0xC6,0xC6,0xC6,0xC6,0xD6,0xD6,0xD6,0xFE,0xEE,0x6C,0x00,0x00,0x00,0x00}, /* W */
    {0x00,0x00,0xC6,0xC6,0x6C,0x7C,0x38,0x38,0x7C,0x6C,0xC6,0xC6,0x00,0x00,0x00,0x00}, /* X */
    {0x00,0x00,0x66,0x66,0x66,0x66,0x3C,0x18,0x18,0x18,0x18,0x3C,0x00,0x00,0x00,0x00}, /* Y */
    {0x00,0x00,0xFE,0xC6,0x86,0x0C,0x18,0x30,0x60,0xC2,0xC6,0xFE,0x00,0x00,0x00,0x00}, /* Z */
    /* [ - ` */ {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
    /* a-z */
    {0x00,0x00,0x00,0x00,0x00,0x78,0x0C,0x7C,0xCC,0xCC,0xCC,0x76,0x00,0x00,0x00,0x00}, /* a */
    {0x00,0x00,0xE0,0x60,0x60,0x78,0x6C,0x66,0x66,0x66,0x66,0x7C,0x00,0x00,0x00,0x00}, /* b */
    {0x00,0x00,0x00,0x00,0x00,0x7C,0xC6,0xC0,0xC0,0xC0,0xC6,0x7C,0x00,0x00,0x00,0x00}, /* c */
    {0x00,0x00,0x1C,0x0C,0x0C,0x3C,0x6C,0xCC,0xCC,0xCC,0xCC,0x76,0x00,0x00,0x00,0x00}, /* d */
    {0x00,0x00,0x00,0x00,0x00,0x7C,0xC6,0xFE,0xC0,0xC0,0xC6,0x7C,0x00,0x00,0x00,0x00}, /* e */
    {0x00,0x00,0x38,0x6C,0x64,0x60,0xF0,0x60,0x60,0x60,0x60,0xF0,0x00,0x00,0x00,0x00}, /* f */
    {0x00,0x00,0x00,0x00,0x00,0x76,0xCC,0xCC,0xCC,0xCC,0xCC,0x7C,0x0C,0xCC,0x78,0x00}, /* g */
    {0x00,0x00,0xE0,0x60,0x60,0x6C,0x76,0x66,0x66,0x66,0x66,0xE6,0x00,0x00,0x00,0x00}, /* h */
    {0x00,0x00,0x18,0x18,0x00,0x38,0x18,0x18,0x18,0x18,0x18,0x3C,0x00,0x00,0x00,0x00}, /* i */
    {0x00,0x00,0x06,0x06,0x00,0x0E,0x06,0x06,0x06,0x06,0x06,0x06,0x66,0x66,0x3C,0x00}, /* j */
    {0x00,0x00,0xE0,0x60,0x60,0x66,0x6C,0x78,0x78,0x6C,0x66,0xE6,0x00,0x00,0x00,0x00}, /* k */
    {0x00,0x00,0x38,0x18,0x18,0x18,0x18,0x18,0x18,0x18,0x18,0x3C,0x00,0x00,0x00,0x00}, /* l */
    {0x00,0x00,0x00,0x00,0x00,0xEC,0xFE,0xD6,0xD6,0xD6,0xD6,0xC6,0x00,0x00,0x00,0x00}, /* m */
    {0x00,0x00,0x00,0x00,0x00,0xDC,0x66,0x66,0x66,0x66,0x66,0x66,0x00,0x00,0x00,0x00}, /* n */
    {0x00,0x00,0x00,0x00,0x00,0x7C,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00,0x00,0x00,0x00}, /* o */
    {0x00,0x00,0x00,0x00,0x00,0xDC,0x66,0x66,0x66,0x66,0x66,0x7C,0x60,0x60,0xF0,0x00}, /* p */
    {0x00,0x00,0x00,0x00,0x00,0x76,0xCC,0xCC,0xCC,0xCC,0xCC,0x7C,0x0C,0x0C,0x1E,0x00}, /* q */
    {0x00,0x00,0x00,0x00,0x00,0xDC,0x76,0x66,0x60,0x60,0x60,0xF0,0x00,0x00,0x00,0x00}, /* r */
    {0x00,0x00,0x00,0x00,0x00,0x7C,0xC6,0x60,0x38,0x0C,0xC6,0x7C,0x00,0x00,0x00,0x00}, /* s */
    {0x00,0x00,0x10,0x30,0x30,0xFC,0x30,0x30,0x30,0x30,0x36,0x1C,0x00,0x00,0x00,0x00}, /* t */
    {0x00,0x00,0x00,0x00,0x00,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0x76,0x00,0x00,0x00,0x00}, /* u */
    {0x00,0x00,0x00,0x00,0x00,0xC6,0xC6,0xC6,0xC6,0xC6,0x6C,0x38,0x00,0x00,0x00,0x00}, /* v */
    {0x00,0x00,0x00,0x00,0x00,0xC6,0xC6,0xD6,0xD6,0xD6,0xFE,0x6C,0x00,0x00,0x00,0x00}, /* w */
    {0x00,0x00,0x00,0x00,0x00,0xC6,0x6C,0x38,0x38,0x38,0x6C,0xC6,0x00,0x00,0x00,0x00}, /* x */
    {0x00,0x00,0x00,0x00,0x00,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x7E,0x06,0x0C,0xF8,0x00}, /* y */
    {0x00,0x00,0x00,0x00,0x00,0xFE,0xCC,0x18,0x30,0x60,0xC6,0xFE,0x00,0x00,0x00,0x00}, /* z */
};

/* Platform detection */
static int g_is_vm = 0;       /* 1 if running in VM */
static int g_is_physical = 0; /* 1 if real hardware */

static void detect_platform(void) {
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0x40000000));
    
    g_is_vm = (ebx == 0x4B4D564B); /* "KVMK" = KVM/QEMU */
    if (!g_is_vm) {
        __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1));
        g_is_vm = (ecx & (1 << 31)) != 0;  /* Hypervisor present bit */
    }
    g_is_physical = !g_is_vm;
    
    serial_puts("[PLATFORM] ");
    serial_puts(g_is_vm ? "Virtual Machine detected\n" : "Physical hardware detected\n");
}

/*
 * Nothing in the boot menu asks for the account password, so nothing in it may
 * reach personal files or the account store
 * (docs/kernel/proposals/boot-menu-password.md). The kernel's own Terminal
 * and disk tool do: developer builds only,
 * make -C kernel KCFLAGS=-DBOOT_MENU_TOOLS=1. Never in an image for users.
 */
#ifndef BOOT_MENU_TOOLS
#define BOOT_MENU_TOOLS 0
#endif

#define MOUSE_DATA_PORT    0x60
#define MOUSE_STATUS_PORT  0x64
#define MOUSE_CMD_PORT     0x64

static int mouse_initialized = 0;
static bm_t g_menu;

static void mouse_wait_write(void) {
    for (int i = 0; i < 100000; i++) {
        if (!(inb(MOUSE_STATUS_PORT) & 0x02)) return;
    }
}

static void mouse_wait_read(void) {
    for (int i = 0; i < 100000; i++) {
        if (inb(MOUSE_STATUS_PORT) & 0x01) return;
    }
}

static void mouse_cmd(uint8_t cmd) {
    mouse_wait_write();
    outb(MOUSE_CMD_PORT, 0xD4);
    mouse_wait_write();
    outb(MOUSE_DATA_PORT, cmd);
    mouse_wait_read();
    inb(MOUSE_DATA_PORT); /* ACK */
}

extern int ps2_controller_present(void);   /* src/drivers/input/mouse.c */

static void mouse_init(void) {
    /* No 8042 (status reads 0xFF): its ports would return garbage packets */
    if (!ps2_controller_present()) {
        mouse_initialized = 0;
        serial_puts("[BOOT] No PS/2 controller: boot manager mouse disabled\n");
        return;
    }
    
    /* Enable auxiliary device */
    mouse_wait_write();
    outb(MOUSE_CMD_PORT, 0xA8);
    
    /* Enable interrupts */
    mouse_wait_write();
    outb(MOUSE_CMD_PORT, 0x20);
    mouse_wait_read();
    uint8_t status = inb(MOUSE_DATA_PORT) | 0x02;
    mouse_wait_write();
    outb(MOUSE_CMD_PORT, 0x60);
    mouse_wait_write();
    outb(MOUSE_DATA_PORT, status);
    
    /* Use default settings */
    mouse_cmd(0xF6);
    
    /* Enable mouse */
    mouse_cmd(0xF4);
    
    mouse_initialized = 1;
    serial_puts("[OK] Mouse initialized\n");
}

/* The next byte of a packet that has begun, -1 when it does not come */
static int mouse_next(void) {
    for (int i = 0; i < 10000; i++) {
        if ((inb(MOUSE_STATUS_PORT) & 0x21) == 0x21) return inb(MOUSE_DATA_PORT);
    }
    return -1;
}

/* One movement packet, if there is one. @dy counts down the screen. */
static int mouse_poll(int32_t *dx, int32_t *dy, uint8_t *buttons) {
    if (!mouse_initialized) return 0;
    /* Bit 0: a byte is there; bit 5: from the mouse. Keys are get_key()'s. */
    if ((inb(MOUSE_STATUS_PORT) & 0x21) != 0x21) return 0;
    uint8_t first = inb(MOUSE_DATA_PORT);
    if (!(first & 0x08)) return 0;      /* not the start of a packet: drop it */
    int x = mouse_next();
    int y = x < 0 ? -1 : mouse_next();
    if (y < 0) return 0;
    if (first & 0xC0) x = y = 0;        /* overflow: the counts mean nothing */
    else {
        if (first & 0x10) x -= 256;     /* nine-bit signed numbers */
        if (first & 0x20) y -= 256;
    }
    *dx = x;
    *dy = -y;
    *buttons = first & 0x07;
    return 1;
}

/* Check for KEYBOARD key (non-blocking) - ignores mouse data */
static int key_available(void) {
    if (!ps2_controller_present()) return 0;
    uint8_t status = inb(KEYBOARD_STATUS_PORT);
    /* Bit 0 = data ready, Bit 5 = 1 means from mouse (skip mouse data) */
    return (status & 0x01) && !(status & 0x20);
}

/* Get key (non-blocking, returns 0 if none) */
static uint8_t get_key(void) {
    if (key_available()) {
        return inb(KEYBOARD_DATA_PORT);
    }
    return 0;
}

#if BOOT_MENU_TOOLS
/* Wait for key (blocking) */
static uint8_t wait_key(void) {
    for (;;) {
        /* Nothing draws the pointer here: drop mouse bytes, which would
         * otherwise sit in the controller in front of the next key. */
        if ((inb(KEYBOARD_STATUS_PORT) & 0x21) == 0x21 && ps2_controller_present())
            (void)inb(KEYBOARD_DATA_PORT);
        if (key_available()) {
            uint8_t key = inb(KEYBOARD_DATA_PORT);
            /* A release (bit 7), e.g. of the Enter that opened this
             * screen, is not a key press; neither is the 0xE0 prefix. */
            if (!(key & 0x80)) return key;
        }
        __asm__ volatile("pause");
    }
}
#endif

/*
 * Who reads the PS/2 controller: the boot manager polls its ports, but the
 * interrupt handlers (IRQ1 keyboard, IRQ12 mouse; on since idt_init) would
 * take nearly every byte first and the menu would not react. It masks both
 * while it is on screen, and while the installer runs, which polls too
 * (kbd_wait_key). The terminal and the kernel proper use the interrupt-
 * driven drivers: hand input back before calling them.
 */
extern void pic_mask_irq(uint8_t irq);
extern void pic_unmask_irq(uint8_t irq);

static void menu_input_polled(int polled) {
    if (polled) {
        pic_mask_irq(1);
        pic_mask_irq(12);
    } else {
        pic_unmask_irq(1);
        pic_unmask_irq(12);
    }
}

/* The installer, from the menu. Returns when nothing was installed. After an
 * installation the computer starts again: what is in memory belongs to the
 * system as it was before. */
extern int installer_run_wizard(void);
extern void acpi_power_reset(void);

static void install_from_menu(void) {
#if INSTALLER_WRITES_TARGET
    /* It polls the keyboard only: no mouse bytes in between */
    mouse_wait_write();
    outb(MOUSE_CMD_PORT, 0xA7);
    for (int i = 0; i < 100 && (inb(MOUSE_STATUS_PORT) & 0x01); i++) (void)inb(MOUSE_DATA_PORT);
    int rc = installer_run_wizard();
    if (rc == 0) {
        serial_puts("[BOOT] Installed: restarting\n");
        (void)vfs_sync_all(0);
        acpi_power_reset();
    }
    serial_puts(rc > 0 ? "[BOOT] Installer cancelled\n" : "[BOOT] ERROR: installation failed\n");
#else
    /* See INSTALLER_WRITES_TARGET: no disk is erased for nothing. The menu
     * has no such entry then. */
    serial_puts("[BOOT] Installing is not available yet\n");
#endif
    mouse_init();
}

/* ============ Kernel Entry ============ */

/*
 * Forward declaration for the full kernel entry point.
 * nx_kernel_start() is defined in src/core/main.c
 * It initializes all kernel subsystems and runs the OS.
 */
extern void nx_kernel_start(void);

/* Global boot info pointer for passing to kernel */
NeolyxBootInfo *g_boot_info = 0;  /* Non-static for installer.c access */

/*
 * kernel_main - Boot Manager Entry Point
 *
 * Called by startup.S after CPU initialization.
 * Shows the graphical boot menu and handles user selection.
 */
/* ============ Boot Menu ============ */

/* NeolyxOS or, with @rescue, its rescue mode (docs/RECOVERY.md) */
static void menu_start(int rescue) {
    boot_desktop_set_start(rescue);
    if (g_menu.verbose) {
        fb_clear(0);
        bootlog_set_mirror(1);
        serial_puts("[BOOT] Verbose boot, from the menu: log shown on screen until the desktop starts\n");
    } else {
        splash_init((uint64_t)(uintptr_t)framebuffer, fb_width, fb_height, fb_pitch);
        splash_show();
        splash_update(10, rescue == BOOT_DESKTOP_NORMAL ? "" : "Starting NeolyxOS Rescue");
    }
    menu_input_polled(0);
    nx_kernel_start();
    /* Only if the kernel came back */
    boot_desktop_set_start(BOOT_DESKTOP_NORMAL);
    bootlog_set_mirror(0);
    splash_hide();
    menu_input_polled(1);
    mouse_init();
}

#if BOOT_MENU_TOOLS
static void menu_terminal(void) {
    extern int network_init(void);
    extern void tcpip_init(void);
    extern void terminal_shell_run(uint64_t fb_addr, uint32_t width, uint32_t height, uint32_t pitch);
    if (network_init() == 0) tcpip_init();
    else serial_puts("[WARN] Network init failed\n");
    menu_input_polled(0);
    terminal_shell_run((uint64_t)framebuffer, fb_width, fb_height, fb_pitch);
    menu_input_polled(1);
}

static void menu_disk_tool(void) {
    do nucleus_draw(framebuffer, fb_width, fb_height, fb_pitch);
    while (nucleus_handle_input(wait_key()) != -1);
}
#endif

static void menu_power(int restart) {
    bm_message(&g_menu, restart ? "Restarting" : "Shutting down", "");
    if (vfs_sync_all(0) != VFS_OK) serial_puts("[BOOT] WARNING: not every disk could be flushed\n");
    if (restart) acpi_power_reset();
    acpi_power_off();
}

/* Do what the menu asked for, then show the page again */
static void menu_do(bm_action_t a) {
    bm_page_t page = a == BM_START || a == BM_RESCUE || a == BM_BROWSER ? BM_PAGE_MAIN : BM_PAGE_OPTIONS;
    switch (a) {
        case BM_START:     menu_start(BOOT_DESKTOP_NORMAL); break;
        case BM_RESCUE:    menu_start(BOOT_DESKTOP_RESCUE); break;
        case BM_BROWSER:   menu_start(BOOT_DESKTOP_RESCUE_BROWSER); break;
        case BM_RESTART:
        case BM_FIRMWARE:  menu_power(1); break;
        case BM_SHUT_DOWN: menu_power(0); break;
        case BM_INSTALL:   install_from_menu(); break;
#if BOOT_MENU_TOOLS
        case BM_TERMINAL:  menu_terminal(); break;
        case BM_DISK_TOOL: menu_disk_tool(); break;
#endif
        default:           return;      /* the menu did it itself */
    }
    bm_show(&g_menu, page);
}

/* The F2 boot menu. Does not return. */
static void menu_run(void) {
    uint32_t has = (INSTALLER_WRITES_TARGET ? BM_HAS_INSTALL : 0) | (BOOT_MENU_TOOLS ? BM_HAS_TOOLS : 0);
    if (bm_init(&g_menu, framebuffer, fb_width, fb_height, fb_pitch, has, NEOLYX_VERSION_STRING) != 0) {
        serial_puts("[BOOT] ERROR: this screen cannot show the boot menu, starting NeolyxOS\n");
        menu_start(BOOT_DESKTOP_NORMAL);
        for (;;) __asm__ volatile("hlt");
    }
    g_menu.verbose = bootlog_mirror_active();
    bootlog_set_mirror(0);              /* the menu owns the screen */
    menu_input_polled(1);
    g_menu.pointer = mouse_initialized;
    bm_show(&g_menu, BM_PAGE_MAIN);
    serial_puts("[OK] Boot Firmware displayed\n");
    for (;;) {
        /* Every packet that waits, as one movement: drawing between them
         * would let a fast mouse overrun the controller */
        int32_t dx = 0, dy = 0, x, y;
        uint8_t buttons = g_menu.buttons, now;
        int moved = 0;
        while (moved < 32 && mouse_poll(&x, &y, &now)) {
            dx += x;
            dy += y;
            moved++;
            if (now != buttons) { buttons = now; break; }   /* no click is lost */
        }
        bm_action_t a = moved ? bm_mouse(&g_menu, dx, dy, buttons) : BM_NONE;
        if (a == BM_NONE) {
            uint8_t key = get_key();
            if (key) a = bm_key(&g_menu, key);
        }
        if (a != BM_NONE) {
            serial_puts("[MENU] ");
            serial_puts(bm_action_name(a));
            serial_puts("\n");
            menu_do(a);
            g_menu.pointer = mouse_initialized;
        }
        __asm__ volatile("pause");
    }
}

/* ============ Loader Boot Flags ============ */

static void boot_log_hex(uint64_t v) {
    static const char hex[] = "0123456789ABCDEF";
    serial_puts("0x");
    for (int i = 60; i >= 0; i -= 4) serial_putc(hex[(v >> i) & 0xF]);
}

/*
 * Apply the loader's boot flags word (NeolyxBootInfo.reserved[4], format in
 * include/video/bootlog.h): attach the boot log to the framebuffer, start the
 * live on-screen log if asked, and turn on disk write protection if asked.
 * A loader that predates the word passes 0, which means no flags.
 */
static void boot_apply_loader_flags(const NeolyxBootInfo *info) {
    uint32_t flags = 0, pixfmt = NEOLYX_PIXFMT_BGRX8;
    int valid = bootlog_boot_flags(info->reserved[4], &flags, &pixfmt);
    
    serial_puts("[BOOT] Framebuffer ");
    boot_log_hex(info->framebuffer_addr);
    serial_puts(" pitch ");
    boot_log_hex(info->framebuffer_pitch);
    serial_puts(valid ? ", loader flags present\n" : ", no loader flags (older loader)\n");
    
    int rc = bootlog_attach_fb(info->framebuffer_addr, info->framebuffer_width,
                               info->framebuffer_height, info->framebuffer_pitch);
    if (rc == -2) {
        serial_puts("[BOOT] WARNING: framebuffer is above 4 GB; the kernel maps only 0-4 GB, "
                    "so no on-screen log or crash screen\n");
    } else if (rc != 0) {
        serial_puts("[BOOT] WARNING: framebuffer unusable for the boot log\n");
    }
    
    if (pixfmt == NEOLYX_PIXFMT_RGBX8) {
        serial_puts("[BOOT] WARNING: GOP pixel format is RGB; the desktop draws BGR, "
                    "so red and blue will be swapped\n");
    } else if (pixfmt != NEOLYX_PIXFMT_BGRX8) {
        serial_puts("[BOOT] WARNING: GOP pixel format is not 32-bit BGR/RGB; colors may be wrong\n");
    }
    
    if (flags & NEOLYX_BOOT_FLAG_WRITE_PROTECT) {
        storage_write_guard_enable();
    }
    /* NXGPU G3.4: virtio-gpu is used by default when present; the loader
     * reports \EFI\BOOT\novirtiogpu.flg to turn it off. Bit 2 is the old
     * opt-in (virtiogpu.flg) from a loader that predates G3.4. */
    if (flags & NEOLYX_BOOT_FLAG_NO_VIRTIO_GPU) {
        virtio_gpu_set_enabled(0);
        serial_puts("[BOOT] novirtiogpu.flg: virtio-gpu turned off for this boot "
                    "(a VIRTIO_GPU_TEST_FORCE_ON test kernel ignores it; see [VIRTIO-GPU])\n");
    } else if (flags & NEOLYX_BOOT_FLAG_VIRTIO_GPU) {
        serial_puts("[BOOT] virtiogpu.flg from an older loader: ignored, virtio-gpu is on by default\n");
    }
    if (flags & NEOLYX_BOOT_FLAG_VERBOSE) {
        bootlog_set_mirror(1);
        serial_puts("[BOOT] Verbose boot: log shown on screen until the desktop starts\n");
    }
}

void kernel_main(NeolyxBootInfo *boot_info) {

    serial_init();
    serial_puts("\n\n========================================\n");
    serial_puts("    NeolyxOS Boot Firmware\n");
    serial_puts("========================================\n\n");
    
    /* CRITICAL: Initialize GDT with Ring 3 user segments FIRST
     * This MUST be done before any hardware init to ensure proper
     * segment selectors for later userspace transition */
    serial_puts("[BOOT] Loading GDT with Ring 3 segments...\n");
    extern void gdt_init(void);
    gdt_init();
    
    /* CRITICAL: Initialize IDT with exception handlers IMMEDIATELY after GDT
     * This enables page fault, GPF, and double fault handlers with IST1 stack.
     * Without this, any exception causes a triple fault (CPU reset). */
    serial_puts("[BOOT] Initializing IDT with IST1 exception handlers...\\n");
    extern void idt_init(void);
    idt_init();
    serial_puts("[BOOT] IDT ready with exception handling\\n");
    
    /* Program the PIT for 1000 Hz so pit_get_ticks() counts milliseconds
     * (SYS_TIME and every desktop animation depend on it). Without this the
     * timer ran at the reset default of 18.2 Hz. */
    extern void pit_init(void);
    pit_init();

    /* Wall clock: read the CMOS RTC once, with the PIT running, so
     * rtc.unix (132) = boot time + PIT milliseconds since. */
    extern void rtc_init(void);
    rtc_init();
    
    g_boot_info = boot_info;  /* Save for kernel */
    
    if (!boot_info || boot_info->magic != NEOLYX_BOOT_MAGIC) {
        serial_puts("[ERROR] Invalid boot info!\n");
        goto halt_loop;
    }
    
    if (boot_info->framebuffer_addr && boot_info->framebuffer_width > 0) {
        framebuffer = (volatile uint32_t*)boot_info->framebuffer_addr;
        fb_width = boot_info->framebuffer_width;
        fb_height = boot_info->framebuffer_height;
        fb_pitch = boot_info->framebuffer_pitch;
        
        /* Export for desktop shell (accessed via extern in main.c) */
        boot_framebuffer = framebuffer;
        boot_fb_width = fb_width;
        boot_fb_height = fb_height;
        boot_fb_pitch = fb_pitch;
        
        serial_puts("[OK] Framebuffer initialized\n");
        
        /* Boot log on screen: always for crash screens; live when the
         * loader asked for verbose diagnostics (hardware smoke tests). */
        boot_apply_loader_flags(boot_info);
        
        /* Detect VM vs physical hardware for optimization */
        detect_platform();
        
        /* Initialize mouse */
        mouse_init();

        
        /* Read what power-off and reset need from the ACPI tables now: the
         * page allocator below may hand ACPI Reclaim memory out. Read-only;
         * a failure only means power-off uses its fallbacks.
         * (docs/kernel/proposals/shutdown-flush.md, P3) */
        acpi_power_capture(boot_info->acpi_rsdp);

        /* Initialize Physical Memory Manager (required for AHCI DMA) */
        if (boot_info->memory_map_addr && boot_info->memory_map_size > 0) {
            extern void pmm_init(void *mmap, uint64_t size, uint64_t desc_size);
            uint64_t desc_size = boot_info->memory_map_desc_size;
            if (desc_size == 0) desc_size = 48;  /* Default UEFI desc size */
            pmm_init((void *)boot_info->memory_map_addr, 
                     boot_info->memory_map_size,
                     desc_size);
            
            /* Reserve kernel memory (text + data + bss) */
            extern uint64_t kernel_start; /* Defined in linker script */
            extern uint64_t kernel_end;   /* Defined in linker script */
            /* Note: linker script symbols are addresses, use & to get value */
            /* Actually, checking linker.ld, standard names are _start (entry) and __bss_end or end */
            extern char _start[];
            extern char __bss_end[];
            
            uint64_t k_start = (uint64_t)_start;
            uint64_t k_end = (uint64_t)__bss_end;
            uint64_t k_size = k_end - k_start;
            
            /* Align to page boundaries */
            k_size = (k_size + 4095) & ~4095;
            
            extern void pmm_reserve_region(uint64_t start, uint64_t size);
            pmm_reserve_region(k_start, k_size);
            
            /* Desktop shell image loaded by the UEFI loader (boot volume) */
            extern int boot_desktop_image_init(uint64_t phys, uint64_t size, uint64_t magic);
            (void)boot_desktop_image_init(boot_info->reserved[1],
                                          boot_info->reserved[2],
                                          boot_info->reserved[3]);
            
            serial_puts("[OK] PMM initialized for AHCI\n");
        }
        
        /* Enable interrupts here, explicitly. Until K0 they were switched on
         * as a side effect: the first PMM allocation (AHCI port rebase in
         * nucleus_init, just below) executed STI when releasing its lock.
         * The PMM lock now restores the caller's interrupt state, so the
         * boot path enables them itself, at the same point, before the
         * code that relies on timer ticks (driver and disk timeouts). The
         * IDT, PIC and PIT were set up above. */
        {
            extern void interrupts_enable(void);
            interrupts_enable();
            serial_puts("[BOOT] Interrupts enabled (IDT, PIC and PIT ready)\n");
        }
        
         /* Initialize Nucleus Disk Manager */
        serial_puts("[BOOT] Starting nucleus_init...\n");
        nucleus_init();
        serial_puts("[OK] Nucleus initialized\n");
        
        /* Initialize kernel heap for dynamic memory allocation */
        {
            extern void heap_init(uint64_t start_addr, uint64_t size);
            /* 16MB kernel heap from the PMM. It must not sit at a fixed
             * address in 16MB-256MB: that range is the per-process user
             * window (see include/mm/addrspace.h) and is reserved. */
            /* Below 4 GB: drivers use heap memory for DMA, and some program
             * only 32 address bits (AC97). */
            extern uint64_t pmm_alloc_pages_below(uint64_t count, uint64_t limit);
            const uint64_t heap_size = 0x1000000;
            uint64_t heap_base = pmm_alloc_pages_below(heap_size / 4096, 0x100000000ULL);
            if (heap_base == 0 || heap_base + heap_size > 0x100000000ULL) {
                serial_puts("[FATAL] Cannot allocate kernel heap below 4GB - halting\n");
                for (;;) { __asm__ volatile("cli; hlt"); }
            }
            heap_init(heap_base, heap_size);
            serial_puts("[OK] Heap initialized from PMM\n");
        }
        
        /* Initialize Filesystem Layer */
        serial_puts("[BOOT] Initializing VFS/NXFS components...\n");
        vfs_init();
        nxfs_init();
        
        /* Initialize FAT32 for ESP access */
        extern void fat_init(void);
        fat_init();
        
        ahci_block_init();
        
        /* Try to mount ESP (boot disk) as FAT32 at root for user program access */
        ahci_block_dev_t *esp_device = ahci_block_open(0);  /* Port 0 = boot disk */
        if (esp_device) {
            /* FAT driver uses direct AHCI sector I/O - no block ops needed */
            int mount_result = vfs_mount("/", esp_device, "fat32", 0);
            if (mount_result == 0) {
                serial_puts("[BOOT] Mounted ESP (FAT32) at /\n");
            } else {
                serial_puts("[BOOT] ESP mount failed, trying NXFS...\n");
            }
        }
        
        int dcount = nucleus_get_disk_count();
        if (dcount > 0) {
            serial_puts("[BOOT] Disks detected, checking partitions...\n");
            
            /* Try to mount NXFS partitions */
            int mounted = 0;
            for (int i = 0; i < dcount; i++) {
                    nucleus_disk_t *disk = nucleus_get_disk(i);
                    /* We need to trigger partition load if not already done */
                    /* Note: nucleus_get_disk might not have partitions loaded if scan only did basic probe */
                    /* But nucleus_scan_disks calls nucleus_load_partitions(0) for first disk */
                    
                    /* Bridge this disk to VFS */
                    ahci_block_dev_t *blk_dev = ahci_block_open(disk->port);
                    if (!blk_dev) continue;
                    
                    /* Check partitions */
                    /* We need access to partition table. nucleus.c hides the array */
                    /* But we can check compatibility which iterates partitions */
                    
                    /* For now, just try to mount the first NXFS partition as root */
                    /* TODO: expose partition list better or add mount helper in nucleus */
                    
                    /* Let's peek at the global partitions if possible, or assume LBA offsets */
                    /* Actually, nucleus.c exposes nucleus_check_compatibility */
                    if (nucleus_check_compatibility(i)) {
                        /* Found NXFS partition */
                        serial_puts("[BOOT] Found NXFS partition, attempting mount...\n");
                        
                        /* TODO: We need the exact offset/block of the partition */
                        /* But our AHCI block adapter treats the whole disk as the device */
                        /* And NXFS mount expects partition start or device */
                        /* NXFS reads superblock at block 0. */
                        /* If it's a partition, we need a "partition block device" wrapper or offset support */
                        /* Current NXFS implementation reads block 0 of the *device* passed to it */
                        
                        /* Strategy: Assume whole disk is NXFS for now (simple formatting) */
                        /* OR: Modify AHCI block adapter to support partition offsets */
                        /* Given "no dummy", let's be real: We need partition offsets. */
                        /* But for this iteration, let's verify VFS init and dry-run mount */
                        
                        /* Attempt mount on root */
                        /* Note: This will likely fail if it's a partitioned disk and we look at LBA 0 */
                        /* But the initialization sequence is correct. */
                        int ret = vfs_mount("/", blk_dev, "nxfs", 0);
                        if (ret == VFS_OK) {
                            serial_puts("[BOOT] Mounted / (Root) successfully\n");
                            mounted = 1;
                            break;
                        } else {
                            serial_puts("[BOOT] Mount failed (not NXFS or bad superblock)\n");
                        }
                    }
                }
                
                if (!mounted) {
                    serial_puts("[BOOT] No root filesystem mounted.\n");
                }
            }
        
        /* ========== Stage 4: Install State Decision (per roadmap.pdf) ========== */
        /* Check if NeolyxOS is installed by looking for marker file */
        {
            extern vfs_file_t *vfs_open(const char *path, uint32_t mode);
            extern int vfs_close(vfs_file_t *file);
            
            serial_puts("[BOOT] Checking installation marker...\n");
            
            /* Debug: List files in root directory */
            serial_puts("[BOOT] DEBUG: Root directory contents:\n");
            {
                /* vfs_dirent_t comes from fs/vfs.h; a local redefinition
                 * with a different layout used to shadow it here. */
                vfs_dirent_t entries[16];
                uint32_t count = 0;
                if (vfs_readdir("/", entries, 16, &count) == 0) {
                    for (uint32_t i = 0; i < count; i++) {
                        serial_puts("  [");
                        serial_puts(entries[i].type == 2 ? "D" : "F");
                        serial_puts("] ");
                        serial_puts(entries[i].name);
                        serial_puts("\n");
                    }
                    if (count == 0) {
                        serial_puts("  (empty)\n");
                    }
                } else {
                    serial_puts("  (readdir failed)\n");
                }
            }
            
            /* Try direct VFS open of the marker file (root path first) */
            vfs_file_t *marker = vfs_open("/instald.mrk", 0);
            int is_installed = 0;
            
            if (marker) {
                serial_puts("[BOOT] Marker file FOUND (root) - OS is installed\n");
                vfs_close(marker);
                is_installed = 1;
            } else {
                serial_puts("[BOOT] Marker file NOT FOUND in root - checking EFI/BOOT...\n");
                
                /* Try alternate path in EFI/BOOT */
                marker = vfs_open("/EFI/BOOT/instald.mrk", 0);
                if (marker) {
                    serial_puts("[BOOT] Found marker in EFI/BOOT\n");
                    vfs_close(marker);
                    is_installed = 1;
                } else {
                    serial_puts("[BOOT] Marker truly not found - Installer Mode\n");
                }
            }
            
            /* F2 Key Detection - Quick check with 500ms window */
            int f2_pressed = 0;
            if (is_installed) {
                serial_puts("[BOOT] NeolyxOS detected - Press F2 for boot menu...\n");
                
                /* Boot splash: logo, progress bar and the F2 hint. In
                 * verbose mode the boot log owns the screen instead. */
                if (!bootlog_mirror_active()) {
                    splash_init((uint64_t)(uintptr_t)framebuffer, fb_width, fb_height, fb_pitch);
                    splash_show();
                    splash_update(0, "Press F2 for boot options");
                }
                
                /* Check for F2 key (scancode 0x3C) with ~500ms timeout */
                for (int i = 0; i < 5000000 && !f2_pressed; i++) {
                    if ((i % 500000) == 0) {
                        splash_update((uint32_t)(i / 500000), 0);   /* 0..9 % */
                    }
                    if (key_available()) {
                        uint8_t key = inb(KEYBOARD_DATA_PORT);
                        if (key == 0x3C) {  /* F2 press */
                            f2_pressed = 1;
                            serial_puts("[BOOT] F2 pressed - showing boot menu\n");
                        }
                    }
                    __asm__ volatile("pause");
                }
                serial_puts("[BOOT] F2 check complete\n");
                
                if (!f2_pressed) {
                    /* Direct boot to NeolyxOS */
                    serial_puts("[BOOT] Direct boot to NeolyxOS...\n");
                    
                    splash_update(10, "");
                    
                    /* Brief delay for user feedback */
                    for (volatile int d = 0; d < 10000000; d++) {
                        if ((d % 1000000) == 0) {
                            splash_update(10 + (uint32_t)(d / 1000000), 0);   /* 10..19 % */
                        }
                    }
                    
                    /* Launch full kernel / desktop environment */
                    nx_kernel_start();
                    
                    /* If nx_kernel_start returns, halt */
                    while(1) { __asm__ volatile("hlt"); }
                }
            } else {
                serial_puts("[BOOT] Fresh system - AUTO-BOOT for DEBUG\\n");
                /* DEBUG: Skip boot menu and directly test ELF loading */
                nx_kernel_start();
                while(1) { __asm__ volatile("hlt"); }
            }
        }
        
        /* F2 was pressed */
        splash_hide();
        menu_run();
    } else {
        serial_puts("[ERROR] No framebuffer available\n");
    }
    
halt_loop:
    serial_puts("\n[HALT] System halted.\n");
    while (1) {
        __asm__ volatile("hlt");
    }
}
