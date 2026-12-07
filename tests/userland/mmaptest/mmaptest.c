/*
 * NeolyxOS mmaptest - anonymous memory, mmap (11) / munmap (12)
 *
 * Spec: docs/kernel/proposals/beta-process-abi.md, section 5.
 * Uses the raw syscalls (no C library) so it tests only the kernel.
 *
 *   /apps/mmaptest           runs every check below and prints
 *                            "[MMAPTEST] RESULT: PASS" (or FAIL)
 *   /apps/mmaptest child     maps CHILD_MB, writes every page, exits
 *                            without munmap (the parent checks the memory
 *                            comes back when it exits)
 *   /apps/mmaptest rofault   maps a read-only page and writes to it; the
 *                            kernel must end it (it exits 7 if the write
 *                            went through)
 *
 * Checks:
 *   1. bad arguments are -EINVAL: hint != 0, flags other than MAP_ANON,
 *      prot 0 / write-only / execute, len 0; munmap of an unaligned
 *      address, len 0, or a range in the image, heap or stack;
 *   2. a 16 MiB read/write mapping: page aligned, above the heap reserve,
 *      zero-filled, holds data, and the caller's private pages
 *      (mem.stats self_bytes) grow by exactly 16 MiB;
 *   3. a read-only mapping reads zeros;
 *   4. a partial munmap of the middle 4 MiB returns exactly 4 MiB, leaves
 *      the head and tail intact, and the next 4 MiB mapping reuses the
 *      hole (first fit) with fresh zeroed pages; unmapping pages that are
 *      already gone succeeds;
 *   5. mapping 1 MiB at a time until -ENOMEM gives well over the 64 MiB
 *      brk limit (at least 128 MiB, the proposal's floor for small
 *      programs), every page touched;
 *   6. munmap of everything: self_bytes back to the start value exactly,
 *      free memory back (within a small allowance for kernel tables);
 *   7. a child that exits with CHILD_MB still mapped gives it all back;
 *   8. a write to a read-only mapping ends the process.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdint.h>
#include "../../../kernel/include/core/nx_abi.h"
#include "../../../kernel/include/core/nx_mem.h"
#include "../../../kernel/include/core/nx_file.h"

/* ============ Syscalls (numbers from kernel/include/core/syscall.h) ============ */

#define SYS_ABI_QUERY    0
#define SYS_EXIT         1
#define SYS_SLEEP        2
#define SYS_WAIT         9
#define SYS_BRK          10
#define SYS_MMAP         11
#define SYS_MUNMAP       12
#define SYS_SPAWN        13
#define SYS_DEBUG_PRINT  127
#define SYS_MEM_STATS    156

#define SPAWN_WAITABLE   0x1

#define E_NOMEM          12
#define E_INVAL          22

#define PAGE             4096ULL
#define MB               (1024ULL * 1024ULL)
#define CHILD_MB         64ULL
#define FILL_MAX         512        /* 1 MiB chunks; the area is far smaller */
#define FREE_SLACK       (512ULL * 1024ULL)   /* page tables, kernel stacks */

static inline int64_t sc1(int64_t n, int64_t a1) {
    int64_t r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a1) : "rcx", "r11", "memory");
    return r;
}
static inline int64_t sc2(int64_t n, int64_t a1, int64_t a2) {
    int64_t r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a1), "S"(a2) : "rcx", "r11", "memory");
    return r;
}
static inline int64_t sc3(int64_t n, int64_t a1, int64_t a2, int64_t a3) {
    int64_t r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a1), "S"(a2), "d"(a3)
                     : "rcx", "r11", "memory");
    return r;
}
static inline int64_t sc4(int64_t n, int64_t a1, int64_t a2, int64_t a3, int64_t a4) {
    int64_t r;
    register int64_t r10 __asm__("r10") = a4;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10)
                     : "rcx", "r11", "memory");
    return r;
}

