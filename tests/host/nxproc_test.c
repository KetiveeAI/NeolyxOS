/*
 * Host test: NXProc, the Task Manager's process and memory client
 * (desktop/lib/nxproc.c), against a fake kernel.
 *
 * Built with the real-kernel backend (NX_HOST_PREVIEW for the syscall
 * dispatcher, NXPROC_NO_DEMO so the demo data is compiled out); the fake
 * kernel below answers info (50), mem.stats (156), getpid and getppid, and
 * sys.stats and proc.* (52-56) when g_has_proc is set.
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
 *   - on a kernel without proc.* the process list and End Process say
 *     "unsupported", and End Process refuses pid 0 and the caller before
 *     any syscall;
 *   - with proc.*: the list leaves out the idle process and maps states,
 *     owners and priorities; CPU load comes from two samples; End Process
 *     passes the right mode and grace, turns each kernel refusal into its
 *     own status, and never ends a process that reused a listed pid.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "nxproc.h"
#include "nxsyscall.h"
#include "nx_proc.h"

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

/* proc.* (52-56), section 9 of beta-process-abi.md */
static int             g_has_proc;
static nx_sys_stats_t  g_stats;
static nx_proc_entry_t g_table[8];
static int             g_table_n;
static int64_t         g_kill_rc;
static int64_t         g_kill_args[3], g_prio_args[2];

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
    case 3: return 5000;         /* time */
    case 0:
        if (g_has_proc) {
            nx_abi_info_t info;
            memset(&info, 0, sizeof(info));
            info.flags = NX_ABI_FLAG_PROC;
            memcpy((void *)(uintptr_t)a1, &info, sizeof(info));
            return 0;
        }
        return -38;
    case 52:
        if (!g_has_proc) return -38;
        if (a2 < (int64_t)sizeof(g_stats)) return -22;
        memcpy((void *)(uintptr_t)a1, &g_stats, sizeof(g_stats));
        return 0;
    case 53:
        if (!g_has_proc) return -38;
        if (a2 > 256 || a3 != 120) return -22;
        for (int i = 0; i < g_table_n && i < a2; i++)
            memcpy((void *)(uintptr_t)(a1 + i * a3), &g_table[i], sizeof(g_table[i]));
        return g_table_n;
    case 54:
        if (!g_has_proc) return -38;
        for (int i = 0; i < g_table_n; i++) {
            if (g_table[i].pid != (uint32_t)a1) continue;
            memcpy((void *)(uintptr_t)a2, &g_table[i], sizeof(g_table[i]));
            return 0;
        }
        return -3;
    case 55:
        if (!g_has_proc) return -38;
        g_kill_args[0] = a1; g_kill_args[1] = a2; g_kill_args[2] = a3;
        return g_kill_rc;
    case 56:
        if (!g_has_proc) return -38;
        g_prio_args[0] = a1; g_prio_args[1] = a2;
        return g_kill_rc;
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
    g_has_proc = 0;
}

static void add_proc(uint32_t pid, const char *name, uint32_t state, uint32_t flags, uint32_t prio, uint64_t start) {
    nx_proc_entry_t *e = &g_table[g_table_n++];
    memset(e, 0, sizeof(*e));
    e->pid = pid; e->ppid = 1; e->state = state; e->flags = flags; e->priority = prio;
    e->threads = 1; e->start_ms = start; e->resident_bytes = 4 * MB; e->cpu_time_ms = 100;
    strncpy(e->name, name, sizeof(e->name) - 1);
}

