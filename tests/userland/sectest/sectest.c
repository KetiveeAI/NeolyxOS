/*
 * NeolyxOS sectest - only system processes touch the screen and global input
 *
 * Spec: docs/desktop/proposals/display-security-and-protocol-1.1.md, Part A
 * (test plan: section A6). Runs as an ordinary app and checks that every way
 * to the screen, the cursor and the global input queue is closed to it.
 * Raw syscalls, no C library, so it tests only the kernel.
 *
 *   /apps/sectest               every check; "[SECTEST] RESULT: PASS" or FAIL
 *   /apps/sectest 0xADDR        the same, with the framebuffer address given
 *                               instead of read from the boot log file
 *   /apps/sectest write 0xADDR  child: writes one pixel at ADDR. The kernel
 *                               must end it; it exits 77 if the write worked
 *   /apps/sectest read 0xADDR   child: reads one pixel at ADDR, same rule
 *   /apps/sectest control       child: writes its own memory, exits 0
 *   /apps/sectest denied        child: checks that it is refused too, exits 0
 *
 * The kernel no longer tells an app where the framebuffer is, so the address
 * comes from the boot log the kernel saves at \EFI\NEOLYX\boot.log.
 *
 * Checks:
 *   1. abi.query reports NX_ABI_FLAG_DISPLAY_SECURE;
 *   2. fb.map, fb.flip, input.poll, input.register, cursor.set, nxgame.*
 *      and fb.flip_rects are -EPERM, once each with plain arguments;
 *   3. the same with bad arguments: the privilege check comes first;
 *   4. fb.info works, with base_addr 0 and the screen size filled in;
 *   5. spawn and spawn_ex refuse the kernel's PROC_FLAG_SYSTEM bit, and a
 *      child is refused like its parent;
 *   6. the framebuffer address is not accepted as a syscall buffer or as an
 *      mmap hint;
 *   7. children that write to or read the framebuffer end with a page fault
 *      (exit status 128 + 14), and a control child that does not exits 0;
 *   8. many refusals in a row stay -EPERM (the kernel log is rate-limited),
 *      and input.poll in a loop for 4 s never gets an event. The test script
 *      sends keys and mouse movement in that time; the desktop gets them.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdint.h>
#include "../../../kernel/include/core/nx_fb.h"
#include "../../../kernel/include/core/nx_file.h"
#include "../../../kernel/include/core/nx_proc.h"

/* ============ Syscalls (numbers from kernel/include/core/syscall.h) ============ */

#define SYS_ABI_QUERY       0
#define SYS_EXIT            1
#define SYS_SLEEP           2
#define SYS_TIME            3
#define SYS_GETPID          5
#define SYS_WAIT            9
#define SYS_MMAP            11
#define SYS_SPAWN           13
#define SYS_SPAWN_EX        17
#define SYS_OPEN            20
#define SYS_CLOSE           21
#define SYS_READ            22
#define SYS_NXGAME_FIRST    110
#define SYS_NXGAME_LAST     119
#define SYS_FB_MAP          120
#define SYS_FB_INFO         121
#define SYS_FB_FLIP         122
#define SYS_INPUT_POLL      123
#define SYS_INPUT_REGISTER  124
#define SYS_DEBUG_PRINT     127
#define SYS_CURSOR_SET      128
#define SYS_FB_FLIP_RECTS   148

#define SPAWN_WAITABLE      0x1
#define KERNEL_FLAG_SYSTEM  0x4         /* PROC_FLAG_SYSTEM, kernel-internal */

#define E_PERM              1
#define E_FAULT             14
#define E_INVAL             22

#define SELF                "/apps/sectest"
#define BOOT_LOG            "/EFI/NEOLYX/boot.log"
#define BOOT_LOG_SIZE       65536
#define FB_LINE             "[PAGING] Mapping framebuffer at 0x"

#define EXIT_REACHED_SCREEN 77          /* child: the access went through */
#define STATUS_PAGE_FAULT   (128 + 14)  /* kernel: ended by CPU exception 14 */
#define PAGE                4096ULL

typedef struct {            /* nx_abi_info_t */
    uint16_t major, minor, patch, flags;
    uint32_t syscall_count;
    uint32_t reserved[3];
} abi_info_t;

