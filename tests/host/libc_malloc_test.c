/*
 * nxlibc host test: the allocator (malloc, free, calloc, realloc,
 * aligned_alloc), its consistency checker, trimming and out-of-memory
 * behaviour, and large blocks served by mmap (with the shim's mmap on:
 * NXC_TEST_FILEIO=1 or NXC_TEST_MMAP=1) or by brk alone (mmap off, as on
 * kernels before S3). Run with "--double-free", "--bad-free" or
 * "--double-free-big" it must abort (exit status 134); libc.mk checks
 * that.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <nx/libc.h>
#include "libc_test.h"

/* Shim and allocator test hooks (libc_host_sys.c, stdlib/malloc.c) */
extern int __host_mmap_on(void);
extern uint64_t __host_mmap_pages(void);
extern uint64_t __host_mmap_area_pages(void);
extern size_t __nxc_malloc_mapped(size_t *bytes);

#define BIG ((size_t)256 * 1024)        /* malloc.c MMAP_THRESHOLD */

static uint64_t g_seed = 0x243F6A8885A308D3ull;
static uint64_t rnd(void) {
    g_seed ^= g_seed >> 12;
    g_seed ^= g_seed << 25;
    g_seed ^= g_seed >> 27;
    return g_seed * 0x2545F4914F6CDD1Dull;
}

static void fill(unsigned char *p, size_t n, unsigned char tag) {
    for (size_t i = 0; i < n; i++) p[i] = (unsigned char)(tag + i * 7);
}
static int verify(const unsigned char *p, size_t n, unsigned char tag) {
    for (size_t i = 0; i < n; i++) if (p[i] != (unsigned char)(tag + i * 7)) return 0;
    return 1;
}

static void test_basic(void) {
    void *p = malloc(0);
    CHECK(p != NULL);
    free(p);
    free(NULL);
    p = malloc(1);
    CHECK(p != NULL && ((uintptr_t)p & 15) == 0);
    free(p);

    unsigned char *c = calloc(100, 7);
    CHECK(c != NULL);
    int zero = 1;
    for (int i = 0; i < 700; i++) if (c[i]) zero = 0;
    CHECK(zero);
    free(c);

    errno = 0;
    CHECK(calloc(SIZE_MAX / 2, 4) == NULL && errno == ENOMEM);
    errno = 0;
    CHECK(malloc(SIZE_MAX - 8) == NULL && errno == ENOMEM);
    errno = 0;
    CHECK(malloc((size_t)1 << 40) == NULL && errno == ENOMEM);

    for (size_t al = 16; al <= 65536; al <<= 1) {
        void *a = aligned_alloc(al, al * 3);
        CHECK(a != NULL && ((uintptr_t)a & (al - 1)) == 0);
        if (a) memset(a, 0x5A, al * 3);
        free(a);
    }
    errno = 0;
    CHECK(aligned_alloc(24, 48) == NULL && errno == EINVAL);
    CHECK(nxc_heap_check() == 0);
}

static void test_realloc(void) {
    unsigned char *p = realloc(NULL, 10);
    CHECK(p != NULL);
    fill(p, 10, 1);
    for (size_t n = 10; n < 300000; n = n * 3 + 1) {
        unsigned char *q = realloc(p, n * 3 + 1);
        CHECK(q != NULL);
        if (!q) return;
        CHECK(verify(q, n, 1));
        fill(q, n * 3 + 1, 1);
        p = q;
    }
    unsigned char *q = realloc(p, 5);    /* shrink keeps the prefix */
    CHECK(q != NULL && verify(q, 5, 1));
    p = q;
    /* realloc(p, 0) returns a minimal block and does not free p */
    q = realloc(p, 0);
    CHECK(q != NULL);
    free(q);
    errno = 0;
    p = malloc(64);
    q = realloc(p, SIZE_MAX - 4);
    CHECK(q == NULL && errno == ENOMEM);
    free(p);                             /* still owned after a failed realloc */
    CHECK(nxc_heap_check() == 0);
}

#define SLOTS 2048
static unsigned char *g_ptr[SLOTS];
static size_t g_len[SLOTS];

static size_t pick_size(void) {
    uint64_t r = rnd();
    switch (r & 7) {
    case 0: return (size_t)(r >> 32) % 8;
    case 1: case 2: case 3: return (size_t)(r >> 32) % 256;
    case 4: case 5: return (size_t)(r >> 32) % 4096;
    case 6: return (size_t)(r >> 32) % 65536;
    default: return (size_t)(r >> 32) % (1u << 18);
    }
}

