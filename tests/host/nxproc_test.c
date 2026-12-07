/*
 * Host test: NXProc, the Task Manager's process and memory client
 * (desktop/lib/nxproc.c), against a fake kernel.
 *
 * Built with the real-kernel backend (NX_HOST_PREVIEW for the syscall
 * dispatcher, NXPROC_NO_DEMO so the demo data is compiled out); the fake
 * kernel below answers info (50), mem.stats (156), getpid and getppid.
 *
 *   gcc -std=c11 -O1 -Wall -Wextra -DNX_HOST_PREVIEW -DNXPROC_NO_DEMO \
 *       -Idesktop/include -Ikernel/include -Ikernel/include/core -Ikernel/include/drivers \
 *       tests/host/nxproc_test.c desktop/lib/nxproc.c
 *
 * Checks:
 *   - nxproc_mem_detail_apply accepts consistent mem.stats figures and
 *     refuses impossible ones (free above total, parts above what is in
 *     use, the caller larger than all apps, unknown level, sums that wrap);
 *   - nxproc_sys_stats reports memory, uptime and the breakdown, still
 *     reports memory when mem.stats is missing or inconsistent, and fails
 *     cleanly when info fails;
 *   - the process list and End Process say "unsupported" (this kernel has
 *     no proc.list / proc.kill), and End Process refuses pid 0 and the
 *     caller before any syscall.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "nxproc.h"
#include "nxsyscall.h"

static int g_checks, g_failed;

#define CHECK(cond) do {                                                      \
    g_checks++;                                                               \
    if (!(cond)) { g_failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

/* ---- fake kernel ---- */

typedef struct {
    char     os_name[32], os_version[32], arch[16];
    uint64_t uptime_ms, total_memory, free_memory;
    uint32_t num_cpus, num_processes;
} fake_sysinfo_t;

typedef struct {
    uint32_t size, version, level, reserved;
    uint64_t total_bytes, free_bytes, reserve_bytes, user_bytes;
    uint64_t shm_bytes, kheap_bytes, refusals, self_bytes;
} fake_memstats_t;

#define MB (1024ull * 1024ull)

static int64_t         g_info_rc;
static fake_sysinfo_t  g_info;
static int64_t         g_mem_rc;
static fake_memstats_t g_mem;
static int             g_calls[200];

int64_t nx_host_syscall(int64_t num, int64_t a1, int64_t a2, int64_t a3) {
    (void)a3;
    if (num >= 0 && num < 200) g_calls[num]++;
    switch (num) {
    case 5:  return 42;          /* getpid */
    case 6:  return 1;           /* getppid */
    case 50:
        if (g_info_rc == 0) memcpy((void *)(uintptr_t)a1, &g_info, sizeof(g_info));
        return g_info_rc;
    case 156:
        if (a2 < (int64_t)sizeof(fake_memstats_t)) return -22;
        if (g_mem_rc == 0) memcpy((void *)(uintptr_t)a1, &g_mem, sizeof(g_mem));
        return g_mem_rc;
    case 127: return 0;          /* debug.print */
    default: return -38;         /* ENOSYS */
    }
}

int64_t nx_host_syscall4(int64_t num, int64_t a1, int64_t a2, int64_t a3, int64_t a4) {
    (void)a4;
    return nx_host_syscall(num, a1, a2, a3);
}

static void kernel_reset(void) {
    memset(&g_info, 0, sizeof(g_info));
    g_info_rc = 0;
    g_info.uptime_ms = 90500;
    g_info.total_memory = 1024 * MB;
    g_info.free_memory = 700 * MB;
    g_info.num_cpus = 2;
    memset(&g_mem, 0, sizeof(g_mem));
    g_mem_rc = 0;
    g_mem.size = sizeof(g_mem);
    g_mem.version = 1;
    g_mem.level = 0;
    g_mem.total_bytes = 1024 * MB;
    g_mem.free_bytes = 700 * MB;
    g_mem.reserve_bytes = 16 * MB;
    g_mem.user_bytes = 200 * MB;
    g_mem.shm_bytes = 60 * MB;
    g_mem.kheap_bytes = 40 * MB;
    g_mem.self_bytes = 3 * MB;
    memset(g_calls, 0, sizeof(g_calls));
}