typedef struct {            /* fb_info_t */
    uint64_t base_addr;
    uint32_t width, height, pitch, bpp, format;
    uint64_t size;
} fb_info_t;

_Static_assert(sizeof(fb_info_t) == 40, "fb_info_t is 40 bytes");

static int64_t sc(int64_t n, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5) {
    int64_t r;
    register int64_t r10 __asm__("r10") = a4;
    register int64_t r8 __asm__("r8") = a5;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8)
                     : "rcx", "r11", "memory");
    return r;
}

/* ============ Output (one bounded line at a time) ============ */

static char g_line[200];
static int g_len;
static int g_failed;

static void out_str(const char *s) {
    while (s && *s && g_len < (int)sizeof(g_line) - 1) g_line[g_len++] = *s++;
}

static void out_dec(int64_t v) {
    char buf[22];
    int i = 21;
    int neg = v < 0;
    uint64_t u = neg ? (uint64_t)(-(v + 1)) + 1 : (uint64_t)v;
    buf[i] = '\0';
    if (u == 0) buf[--i] = '0';
    while (u > 0 && i > 1) { buf[--i] = (char)('0' + u % 10); u /= 10; }
    if (neg) buf[--i] = '-';
    out_str(&buf[i]);
}

static void flush(void) {
    g_line[g_len] = '\0';
    sc(SYS_DEBUG_PRINT, (int64_t)g_line, 0, 0, 0, 0);
    g_len = 0;
}

static void say(const char *s) {
    out_str("[SECTEST] ");
    out_str(s);
    out_str("\n");
    flush();
}

static void check(int ok, const char *what, int64_t got) {
    out_str(ok ? "[SECTEST] PASS " : "[SECTEST] FAIL ");
    out_str(what);
    out_str(" (got ");
    out_dec(got);
    out_str(")\n");
    flush();
    if (!ok) g_failed = 1;
}

static void finish(int code) {
    sc(SYS_EXIT, code, 0, 0, 0, 0);
    for (;;) __asm__ volatile("pause");
}

/* ============ Small helpers ============ */

static int str_eq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

/* Hex digits at s (no prefix) into *v; returns the number of digits, 0..16 */
static int parse_hex(const char *s, uint64_t *v) {
    int n = 0;
    uint64_t r = 0;
    for (; n < 16; n++) {
        char c = s[n];
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else break;
        r = (r << 4) | (uint64_t)d;
    }
    *v = r;
    return n;
}

/* "0x..." argument; 0 when it is not a usable address */
static uint64_t parse_addr(const char *s) {
    uint64_t v = 0;
    if (!s || s[0] != '0' || (s[1] != 'x' && s[1] != 'X')) return 0;
    int n = parse_hex(s + 2, &v);
    return (n > 0 && s[2 + n] == '\0') ? v : 0;
}

static void format_addr(uint64_t v, char out[19]) {
    static const char digits[] = "0123456789abcdef";
    out[0] = '0';
    out[1] = 'x';
    for (int i = 0; i < 16; i++) out[2 + i] = digits[(v >> (60 - 4 * i)) & 0xF];
    out[18] = '\0';
}

static uint32_t g_pixels[64];               /* too small for a flip on purpose */
static uint8_t g_events[16 * 4];            /* four input events */
static char g_log[BOOT_LOG_SIZE + 1];

/* The framebuffer address and size (KB) from the saved boot log; 0 if absent */
static uint64_t fb_addr_from_boot_log(uint64_t *kb) {
    int64_t fd = sc(SYS_OPEN, (int64_t)BOOT_LOG, NX_O_RDONLY, 0, 0, 0);
    if (fd < 0) {
        check(0, "open " BOOT_LOG, fd);
        return 0;
    }
    int64_t len = 0;
    while (len < BOOT_LOG_SIZE) {
        int64_t n = sc(SYS_READ, fd, (int64_t)(g_log + len), BOOT_LOG_SIZE - len, 0, 0);
        if (n <= 0) break;
        len += n;
    }
    sc(SYS_CLOSE, fd, 0, 0, 0, 0);
    g_log[len] = '\0';

    const char *want = FB_LINE;
    const int wn = (int)sizeof(FB_LINE) - 1;
    for (int64_t i = 0; i + wn + 18 < len; i++) {
        int k = 0;
        while (k < wn && g_log[i + k] == want[k]) k++;
        if (k < wn) continue;
        const char *p = &g_log[i + wn];
        uint64_t v = 0;
        int n = parse_hex(p, &v);
        p += n;
        if (n == 0 || p[0] != ' ' || p[1] != '(') return 0;
        *kb = 0;
        for (p += 2; *p >= '0' && *p <= '9'; p++) *kb = *kb * 10 + (uint64_t)(*p - '0');
        return v;
    }
    return 0;
}