static void kernel_with_proc(void) {
    kernel_reset();
    g_has_proc = 1;
    g_kill_rc = 0;
    g_table_n = 0;
    add_proc(0, "idle", NX_PROC_STATE_READY, NX_PROC_F_KERNEL | NX_PROC_F_SYSTEM, 255, 0);
    add_proc(2, "desktop", NX_PROC_STATE_SLEEPING, NX_PROC_F_USER | NX_PROC_F_SYSTEM, 64, 10);
    add_proc(7, "/apps/Notes", NX_PROC_STATE_BLOCKED, NX_PROC_F_USER | NX_PROC_F_DETACHED, 144, 700);
    add_proc(8, "gone", NX_PROC_STATE_ZOMBIE, NX_PROC_F_USER, 112, 800);
    add_proc(42, "/apps/TaskManager", NX_PROC_STATE_RUNNING, NX_PROC_F_USER, 112, 900);
    memset(&g_stats, 0, sizeof(g_stats));
    g_stats.size = sizeof(g_stats); g_stats.version = 1; g_stats.cpu_count = 1;
    g_stats.proc_count = 5; g_stats.thread_count = 5;
    g_stats.uptime_ms = 10000; g_stats.busy_ms = 4000; g_stats.idle_ms = 6000; g_stats.core_busy_ms[0] = 4000;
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

static void test_proc_calls(void) {
    printf("process list, CPU load and End Process on a kernel with proc.*\n");
    nxproc_sampler_t smp;
    static nxproc_snapshot_t snap;
    nxproc_sys_stats_t s;
    kernel_with_proc();
    CHECK(nxproc_sampler_init(&smp) == NXPROC_OK);
    uint32_t caps = nxproc_capabilities();
    CHECK((caps & NXPROC_CAP_LIST) && (caps & NXPROC_CAP_END) && (caps & NXPROC_CAP_PRIORITY) && (caps & NXPROC_CAP_SYS_CPU));

    CHECK(nxproc_snapshot(&smp, &snap) == NXPROC_OK);
    CHECK(snap.count == 4 && snap.kernel_count == 4);           /* no idle process */
    CHECK(snap.procs[0].pid == 2 && (snap.procs[0].flags & NXPROC_F_SYSTEM) && strcmp(snap.procs[0].owner, "system") == 0);
    CHECK(snap.procs[1].state == NXPROC_STATE_BLOCKED && strcmp(snap.procs[1].name, "/apps/Notes") == 0);
    CHECK(strcmp(snap.procs[1].owner, "user") == 0 && snap.procs[1].resident_bytes == 4 * MB);
    CHECK(snap.procs[2].state == NXPROC_STATE_ZOMBIE);
    CHECK((snap.procs[3].flags & NXPROC_F_SELF) && strcmp(nxproc_priority_name(snap.procs[3].priority), "Normal") == 0);

    CHECK(nxproc_sys_stats(&smp, &s) == NXPROC_OK);
    CHECK((s.valid & NXPROC_SYS_PROCS) && s.proc_count == 4 && !(s.valid & NXPROC_SYS_CPU));   /* one sample */
    g_stats.uptime_ms += 1000; g_stats.busy_ms += 250; g_stats.idle_ms += 750; g_stats.core_busy_ms[0] += 250;
    CHECK(nxproc_sys_stats(&smp, &s) == NXPROC_OK);
    CHECK((s.valid & NXPROC_SYS_CPU) && s.cpu_pct_x10 == 250 && s.core_pct_x10[0] == 250);
    g_stats.cpu_count = 99;                                     /* impossible: no CPU load, memory stays */
    CHECK(nxproc_sys_stats(&smp, &s) == NXPROC_OK);
    CHECK(!(s.valid & NXPROC_SYS_CPU) && (s.valid & NXPROC_SYS_MEMORY));

    CHECK(nxproc_end(7, NXPROC_END_GRACEFUL, 3000) == NXPROC_OK);
    CHECK(g_kill_args[0] == 7 && g_kill_args[1] == NX_PROC_KILL_TERM && g_kill_args[2] == 3000);
    CHECK(nxproc_end(7, NXPROC_END_FORCE, 500) == NXPROC_OK);
    CHECK(g_kill_args[1] == NX_PROC_KILL_KILL && g_kill_args[2] == 0);
    CHECK(nxproc_set_priority(7, NXPROC_PRIO_LOW) == NXPROC_OK && g_prio_args[0] == 7 && g_prio_args[1] == NX_PRIO_LOW);
    CHECK(nxproc_set_priority(7, NXPROC_PRIO_NORMAL) == NXPROC_OK && g_prio_args[1] == NX_PRIO_NORMAL);
    CHECK(nxproc_set_priority(7, NXPROC_PRIO_HIGH) == NXPROC_ERR_INVALID_ARG);

    g_kill_rc = -1;  CHECK(nxproc_end(7, NXPROC_END_FORCE, 0) == NXPROC_ERR_PERMISSION);
    g_kill_rc = -13; CHECK(nxproc_end(7, NXPROC_END_FORCE, 0) == NXPROC_ERR_PROTECTED);
    g_kill_rc = -3;  CHECK(nxproc_end(7, NXPROC_END_FORCE, 0) == NXPROC_ERR_NOT_FOUND);
    g_kill_rc = -22; CHECK(nxproc_end(7, NXPROC_END_FORCE, 0) == NXPROC_ERR_KERNEL);
    g_kill_rc = 0;

    int kills = g_calls[55];
    CHECK(nxproc_end(2, NXPROC_END_FORCE, 0) == NXPROC_ERR_PROTECTED);      /* system: not even asked */
    CHECK(nxproc_end(42, NXPROC_END_FORCE, 0) == NXPROC_ERR_PROTECTED);     /* the caller */
    CHECK(nxproc_end(8, NXPROC_END_FORCE, 0) == NXPROC_ERR_NOT_FOUND);      /* ended already */
    CHECK(nxproc_end(99, NXPROC_END_FORCE, 0) == NXPROC_ERR_NOT_FOUND);
    g_table[2].start_ms = 9000;                                             /* pid 7 is another process now */
    CHECK(nxproc_end(7, NXPROC_END_FORCE, 0) == NXPROC_ERR_NOT_FOUND);
    CHECK(nxproc_set_priority(7, NXPROC_PRIO_LOW) == NXPROC_ERR_NOT_FOUND);
    CHECK(g_calls[55] == kills);
}

int main(void) {
    test_mem_detail();
    test_sys_stats();
    test_processes();
    test_proc_calls();
    printf("%d checks, %d failed\nRESULT: %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