static void test_stress(void) {
    int bad_data = 0, bad_check = 0, oom = 0;
    for (int iter = 0; iter < 200000; iter++) {
        int i = (int)(rnd() % SLOTS);
        unsigned char tag = (unsigned char)i;
        if (g_ptr[i]) {
            if (!verify(g_ptr[i], g_len[i], tag)) bad_data++;
            if (rnd() & 1) {
                free(g_ptr[i]);
                g_ptr[i] = NULL;
                g_len[i] = 0;
            } else {
                size_t n = pick_size();
                unsigned char *q = realloc(g_ptr[i], n);
                if (!q) { oom++; continue; }
                size_t keep = n < g_len[i] ? n : g_len[i];
                if (!verify(q, keep, tag)) bad_data++;
                fill(q, n, tag);
                g_ptr[i] = q;
                g_len[i] = n;
            }
        } else {
            size_t n = pick_size();
            unsigned char *p = (rnd() & 3) ? malloc(n) : calloc(1, n);
            if (!p) { oom++; continue; }
            fill(p, n, tag);
            g_ptr[i] = p;
            g_len[i] = n;
        }
        if ((iter % 10000) == 0 && nxc_heap_check() != 0) bad_check++;
    }
    CHECK_INT(bad_data, 0);
    CHECK_INT(bad_check, 0);
    CHECK_INT(oom, 0);

    nxc_heap_stats_t st;
    CHECK(nxc_heap_stats(&st) == 0);
    for (int i = 0; i < SLOTS; i++) {
        if (g_ptr[i] && !verify(g_ptr[i], g_len[i], (unsigned char)i)) bad_data++;
        free(g_ptr[i]);
        g_ptr[i] = NULL;
    }
    CHECK_INT(bad_data, 0);
    CHECK(nxc_heap_check() == 0);
    CHECK(nxc_heap_stats(&st) == 0);
    CHECK_INT(st.used_blocks, 0);
    /* everything freed: at most the kept tail stays mapped */
    CHECK(st.heap_bytes <= 256 * 1024);
    printf("  stress: peak heap %zu KB, now %zu KB\n", st.peak_heap_bytes / 1024, st.heap_bytes / 1024);
}

static size_t mapped_blocks(void) { return __nxc_malloc_mapped(NULL); }

static void test_mapped(void) {
    int on = __host_mmap_on();
    printf("  mapped blocks: mmap %s, area %llu KB\n", on ? "on" : "off",
           (unsigned long long)(__host_mmap_area_pages() * 4));
    CHECK_INT(mapped_blocks(), 0);
    CHECK(__host_mmap_pages() == 0);

    /* Below the threshold: always the brk heap */
    void *s = malloc(BIG - 1);
    CHECK(s != NULL);
    CHECK_INT(mapped_blocks(), 0);
    free(s);

    /* At the threshold: its own mapping (when the kernel has mmap) */
    unsigned char *p = malloc(BIG);
    CHECK(p != NULL && ((uintptr_t)p & 15) == 0);
    CHECK_INT(mapped_blocks(), on ? 1 : 0);
    if (on) CHECK(__host_mmap_pages() == (BIG + 64 + 4095) / 4096);
    fill(p, BIG, 3);
    CHECK(nxc_heap_check() == 0);

    /* calloc: zero-filled either way */
    unsigned char *z = calloc(4, 1 << 20);
    CHECK(z != NULL);
    int zero = 1;
    for (size_t i = 0; z && i < (4u << 20); i += 4093) if (z[i]) zero = 0;
    CHECK(zero && z[(4u << 20) - 1] == 0);
    CHECK_INT(mapped_blocks(), on ? 2 : 0);
    free(z);
    CHECK_INT(mapped_blocks(), on ? 1 : 0);

    /* realloc mapped -> bigger mapped keeps the data */
    unsigned char *q = realloc(p, 3u << 20);
    CHECK(q != NULL && verify(q, BIG, 3));
    if (q) p = q;
    fill(p, 3u << 20, 4);
    CHECK_INT(mapped_blocks(), on ? 1 : 0);

    /* realloc mapped -> smaller but still large: in place, pages returned */
    uint64_t before = __host_mmap_pages();
    q = realloc(p, 1u << 20);
    CHECK(q != NULL && verify(q, 1u << 20, 4));
    if (on) {
        CHECK(q == p);
        CHECK(__host_mmap_pages() < before);
        CHECK(__host_mmap_pages() == ((1u << 20) + 64 + 4095) / 4096);
    }
    if (q) p = q;

    /* realloc mapped -> small: moves to the brk heap, mapping gone */
    q = realloc(p, 1000);
    CHECK(q != NULL && verify(q, 1000, 4));
    CHECK_INT(mapped_blocks(), 0);
    CHECK(__host_mmap_pages() == 0);
    if (q) p = q;

    /* realloc brk -> large: moves to a mapping */
    q = realloc(p, 2u << 20);
    CHECK(q != NULL && verify(q, 1000, 4));
    CHECK_INT(mapped_blocks(), on ? 1 : 0);
    free(q);
    CHECK_INT(mapped_blocks(), 0);
    CHECK(__host_mmap_pages() == 0);

    /* aligned_alloc of large blocks */
    for (size_t al = 32; al <= 65536; al <<= 1) {
        unsigned char *a = aligned_alloc(al, BIG * 2);
        CHECK(a != NULL && ((uintptr_t)a & (al - 1)) == 0);
        if (a) {
            memset(a, 0x77, BIG * 2);
            CHECK(nxc_heap_check() == 0);
            free(a);
        }
    }
    CHECK_INT(mapped_blocks(), 0);

    /* Many live mappings freed out of order: everything comes back */
    static void *m[64];
    for (int i = 0; i < 64; i++) {
        m[i] = malloc(BIG + (size_t)i * 5000);
        CHECK(m[i] != NULL);
        if (m[i]) fill(m[i], BIG, (unsigned char)i);
    }
    /* A small area (NXC_TEST_MMAP_MB) fills up: the rest fall back to brk */
    if (!on) CHECK_INT(mapped_blocks(), 0);
    else if (__host_mmap_area_pages() >= 16384) CHECK_INT(mapped_blocks(), 64);
    else CHECK(mapped_blocks() > 0 && mapped_blocks() < 64);
    CHECK(nxc_heap_check() == 0);
    for (int i = 0; i < 64; i += 2) { free(m[i]); m[i] = NULL; }
    CHECK(nxc_heap_check() == 0);
    int bad = 0;
    for (int i = 1; i < 64; i += 2) if (!verify(m[i], BIG, (unsigned char)i)) bad++;
    CHECK_INT(bad, 0);
    for (int i = 63; i >= 0; i--) free(m[i]);
    CHECK_INT(mapped_blocks(), 0);
    CHECK(__host_mmap_pages() == 0);
    CHECK(nxc_heap_check() == 0);
}