/* Start this program as `SELF mode [arg]` and return its exit status,
 * or a value below -1000 when it could not be started or waited for */
static int64_t run_child(const char *mode, const char *arg) {
    const char *argv[4] = { SELF, mode, arg, 0 };
    int64_t pid = sc(SYS_SPAWN, (int64_t)SELF, (int64_t)argv, SPAWN_WAITABLE, 0, 0);
    if (pid <= 0) return -1000 + pid;
    int32_t status = -1;
    if (sc(SYS_WAIT, pid, (int64_t)&status, 0, 0, 0) < 0) return -2000;
    return status;
}

/* ============ Children ============ */

static void child_touch(const char *arg, int write) {
    uint64_t addr = parse_addr(arg);
    if (!addr) finish(2);
    volatile uint32_t *px = (volatile uint32_t *)addr;
    if (write) *px = 0x00FF00FFu;
    else (void)*px;
    say(write ? "child: the framebuffer write went through (FAIL)"
              : "child: the framebuffer read went through (FAIL)");
    finish(EXIT_REACHED_SCREEN);
}

static void child_control(void) {
    volatile uint32_t *px = g_pixels;
    *px = 0x00FF00FFu;
    finish(*px == 0x00FF00FFu ? 0 : 3);
}

static void child_denied(void) {
    int ok = sc(SYS_FB_MAP, 0, 0, 0, 0, 0) == -E_PERM &&
             sc(SYS_INPUT_POLL, (int64_t)g_events, 4, 0, 0, 0) == -E_PERM;
    finish(ok ? 0 : EXIT_REACHED_SCREEN);
}

/* ============ Parent ============ */

static void test_refused_calls(void) {
    static const char *const nxgame_names[SYS_NXGAME_LAST - SYS_NXGAME_FIRST + 1] = {
        "nxgame.create is -EPERM", "nxgame.destroy is -EPERM", "nxgame.start is -EPERM",
        "nxgame.stop is -EPERM", "nxgame.gpu_acquire is -EPERM", "nxgame.gpu_release is -EPERM",
        "nxgame.gpu_present is -EPERM", "nxgame.audio is -EPERM", "nxgame.input is -EPERM",
        "nxgame.get_buffer is -EPERM",
    };
    nx_fb_rect_t rect = { 0, 0, 8, 8 };
    int64_t r;

    /* One plain call each: the kernel log shows each refusal once */
    r = sc(SYS_FB_MAP, 0, 0, 0, 0, 0);
    check(r == -E_PERM, "fb.map is -EPERM", r);
    r = sc(SYS_FB_FLIP, 0, 0, 0, 0, 0);
    check(r == -E_PERM, "fb.flip is -EPERM", r);
    r = sc(SYS_INPUT_POLL, (int64_t)g_events, 4, 0, 0, 0);
    check(r == -E_PERM, "input.poll is -EPERM", r);
    r = sc(SYS_INPUT_REGISTER, 1, 0, 0, 0, 0);
    check(r == -E_PERM, "input.register is -EPERM", r);
    r = sc(SYS_CURSOR_SET, 0, 0, 1, 0, 0);
    check(r == -E_PERM, "cursor.set is -EPERM", r);
    r = sc(SYS_FB_FLIP_RECTS, (int64_t)g_pixels, (int64_t)&rect, 1, 0, 0);
    check(r == -E_PERM, "fb.flip_rects is -EPERM", r);
    for (int n = SYS_NXGAME_FIRST; n <= SYS_NXGAME_LAST; n++) {
        r = sc(n, 0, 0, 0, 0, 0);
        check(r == -E_PERM, nxgame_names[n - SYS_NXGAME_FIRST], r);
    }

    /* Bad arguments: still -EPERM, so an app learns nothing from errors */
    const int64_t bad = (int64_t)0xFFFF800000000000ULL;
    r = sc(SYS_FB_MAP, bad, 0, 0, 0, 0);
    check(r == -E_PERM, "fb.map with a kernel pointer is -EPERM (privilege first)", r);
    r = sc(SYS_FB_FLIP, bad, 0, 0, 0, 0);
    check(r == -E_PERM, "fb.flip with a kernel pointer is -EPERM (privilege first)", r);
    r = sc(SYS_INPUT_POLL, bad, 4, 0, 0, 0);
    check(r == -E_PERM, "input.poll with a kernel pointer is -EPERM (privilege first)", r);
    r = sc(SYS_INPUT_POLL, 0, 0, 0, 0, 0);
    check(r == -E_PERM, "input.poll for 0 events is -EPERM (privilege first)", r);
    r = sc(SYS_NXGAME_LAST, 99, bad, 0, 0, 0);
    check(r == -E_PERM, "nxgame.get_buffer with a bad handle is -EPERM (privilege first)", r);
    r = sc(SYS_FB_FLIP_RECTS, bad, bad, 0, 0, 0);
    check(r == -E_PERM, "fb.flip_rects with bad pointers is -EPERM (privilege first)", r);
}