static int64_t do_mmap(uint64_t hint, uint64_t len, uint64_t prot, uint64_t flags) {
    return sc4(SYS_MMAP, (int64_t)hint, (int64_t)len, (int64_t)prot, (int64_t)flags);
}
static int64_t map_rw(uint64_t len) {
    return do_mmap(0, len, NX_PROT_READ | NX_PROT_WRITE, NX_MAP_ANON);
}
static int64_t do_munmap(uint64_t addr, uint64_t len) {
    return sc2(SYS_MUNMAP, (int64_t)addr, (int64_t)len);
}

/* ============ Output (one bounded line at a time) ============ */

static char g_line[256];
static int g_len;
static int g_fail;

static void out_str(const char *s) {
    while (s && *s && g_len < (int)sizeof(g_line) - 1) g_line[g_len++] = *s++;
}

static void out_udec(uint64_t u) {
    char buf[21];
    int i = 20;
    buf[i] = '\0';
    if (u == 0) buf[--i] = '0';
    while (u > 0 && i > 0) { buf[--i] = (char)('0' + u % 10); u /= 10; }
    out_str(&buf[i]);
}

static void out_sdec(int64_t v) {
    if (v < 0) { out_str("-"); out_udec((uint64_t)(-(v + 1)) + 1); }
    else out_udec((uint64_t)v);
}

static void out_hex(uint64_t v) {
    static const char hex[] = "0123456789abcdef";
    char buf[19];
    buf[0] = '0';
    buf[1] = 'x';
    for (int i = 0; i < 16; i++) buf[2 + i] = hex[(v >> (60 - 4 * i)) & 0xF];
    buf[18] = '\0';
    out_str(buf);
}

static void flush(void) {
    g_line[g_len] = '\0';
    sc1(SYS_DEBUG_PRINT, (int64_t)g_line);
    g_len = 0;
}

static void say(const char *s) {
    out_str("[MMAPTEST] ");
    out_str(s);
    out_str("\n");
    flush();
}

/* One check: logs only failures (with the value seen) */
static void check(int ok, const char *what, int64_t seen) {
    if (ok) return;
    g_fail++;
    out_str("[MMAPTEST] ");
    out_str(what);
    out_str(": got ");
    out_sdec(seen);
    out_str(" (FAIL)\n");
    flush();
}

static _Noreturn void finish(int code) {
    sc1(SYS_EXIT, code);
    for (;;) { __asm__ volatile("pause"); }
}

static int str_eq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

/* ============ Memory counters ============ */

static int mem_stats(nx_mem_stats_t *st) {
    for (unsigned i = 0; i < sizeof(*st); i++) ((volatile char *)st)[i] = 0;
    int64_t rc = sc2(SYS_MEM_STATS, (int64_t)st, (int64_t)sizeof(*st));
    return (rc < 0 || st->size < NX_MEM_STATS_V1_SIZE) ? -1 : 0;
}

/* Writes a pattern on every page; 0 when every page reads back right */
static int touch(uint64_t addr, uint64_t len, uint64_t tag) {
    for (uint64_t off = 0; off < len; off += PAGE) {
        volatile uint64_t *p = (volatile uint64_t *)(addr + off);
        *p = tag ^ off;
        p[PAGE / 8 - 1] = ~(tag ^ off);
    }
    for (uint64_t off = 0; off < len; off += PAGE) {
        volatile uint64_t *p = (volatile uint64_t *)(addr + off);
        if (*p != (tag ^ off) || p[PAGE / 8 - 1] != ~(tag ^ off)) return -1;
    }
    return 0;
}

static int still(uint64_t addr, uint64_t len, uint64_t tag, uint64_t base_off) {
    for (uint64_t off = 0; off < len; off += PAGE) {
        volatile uint64_t *p = (volatile uint64_t *)(addr + off);
        if (*p != (tag ^ (base_off + off))) return -1;
    }
    return 0;
}