static void test_out_of_memory(void) {
    /* fill memory with 1 MB blocks, then give it all back. Without mmap
     * the 64 MB brk reserve is the limit; with it, the mmap area adds to
     * it (the point of S3/S4: big programs are not capped at 64 MB). */
    static void *blocks[1200];
    int n = 0;
    int on = __host_mmap_on();
    errno = 0;
    while (n < 1200) {
        void *p = malloc(1 << 20);
        if (!p) break;
        memset(p, 0xEE, 1 << 20);
        blocks[n++] = p;
    }
    int area_mb = (int)(__host_mmap_area_pages() / 256);
    printf("  out of memory after %d MB (mmap %s, area %d MB)\n", n, on ? "on" : "off", area_mb);
    if (on) {
        /* brk 64 MB (minus slack) plus nearly the whole area */
        CHECK(n > 60 + area_mb - area_mb / 16 - 2 && n <= 64 + area_mb);
    } else {
        CHECK(n > 32 && n <= 64);
    }
    CHECK_INT(errno, ENOMEM);
    CHECK(nxc_heap_check() == 0);
    for (int i = 0; i < n; i++) free(blocks[i]);
    CHECK(nxc_heap_check() == 0);
    CHECK_INT(mapped_blocks(), 0);
    CHECK(__host_mmap_pages() == 0);
    void *p = malloc(16 << 20);
    CHECK(p != NULL);
    free(p);
    nxc_heap_trim();
    nxc_heap_stats_t st;
    nxc_heap_stats(&st);
    CHECK(st.heap_bytes <= 256 * 1024);
}

static void test_stats_errors(void) {
    errno = 0;
    CHECK(nxc_heap_stats(NULL) == -1 && errno == EINVAL);
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--double-free") == 0) {
        void *p = malloc(32);
        free(p);
        free(p);
        printf("double free was not caught\n");
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "--double-free-big") == 0) {
        void *p = malloc(1 << 20);
        free(p);
        free(p);
        printf("double free of a large block was not caught\n");
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "--bad-free") == 0) {
        char *p = malloc(64);
        free(p + 16);
        printf("bad free was not caught\n");
        return 0;
    }
    test_basic();
    test_realloc();
    test_mapped();
    test_stress();
    test_out_of_memory();
    test_stats_errors();
    return t_finish("libc_malloc");
}