static void test_fb_info(fb_info_t *info) {
    uint8_t *b = (uint8_t *)info;
    for (unsigned i = 0; i < sizeof(*info); i++) b[i] = 0xA5;
    int64_t r = sc(SYS_FB_INFO, (int64_t)info, 0, 0, 0, 0);
    check(r == 0, "fb.info is allowed", r);
    check(info->base_addr == 0, "fb.info base_addr is 0", (int64_t)info->base_addr);
    check(info->width > 0 && info->height > 0 && info->bpp == 32 && info->pitch >= info->width * 4,
          "fb.info still gives the screen size (width)", info->width);
    r = sc(SYS_FB_INFO, 0, 0, 0, 0, 0);
    check(r == -E_FAULT, "fb.info with a NULL pointer is -EFAULT", r);
}

static void test_privilege_gain(void) {
    const char *argv[3] = { SELF, "denied", 0 };
    int64_t r = sc(SYS_SPAWN, (int64_t)SELF, (int64_t)argv, SPAWN_WAITABLE | KERNEL_FLAG_SYSTEM, 0, 0);
    check(r == -E_INVAL, "spawn refuses the PROC_FLAG_SYSTEM bit", r);

    nx_spawn_args_t a;
    uint8_t *b = (uint8_t *)&a;
    for (unsigned i = 0; i < sizeof(a); i++) b[i] = 0;
    a.size = sizeof(a);
    a.path = (uint64_t)SELF;
    a.argv = (uint64_t)argv;
    /* 0x4 is NX_SPAWN_LOG_STDIO here: accepted, and must not mean "system" */
    a.flags = NX_SPAWN_WAITABLE | KERNEL_FLAG_SYSTEM;
    r = sc(SYS_SPAWN_EX, (int64_t)&a, 0, 0, 0, 0);
    int32_t status = -1;
    if (r > 0 && sc(SYS_WAIT, r, (int64_t)&status, 0, 0, 0) < 0) status = -2;
    check(r > 0 && status == 0, "a spawn_ex child with flag 0x4 is still refused (exit status)",
          r > 0 ? status : r);
    a.flags = ~(uint32_t)NX_SPAWN_FLAGS_ALL;
    r = sc(SYS_SPAWN_EX, (int64_t)&a, 0, 0, 0, 0);
    check(r == -E_INVAL, "spawn_ex refuses unknown flag bits", r);

    r = run_child("denied", 0);
    check(r == 0, "a spawned child is refused too (exit status)", r);
}