static int zeroed(uint64_t addr, uint64_t len) {
    for (uint64_t off = 0; off < len; off += 512) {
        if (*(volatile uint64_t *)(addr + off) != 0) return -1;
    }
    return 0;
}

/* ============ Children ============ */

static _Noreturn void run_child(void) {
    int64_t a = map_rw(CHILD_MB * MB);
    if (a < 0) {
        out_str("[MMAPTEST] child: mmap of 64 MiB refused ("); out_sdec(a); out_str(")\n");
        flush();
        finish(2);
    }
    if (touch((uint64_t)a, CHILD_MB * MB, 0xC0FFEE) != 0) finish(3);
    out_str("[MMAPTEST] child: 64 MiB mapped and written at "); out_hex((uint64_t)a);
    out_str(", exiting without munmap\n");
    flush();
    finish(0);
}

static _Noreturn void run_rofault(void) {
    int64_t a = do_mmap(0, PAGE, NX_PROT_READ, NX_MAP_ANON);
    if (a < 0) finish(2);
    say("rofault: writing to a read-only page (the kernel must end this process)");
    *(volatile uint64_t *)a = 1;
    finish(7);
}

static int64_t spawn_wait(const char *arg) {
    static const char *argv[3] = { "/apps/mmaptest", 0, 0 };
    argv[1] = arg;
    int64_t pid = sc3(SYS_SPAWN, (int64_t)"/apps/mmaptest", (int64_t)argv, SPAWN_WAITABLE);
    if (pid <= 0) return -1000 + pid;
    int status = -1;
    if (sc2(SYS_WAIT, pid, (int64_t)&status) < 0) return -2000;
    return status;
}

/* ============ Parent ============ */

static void test_args(void) {
    const uint64_t RW = NX_PROT_READ | NX_PROT_WRITE;
    check(do_mmap(0x8000000, PAGE, RW, NX_MAP_ANON) == -E_INVAL, "hint != 0", do_mmap(0x8000000, PAGE, RW, NX_MAP_ANON));
    check(do_mmap(0, PAGE, RW, 0) == -E_INVAL, "flags 0", do_mmap(0, PAGE, RW, 0));
    check(do_mmap(0, PAGE, RW, 0x3) == -E_INVAL, "flags ANON|other", do_mmap(0, PAGE, RW, 0x3));
    check(do_mmap(0, PAGE, 0, NX_MAP_ANON) == -E_INVAL, "prot 0", do_mmap(0, PAGE, 0, NX_MAP_ANON));
    check(do_mmap(0, PAGE, NX_PROT_WRITE, NX_MAP_ANON) == -E_INVAL, "prot write-only",
          do_mmap(0, PAGE, NX_PROT_WRITE, NX_MAP_ANON));
    check(do_mmap(0, PAGE, RW | 0x4, NX_MAP_ANON) == -E_INVAL, "prot exec",
          do_mmap(0, PAGE, RW | 0x4, NX_MAP_ANON));
    check(do_mmap(0, 0, RW, NX_MAP_ANON) == -E_INVAL, "len 0", do_mmap(0, 0, RW, NX_MAP_ANON));
    check(do_mmap(0, ~0ULL, RW, NX_MAP_ANON) == -E_INVAL, "len overflow", do_mmap(0, ~0ULL, RW, NX_MAP_ANON));
    check(do_mmap(0, 1ULL << 40, RW, NX_MAP_ANON) == -E_NOMEM, "len 1 TiB",
          do_mmap(0, 1ULL << 40, RW, NX_MAP_ANON));

    int64_t brk = sc1(SYS_BRK, 0);
    check(do_munmap(0x1000000, PAGE) == -E_INVAL, "munmap of the image", do_munmap(0x1000000, PAGE));
    check(brk > 0 && do_munmap(((uint64_t)brk + PAGE) & ~(PAGE - 1), PAGE) == -E_INVAL,
          "munmap in the heap reserve", brk);
    check(do_munmap(0x10000000ULL - 2 * PAGE, PAGE) == -E_INVAL, "munmap of the stack",
          do_munmap(0x10000000ULL - 2 * PAGE, PAGE));
    check(do_munmap(0x40000000ULL, PAGE) == -E_INVAL, "munmap outside the window",
          do_munmap(0x40000000ULL, PAGE));
}