/* ---- tests ---- */

static nxproc_mem_raw_t good_raw(void) {
    nxproc_mem_raw_t r;
    memset(&r, 0, sizeof(r));
    r.level = NXPROC_MEM_NORMAL;
    r.total = 1024 * MB; r.free = 700 * MB; r.reserve = 16 * MB;
    r.user = 200 * MB; r.shm = 60 * MB; r.kheap = 40 * MB; r.self = 3 * MB;
    return r;
}

static void test_mem_detail(void) {
    printf("mem_detail_apply\n");
    nxproc_sys_stats_t s;
    nxproc_mem_raw_t r = good_raw();

    memset(&s, 0, sizeof(s));
    CHECK(nxproc_mem_detail_apply(&r, &s) == NXPROC_OK);
    CHECK(s.valid & NXPROC_SYS_MEM_DETAIL);
    CHECK(s.mem_apps == 200 * MB && s.mem_shared == 60 * MB && s.mem_kernel == 40 * MB);
    CHECK(s.mem_reserve == 16 * MB && s.mem_self == 3 * MB && s.mem_level == NXPROC_MEM_NORMAL);

    /* parts exactly filling what is in use are fine */
    r = good_raw(); r.user = 224 * MB;
    memset(&s, 0, sizeof(s));
    CHECK(nxproc_mem_detail_apply(&r, &s) == NXPROC_OK);

    struct { const char *what; nxproc_mem_raw_t r; } bad[8];
    int n = 0;
    bad[n].what = "free above total"; bad[n].r = good_raw(); bad[n].r.free = 2048 * MB; n++;
    bad[n].what = "total zero";       bad[n].r = good_raw(); bad[n].r.total = 0; bad[n].r.free = 0; n++;
    bad[n].what = "parts above used"; bad[n].r = good_raw(); bad[n].r.user = 300 * MB; n++;
    bad[n].what = "self above apps";  bad[n].r = good_raw(); bad[n].r.self = 201 * MB; n++;
    bad[n].what = "unknown level";    bad[n].r = good_raw(); bad[n].r.level = 3; n++;
    bad[n].what = "reserve above total"; bad[n].r = good_raw(); bad[n].r.reserve = 2048 * MB; n++;
    bad[n].what = "sum wraps";        bad[n].r = good_raw(); bad[n].r.user = ~0ull - 10; n++;
    bad[n].what = "one part huge";    bad[n].r = good_raw(); bad[n].r.shm = ~0ull; n++;
    for (int i = 0; i < n; i++) {
        memset(&s, 0, sizeof(s));
        s.mem_apps = 12345;
        int rc = nxproc_mem_detail_apply(&bad[i].r, &s);
        if (rc != NXPROC_ERR_KERNEL || (s.valid & NXPROC_SYS_MEM_DETAIL) || s.mem_apps != 12345)
            printf("  (case: %s)\n", bad[i].what);
        CHECK(rc == NXPROC_ERR_KERNEL);
        CHECK(!(s.valid & NXPROC_SYS_MEM_DETAIL));
        CHECK(s.mem_apps == 12345);             /* out left unchanged */
    }
    CHECK(nxproc_mem_detail_apply(NULL, &s) == NXPROC_ERR_INVALID_ARG);
    CHECK(nxproc_mem_detail_apply(&r, NULL) == NXPROC_ERR_INVALID_ARG);
    CHECK(strcmp(nxproc_mem_level_name(NXPROC_MEM_CRITICAL), "Critical") == 0);
    CHECK(strcmp(nxproc_mem_level_name(99), "Unknown") == 0);
}