static void test_framebuffer_memory(uint64_t fb, uint64_t fb_size) {
    char addr[19];
    int64_t r;

    r = sc(SYS_ABI_QUERY, (int64_t)fb, 0, 0, 0, 0);
    check(r == -E_FAULT, "the framebuffer is not a valid syscall buffer (-EFAULT)", r);
    r = sc(SYS_MMAP, (int64_t)fb, (int64_t)PAGE, NX_PROT_READ | NX_PROT_WRITE, NX_MAP_ANON, 0);
    check(r == -E_INVAL, "mmap at the framebuffer address is -EINVAL", r);

    r = run_child("control", 0);
    check(r == 0, "control child writes its own memory and exits 0", r);
    format_addr(fb, addr);
    r = run_child("write", addr);
    check(r == STATUS_PAGE_FAULT, "child writing the first pixel ends with a page fault (142)", r);
    r = run_child("read", addr);
    check(r == STATUS_PAGE_FAULT, "child reading the first pixel ends with a page fault (142)", r);
    format_addr(fb + fb_size - 4, addr);
    r = run_child("write", addr);
    check(r == STATUS_PAGE_FAULT, "child writing the last pixel ends with a page fault (142)", r);
}

static void test_flood_and_input(void) {
    int ok = 1;
    for (int i = 0; i < 1000; i++) if (sc(SYS_FB_MAP, 0, 0, 0, 0, 0) != -E_PERM) ok = 0;
    check(ok, "1000 more refused calls all give -EPERM", ok);

    for (unsigned i = 0; i < sizeof(g_events); i++) g_events[i] = 0xA5;
    say("polling for input: move the mouse and press keys now");
    ok = 1;
    int64_t t0 = sc(SYS_TIME, 0, 0, 0, 0, 0);
    while (sc(SYS_TIME, 0, 0, 0, 0, 0) - t0 < 4000) {
        if (sc(SYS_INPUT_POLL, (int64_t)g_events, 4, 0, 0, 0) != -E_PERM) ok = 0;
        sc(SYS_SLEEP, 5, 0, 0, 0, 0);
    }
    for (unsigned i = 0; i < sizeof(g_events); i++) if (g_events[i] != 0xA5) ok = 0;
    check(ok, "input.poll for 4 s gives -EPERM and never writes an event", ok);
}

void _start(long argc, char **argv) {
    uint64_t fb = 0;
    if (argc > 1 && argv) {
        const char *arg = argc > 2 ? argv[2] : 0;
        if (str_eq(argv[1], "write")) child_touch(arg, 1);
        if (str_eq(argv[1], "read")) child_touch(arg, 0);
        if (str_eq(argv[1], "control")) child_control();
        if (str_eq(argv[1], "denied")) child_denied();
        fb = parse_addr(argv[1]);
        if (!fb) {
            say("usage: sectest [0xADDR] (FAIL)");
            finish(2);
        }
    }

    out_str("[SECTEST] PID ");
    out_dec(sc(SYS_GETPID, 0, 0, 0, 0, 0));
    out_str(" started (ordinary app)\n");
    flush();

    abi_info_t abi;
    int64_t r = sc(SYS_ABI_QUERY, (int64_t)&abi, 0, 0, 0, 0);
    check(r == 0 && (abi.flags & NX_ABI_FLAG_DISPLAY_SECURE),
          "abi.query reports NX_ABI_FLAG_DISPLAY_SECURE (flags)", r == 0 ? abi.flags : r);

    test_refused_calls();

    fb_info_t info;
    test_fb_info(&info);
    uint64_t size = (uint64_t)info.pitch * info.height;

    test_privilege_gain();

    if (!fb) {
        uint64_t kb = 0;
        fb = fb_addr_from_boot_log(&kb);
        check(fb != 0, "the boot log gives the framebuffer address (size in KB)", (int64_t)kb);
        /* Same size as fb.info: the line describes this screen */
        if (fb) check(kb == size / 1024, "its size matches fb.info (KB)", (int64_t)(size / 1024));
    }
    if (fb && size >= 4) test_framebuffer_memory(fb, size);
    else check(0, "framebuffer address known", 0);

    test_flood_and_input();

    say(g_failed ? "RESULT: FAIL" : "RESULT: PASS");
    finish(g_failed ? 1 : 0);
}