static uint64_t g_fill[FILL_MAX];

void _start(long argc, char **argv) {
    if (argc > 1 && argv && str_eq(argv[1], "child")) run_child();
    if (argc > 1 && argv && str_eq(argv[1], "rofault")) run_rofault();

    say("anonymous memory test (mmap 11, munmap 12)");

    nx_mem_stats_t s0, st;
    if (mem_stats(&s0) != 0) {
        say("mem.stats not available (FAIL)");
        say("RESULT: FAIL");
        finish(1);
    }

    /* 1. Arguments */
    test_args();
    int64_t probe = map_rw(PAGE);
    if (probe == -38 /* ENOSYS */) {
        say("mmap is not registered in this kernel (FAIL)");
        say("RESULT: FAIL");
        finish(1);
    }
    check(probe > 0, "first mmap of one page", probe);
    if (probe > 0) check(do_munmap((uint64_t)probe, PAGE) == 0, "munmap of that page", 0);
    /* The area is set up now; a range in it that is not mapped is fine */
    if (probe > 0) check(do_munmap((uint64_t)probe, PAGE) == 0, "munmap of an unmapped page", 0);
    check(probe <= 0 || do_munmap((uint64_t)probe + 1, PAGE) == -E_INVAL, "munmap unaligned", 0);
    check(probe <= 0 || do_munmap((uint64_t)probe, 0) == -E_INVAL, "munmap len 0", 0);
    mem_stats(&s0);

    /* 2. 16 MiB read/write */
    const uint64_t BIG = 16 * MB;
    int64_t a = map_rw(BIG);
    check(a > 0 && ((uint64_t)a & (PAGE - 1)) == 0, "16 MiB mmap", a);
    int64_t brk = sc1(SYS_BRK, 0);
    check(a > 0 && (uint64_t)a >= (uint64_t)brk + 64 * MB, "mapping above the heap reserve", a);
    check(a > 0 && (uint64_t)a + BIG <= 0x10000000ULL, "mapping inside the user window", a);
    if (a <= 0) {
        say("RESULT: FAIL");
        finish(1);
    }
    uint64_t A = (uint64_t)a;
    mem_stats(&st);
    check(st.self_bytes == s0.self_bytes + BIG, "self_bytes after 16 MiB, KiB",
          (int64_t)((st.self_bytes - s0.self_bytes) / 1024));
    check(zeroed(A, BIG) == 0, "fresh mapping is zero-filled", 0);
    check(touch(A, BIG, 0x5EED) == 0, "16 MiB holds data", 0);

    /* 3. Read-only */
    int64_t ro = do_mmap(0, 2 * PAGE, NX_PROT_READ, NX_MAP_ANON);
    check(ro > 0 && (uint64_t)ro >= A + BIG, "read-only mmap placed after", ro);
    if (ro > 0) check(zeroed((uint64_t)ro, 2 * PAGE) == 0, "read-only mapping reads zeros", 0);

    /* 4. Partial unmap of the middle 4 MiB */
    const uint64_t HOLE = A + 6 * MB, HLEN = 4 * MB;
    mem_stats(&s0);
    check(do_munmap(HOLE, HLEN) == 0, "munmap of the middle 4 MiB", 0);
    mem_stats(&st);
    check(s0.self_bytes - st.self_bytes == HLEN, "pages returned by the partial munmap, KiB",
          (int64_t)((s0.self_bytes - st.self_bytes) / 1024));
    check(still(A, 6 * MB, 0x5EED, 0) == 0, "head intact after the partial munmap", 0);
    check(still(HOLE + HLEN, BIG - 10 * MB, 0x5EED, 10 * MB) == 0, "tail intact after the partial munmap", 0);
    check(do_munmap(HOLE, HLEN) == 0, "munmap of pages already gone", 0);
    int64_t h = map_rw(HLEN);
    check(h == (int64_t)HOLE, "next 4 MiB reuses the hole (first fit)", h);
    if (h > 0) check(zeroed((uint64_t)h, HLEN) == 0, "reused pages are zeroed", 0);

    /* 5. Fill the area 1 MiB at a time */
    int n = 0;
    int64_t last = 0;
    while (n < FILL_MAX) {
        last = map_rw(MB);
        if (last < 0) break;
        g_fill[n] = (uint64_t)last;
        if (touch((uint64_t)last, MB, (uint64_t)n) != 0) {
            check(0, "fill chunk holds data", n);
            break;
        }
        n++;
    }
    out_str("[MMAPTEST] filled "); out_udec((uint64_t)n);
    out_str(" MiB more before mmap returned "); out_sdec(last);
    out_str(" (plus 16 MiB + 8 KiB mapped before; brk alone allows 64 MiB)\n");
    flush();
    check(last == -E_NOMEM, "fill ends with -ENOMEM", last);
    check(n + 16 >= 128, "MiB mapped in total (want >= 128)", n + 16);
    int bad = 0;
    for (int i = 0; i < n; i++) bad += still(g_fill[i], MB, (uint64_t)i, 0) != 0;
    check(bad == 0, "fill chunks intact", bad);

    /* 6. Give everything back */
    for (int i = 0; i < n; i++) check(do_munmap(g_fill[i], MB) == 0, "munmap of a fill chunk", i);
    check(do_munmap(A, BIG) == 0, "munmap of the 16 MiB range", 0);
    if (ro > 0) check(do_munmap((uint64_t)ro, 2 * PAGE) == 0, "munmap of the read-only pages", 0);
    nx_mem_stats_t s1;
    mem_stats(&s1);
    /* s0 here was taken with 16 MiB + 8 KiB mapped; compare with that */
    check(s1.self_bytes + BIG + 2 * PAGE == s0.self_bytes, "self_bytes back to the start, KiB off",
          (int64_t)((int64_t)s0.self_bytes - (int64_t)(s1.self_bytes + BIG + 2 * PAGE)) / 1024);
    check(s1.free_bytes + FREE_SLACK >= s0.free_bytes + BIG, "free memory back, KiB short",
          (int64_t)((int64_t)(s0.free_bytes + BIG) - (int64_t)s1.free_bytes) / 1024);
    out_str("[MMAPTEST] after munmap of everything: free_kb="); out_udec(s1.free_bytes / 1024);
    out_str(" self_kb="); out_udec(s1.self_bytes / 1024);
    out_str("\n");
    flush();

    /* 7. A child exits with 64 MiB mapped */
    nx_mem_stats_t c0, c1;
    mem_stats(&c0);
    int64_t status = spawn_wait("child");
    check(status == 0, "child exit status", status);
    sc1(SYS_SLEEP, 200);
    mem_stats(&c1);
    check(c1.free_bytes + FREE_SLACK >= c0.free_bytes, "free memory back after the child, KiB short",
          (int64_t)((int64_t)c0.free_bytes - (int64_t)c1.free_bytes) / 1024);
    out_str("[MMAPTEST] child with 64 MiB mapped exited: free_kb before "); out_udec(c0.free_bytes / 1024);
    out_str(", after "); out_udec(c1.free_bytes / 1024);
    out_str("\n");
    flush();

    /* 8. Writing to a read-only mapping ends the process */
    status = spawn_wait("rofault");
    check(status != 0 && status != 7 && status > -1000, "rofault child must be ended by the kernel", status);

    if (g_fail) {
        out_str("[MMAPTEST] "); out_udec((uint64_t)g_fail); out_str(" check(s) failed\n");
        flush();
        say("RESULT: FAIL");
        finish(1);
    }
    say("RESULT: PASS");
    finish(0);
}