static void test_sys_stats(void) {
    printf("sys_stats against the fake kernel\n");
    nxproc_sampler_t smp;
    nxproc_sys_stats_t s;
    CHECK(nxproc_sampler_init(&smp) == NXPROC_OK);

    kernel_reset();
    CHECK(nxproc_sys_stats(&smp, &s) == NXPROC_OK);
    CHECK((s.valid & (NXPROC_SYS_MEMORY | NXPROC_SYS_UPTIME | NXPROC_SYS_MEM_DETAIL)) ==
          (NXPROC_SYS_MEMORY | NXPROC_SYS_UPTIME | NXPROC_SYS_MEM_DETAIL));
    CHECK(!(s.valid & NXPROC_SYS_CPU) && !(s.valid & NXPROC_SYS_PROCS));
    CHECK(s.mem_total == 1024 * MB && s.mem_used == 324 * MB && s.mem_free == 700 * MB);
    CHECK(s.mem_apps == 200 * MB && s.mem_self == 3 * MB);
    CHECK(s.uptime_ms == 90500 && s.cpu_count == 2);
    CHECK(g_calls[50] == 1 && g_calls[156] == 1);

    kernel_reset();
    g_mem.level = 2;
    CHECK(nxproc_sys_stats(&smp, &s) == NXPROC_OK);
    CHECK(s.mem_level == NXPROC_MEM_CRITICAL);

    /* mem.stats missing (older kernel): memory still shown, no breakdown */
    kernel_reset();
    g_mem_rc = -38;
    CHECK(nxproc_sys_stats(&smp, &s) == NXPROC_OK);
    CHECK((s.valid & NXPROC_SYS_MEMORY) && !(s.valid & NXPROC_SYS_MEM_DETAIL));
    CHECK(s.mem_apps == 0);

    /* mem.stats from a kernel that filled less than version 1 */
    kernel_reset();
    g_mem.size = 40;
    CHECK(nxproc_sys_stats(&smp, &s) == NXPROC_OK);
    CHECK(!(s.valid & NXPROC_SYS_MEM_DETAIL));

    /* inconsistent mem.stats: breakdown refused, the rest stays */
    kernel_reset();
    g_mem.user_bytes = 900 * MB;
    CHECK(nxproc_sys_stats(&smp, &s) == NXPROC_OK);
    CHECK((s.valid & NXPROC_SYS_MEMORY) && !(s.valid & NXPROC_SYS_MEM_DETAIL));

    /* info failing: an error, never invented figures */
    kernel_reset();
    g_info_rc = -14;
    CHECK(nxproc_sys_stats(&smp, &s) == NXPROC_ERR_KERNEL);
    CHECK(s.valid == 0);
    kernel_reset();
    g_info.free_memory = g_info.total_memory + 1;
    CHECK(nxproc_sys_stats(&smp, &s) == NXPROC_ERR_KERNEL);

    CHECK(nxproc_sys_stats(NULL, &s) == NXPROC_ERR_INVALID_ARG);
}

static void test_processes(void) {
    printf("process list and End Process on this kernel\n");
    nxproc_sampler_t smp;
    static nxproc_snapshot_t snap;
    kernel_reset();
    CHECK(nxproc_sampler_init(&smp) == NXPROC_OK);
    CHECK(nxproc_snapshot(&smp, &snap) == NXPROC_ERR_UNSUPPORTED);
    CHECK(snap.count == 0);
    CHECK(nxproc_end(0, NXPROC_END_FORCE, 0) == NXPROC_ERR_INVALID_ARG);
    CHECK(nxproc_end(42, NXPROC_END_FORCE, 0) == NXPROC_ERR_PROTECTED);   /* the caller */
    CHECK(nxproc_end(7, NXPROC_END_GRACEFUL, 1000) == NXPROC_ERR_UNSUPPORTED);
    CHECK(nxproc_end(7, (nxproc_end_mode_t)5, 0) == NXPROC_ERR_INVALID_ARG);
    CHECK(nxproc_set_priority(7, NXPROC_PRIO_LOW) == NXPROC_ERR_UNSUPPORTED);
    uint32_t caps = nxproc_capabilities();
    CHECK(!(caps & NXPROC_CAP_LIST) && !(caps & NXPROC_CAP_END) && (caps & NXPROC_CAP_SYS_MEM));
}

int main(void) {
    test_mem_detail();
    test_sys_stats();
    test_processes();
    printf("%d checks, %d failed\nRESULT: %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
