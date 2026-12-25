/*
 * NeolyxOS Process Management Implementation
 *
 * Process control, scheduler, and context switching.
 *
 * Model:
 *   - Every user process owns a private address space (mm/addrspace.c) and
 *     a private 16KB kernel stack. Syscalls and interrupts from ring 3 run
 *     on that kernel stack.
 *   - Switching is a kernel-stack switch (sched_switch in arch.S). CR3, the
 *     TSS RSP0 / syscall stack pointer and the FXSAVE area follow the
 *     process being resumed.
 *   - The kernel itself is not preemptible: syscalls run with interrupts
 *     masked and only give up the CPU at explicit points (sleep, yield,
 *     wait, exit). The timer preempts code running in ring 3, and the idle
 *     thread.
 *   - Three run queues (core/sched_queue.h): SYSTEM (PROC_FLAG_SYSTEM and
 *     kernel threads), FOREGROUND and BACKGROUND apps (proc.set_class),
 *     weighted 9:2:1 under full load. A wake-up of a more urgent class
 *     preempts a less urgent process running in ring 3 at the next tick.
 *   - The boot context becomes the idle thread (PID 0) in scheduler_run().
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "core/process.h"
#include "core/desktop_supervisor.h"
#include "core/sched_queue.h"
#include "core/nx_mem.h"
#include "core/nx_fdtab.h"
#include "core/nx_stream.h"
#include "core/syscall.h"
#include "core/elf.h"
#include "mm/kheap.h"
#include "mm/pmm.h"
#include "mm/addrspace.h"
#include "fs/vfs.h"
#include "core/panic.h"
#include "core/nx_handle.h"
#include "core/nx_mmap.h"
#include "core/nx_proc.h"
#include "drivers/pit.h"

/* ============ External Dependencies ============ */

extern void serial_puts(const char *s);
extern void network_process_exit(uint32_t pid);   /* net/tcpip.c */
extern void serial_putc(char c);
extern uint64_t pit_get_ticks(void);
extern void tss_set_kernel_stack(uint64_t stack);
extern uint64_t g_kernel_rsp0;

/* arch.S */
extern void sched_switch(uint64_t *save_rsp, uint64_t new_rsp);
extern void user_first_entry(void);
extern void kthread_first_entry(void);
extern void enter_user_mode_args(uint64_t stack, uint64_t entry,
                                 uint64_t arg0, uint64_t arg1) __attribute__((noreturn));

/* ============ Tunables ============ */

#define SCHED_TIME_SLICE    10                  /* ms of CPU per turn */
#define SPAWN_FILE_MAX      (64ULL * 1024 * 1024)
#define FXSAVE_SIZE         512

/* ============ Process Table ============ */

/* Exported for nxtask_kdrv */
process_t *process_table[MAX_PROCESSES];
int process_table_size = MAX_PROCESSES;
static uint32_t pid_cursor = 1;

/* Current running process - exported */
process_t *current_process = NULL;

/* Idle process (PID 0): the boot context once scheduler_run() starts */
static process_t *idle_process = NULL;

/* Run queues: SYSTEM (desktop, kernel threads), FOREGROUND and
 * BACKGROUND apps (core/sched_queue.h) */
static sched_queues_t run_queues;

/* Set when a process of a more urgent class (SYSTEM over apps, FOREGROUND
 * over BACKGROUND) becomes ready while a less urgent one runs: the next
 * timer tick preempts it instead of letting it finish its slice, so input
 * and frame wake-ups reach the desktop and the focused app within ~1 ms.
 * Which kinds woke: PREEMPT_* bits. */
#define PREEMPT_SYSTEM  1
#define PREEMPT_APP     2
static volatile int preempt_for_urgent = 0;

/* Processes in PROC_STATE_SLEEPING (lets the timer skip the scan) */
static uint32_t sleeping_count = 0;

/* Live processes with PROC_FLAG_TERM_PENDING (lets the timer skip the scan) */
static uint32_t term_pending_count = 0;

/* Zombies whose kernel stacks still need freeing */
static uint32_t dead_pending = 0;

/* Clean FPU/SSE image every new process starts from */
static uint8_t fpu_template[FXSAVE_SIZE] __attribute__((aligned(16)));
static int fpu_ready = 0;

static int scheduler_running = 0;

/* ============ Helpers ============ */

static void *proc_memset(void *s, int c, size_t n) {
    uint8_t *p = (uint8_t *)s;
    while (n--) *p++ = (uint8_t)c;
    return s;
}

static void proc_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
}

static void proc_strcpy(char *dst, const char *src, int max) {
    int i = 0;
    while (src[i] && i < max - 1) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

static int proc_strlen(const char *s) {
    int n = 0;
    while (s[n]) n++;
    return n;
}

static void serial_dec(uint32_t val) {
    char buf[12];
    int i = 11;
    buf[i--] = '\0';
    if (val == 0) { serial_putc('0'); return; }
    while (val > 0 && i >= 0) { buf[i--] = '0' + (val % 10); val /= 10; }
    serial_puts(&buf[i + 1]);
}

static void serial_sdec(int32_t val) {
    if (val < 0) { serial_putc('-'); val = -val; }
    serial_dec((uint32_t)val);
}

static void serial_hex64(uint64_t val) {
    const char *hex = "0123456789ABCDEF";
    serial_puts("0x");
    for (int i = 60; i >= 0; i -= 4) {
        serial_putc(hex[(val >> i) & 0xF]);
    }
}

static inline uint64_t irq_save(void) {
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    return flags;
}

static inline void irq_restore(uint64_t flags) {
    if (flags & 0x200) __asm__ volatile("sti" : : : "memory");
}

static inline void fpu_save(uint8_t *area) {
    __asm__ volatile("fxsave (%0)" : : "r"(area) : "memory");
}

static inline void fpu_restore(const uint8_t *area) {
    __asm__ volatile("fxrstor (%0)" : : "r"(area) : "memory");
}

/* Name used in logs: basename of a path */
static const char *path_basename(const char *path) {
    const char *base = path;
    for (const char *p = path; *p; p++) {
        if (*p == '/' && p[1]) base = p + 1;
    }
    return base;
}

/* ============ Process Table Operations ============ */

/*
 * Allocate a PCB and a free PID slot (1..MAX_PROCESSES-1, reused after
 * a process is freed). Returns NULL when the table is full.
 */
static process_t *alloc_process(void) {
    uint32_t pid = 0;
    for (uint32_t n = 0; n < MAX_PROCESSES - 1; n++) {
        uint32_t candidate = pid_cursor + n;
        if (candidate >= MAX_PROCESSES) candidate -= (MAX_PROCESSES - 1);
        if (process_table[candidate] == NULL) {
            pid = candidate;
            break;
        }
    }
    if (pid == 0) {
        serial_puts("[PROC] ERROR: process table full\n");
        return NULL;
    }

    process_t *proc = (process_t *)kzalloc(sizeof(process_t));
    if (!proc) {
        serial_puts("[PROC] ERROR: cannot allocate PCB\n");
        return NULL;
    }

    proc->pid = pid;
    proc->state = PROC_STATE_CREATED;
    proc->priority = SQ_PRIORITY_FOREGROUND;
    proc->time_slice = SCHED_TIME_SLICE;
    process_table[pid] = proc;

    pid_cursor = pid + 1;
    if (pid_cursor >= MAX_PROCESSES) pid_cursor = 1;
    return proc;
}

/* Release kernel stack and FPU area (safe once the process never runs again) */
static void release_stacks(process_t *proc) {
    if (proc->stack_released) return;
    if (proc->kernel_stack) {
        pmm_free_pages(proc->kernel_stack, KERNEL_STACK_SIZE / PAGE_SIZE);
        proc->kernel_stack = 0;
        proc->kernel_stack_top = 0;
    }
    if (proc->fpu_alloc) {
        kfree(proc->fpu_alloc);
        proc->fpu_alloc = NULL;
        proc->fpu_state = NULL;
    }
    proc->stack_released = 1;
}

static void free_process(process_t *proc) {
    if (!proc || proc == idle_process) return;

    if (proc->pid < MAX_PROCESSES && process_table[proc->pid] == proc) {
        process_table[proc->pid] = NULL;
    }
    release_stacks(proc);
    nx_fd_free_table(proc); /* closes anything a failed creation path left */
    nx_ipc_release(proc);   /* no-op unless a creation path failed late */
    nx_mmap_release(proc);  /* the frames go with the address space below */
    if (proc->as) {
        addrspace_destroy(proc->as);
        proc->as = NULL;
    }
    kfree(proc);
}

/* ============ Ready Queue Operations ============ */

/* proc joined a run queue: preempt the running process if proc is of a more
 * urgent class. Interrupts are off. */
static void note_urgent(const process_t *proc) {
    if (!current_process || current_process == proc || current_process == idle_process) return;
    sq_class_t c = sq_class_of(proc);
    if (c < sq_class_of(current_process)) {
        preempt_for_urgent |= (c == SQ_CLASS_SYSTEM) ? PREEMPT_SYSTEM : PREEMPT_APP;
    }
}

void scheduler_add(process_t *proc) {
    if (!proc || proc == idle_process) return;
    if (proc->state == PROC_STATE_DEAD || proc->state == PROC_STATE_ZOMBIE) return;

    uint64_t flags = irq_save();
    if (sq_add(&run_queues, proc)) {
        proc->state = PROC_STATE_READY;
        note_urgent(proc);
    }
    irq_restore(flags);
}

/*
 * How far user mappings of a process may take free memory down (K0b
 * reserve, K2 class limits): the desktop to R/2, foreground apps to R,
 * background apps to 1.5R.
 */
static uint32_t reserve_class_for(uint32_t proc_flags, uint32_t sched_class) {
    if (proc_flags & PROC_FLAG_SYSTEM) return AS_CLASS_SYSTEM;
    return (sched_class == NX_CLASS_BACKGROUND) ? AS_CLASS_BACKGROUND : AS_CLASS_NORMAL;
}

/*
 * Change what decides a process's run queue. Its queue is derived from
 * these fields, so it leaves the queue before they change and joins the
 * right one afterwards.
 */
static void set_queue_fields(process_t *proc, uint32_t cls, uint8_t low_prio) {
    uint64_t flags = irq_save();
    int queued = sq_contains(&run_queues, proc);
    if (queued) sq_remove(&run_queues, proc);
    proc->sched_class = cls;
    proc->low_prio = low_prio;
    proc->priority = sq_priority_of(sq_class_of(proc));
    /* K2: the memory limit follows the class */
    if (proc->as) proc->as->reserve_class = reserve_class_for(proc->flags, cls);
    if (queued) {
        sq_add(&run_queues, proc);
        note_urgent(proc);
    }
    irq_restore(flags);
}

uint32_t process_set_class(process_t *proc, uint32_t cls) {
    if (!proc) return 0;
    uint32_t old = proc->sched_class;
    set_queue_fields(proc, cls, proc->low_prio);
    return old;
}

void process_set_low_priority(process_t *proc, int low) {
    if (!proc) return;
    set_queue_fields(proc, proc->sched_class, low ? 1 : 0);
}

void scheduler_remove(process_t *proc) {
    if (!proc) return;
    uint64_t flags = irq_save();
    sq_remove(&run_queues, proc);
    irq_restore(flags);
}

/* ============ Reaping ============ */

/*
 * Free kernel stacks of processes that exited. Runs on another process's
 * stack, so the dead stack is no longer in use. Zombies nobody can wait
 * for (detached, or parent gone) are freed entirely.
 */
static void reap_dead(void) {
    if (dead_pending == 0) return;

    for (uint32_t i = 1; i < MAX_PROCESSES; i++) {
        process_t *p = process_table[i];
        if (!p || p == current_process || p->state != PROC_STATE_ZOMBIE) continue;
        if (p->stack_released) continue;

        release_stacks(p);
        if (dead_pending) dead_pending--;

        process_t *parent = (p->ppid < MAX_PROCESSES) ? process_table[p->ppid] : NULL;
        int parent_alive = parent && parent != p &&
                           parent->state != PROC_STATE_ZOMBIE &&
                           parent->state != PROC_STATE_DEAD;
        if ((p->flags & PROC_FLAG_DETACHED) || p->ppid == 0 || !parent_alive) {
            free_process(p);
        }
    }
}

/* ============ Context Switch ============ */

/*
 * Switch from current_process to next. Called with interrupts disabled.
 * Returns when the calling process is scheduled again.
 */
static void switch_to(process_t *next) {
    process_t *prev = current_process;

    if (prev->fpu_state && prev->state != PROC_STATE_ZOMBIE) {
        fpu_save(prev->fpu_state);
    }

    current_process = next;
    if (next->kernel_stack_top) {
        tss_set_kernel_stack(next->kernel_stack_top);
        g_kernel_rsp0 = next->kernel_stack_top;
    }
    addrspace_activate(next->as);

    sched_switch(&prev->ksp, next->ksp);

    /* Running as prev again */
    if (current_process->fpu_state) {
        fpu_restore(current_process->fpu_state);
    }
    reap_dead();
}

/* ============ First run of new processes ============ */

/* Called from user_first_entry (arch.S) on the new process's kernel stack */
void process_first_run(void) {
    process_t *p = current_process;

    if (p->fpu_state) fpu_restore(p->fpu_state);
    reap_dead();

    serial_puts("[PROC] Starting '");
    serial_puts(p->name);
    serial_puts("' (PID ");
    serial_dec(p->pid);
    serial_puts(") at ");
    serial_hex64(p->user_entry);
    serial_puts("\n");

    enter_user_mode_args(p->user_rsp, p->user_entry, p->user_argc, p->user_argv);
}

/* Called from kthread_first_entry (arch.S) */
void kthread_start(thread_entry_t entry, void *arg) {
    reap_dead();
    __asm__ volatile("sti");
    entry(arg);
    process_exit(0);
}

/*
 * Build the initial kernel stack so sched_switch() "returns" into
 * entry_stub with the given R12/R13 values.
 */
static void prepare_kernel_stack(process_t *proc, void (*entry_stub)(void),
                                 uint64_t r12, uint64_t r13) {
    uint64_t *sp = (uint64_t *)proc->kernel_stack_top;
    *--sp = 0;                          /* Alignment slot */
    *--sp = (uint64_t)entry_stub;       /* RET target */
    *--sp = 0;                          /* RBP */
    *--sp = 0;                          /* RBX */
    *--sp = r12;                        /* R12 */
    *--sp = r13;                        /* R13 */
    *--sp = 0;                          /* R14 */
    *--sp = 0;                          /* R15 */
    proc->ksp = (uint64_t)sp;
}

static int alloc_kernel_stack(process_t *proc) {
    proc->kernel_stack = pmm_alloc_pages(KERNEL_STACK_SIZE / PAGE_SIZE);
    if (!proc->kernel_stack) {
        serial_puts("[PROC] ERROR: cannot allocate kernel stack\n");
        return -1;
    }
    if (!pmm_kernel_reachable(proc->kernel_stack, KERNEL_STACK_SIZE) ||
        (proc->kernel_stack < USER_WINDOW_END &&
         proc->kernel_stack + KERNEL_STACK_SIZE > USER_WINDOW_BASE)) {
        serial_puts("[PROC] ERROR: kernel stack outside kernel-reachable memory\n");
        pmm_free_pages(proc->kernel_stack, KERNEL_STACK_SIZE / PAGE_SIZE);
        proc->kernel_stack = 0;
        return -1;
    }
    proc->kernel_stack_top = proc->kernel_stack + KERNEL_STACK_SIZE;
    return 0;
}

static int alloc_fpu_area(process_t *proc) {
    proc->fpu_alloc = kmalloc(FXSAVE_SIZE + 16);
    if (!proc->fpu_alloc) {
        serial_puts("[PROC] ERROR: cannot allocate FPU area\n");
        return -1;
    }
    proc->fpu_state = (uint8_t *)(((uint64_t)proc->fpu_alloc + 15) & ~15ULL);
    proc_memcpy(proc->fpu_state, fpu_template, FXSAVE_SIZE);
    return 0;
}

/* ============ Idle Process ============ */

void process_init(void) {
    serial_puts("[PROC] Initializing process management...\n");

    proc_memset(process_table, 0, sizeof(process_table));
    proc_memset(&run_queues, 0, sizeof(run_queues));
    preempt_for_urgent = 0;
    sleeping_count = 0;
    term_pending_count = 0;
    dead_pending = 0;
    pid_cursor = 1;

    idle_process = (process_t *)kzalloc(sizeof(process_t));
    if (!idle_process) {
        kernel_panic("Failed to create idle process", 0);
    }

    idle_process->pid = 0;
    process_table[0] = idle_process;
    proc_strcpy(idle_process->name, "idle", PROCESS_NAME_MAX);
    proc_strcpy(idle_process->cwd, "/", 256);
    idle_process->flags = PROC_FLAG_KERNEL | PROC_FLAG_SYSTEM;
    idle_process->state = PROC_STATE_RUNNING;

    current_process = idle_process;

    serial_puts("[PROC] Ready (idle = boot context)\n");
}

void process_fpu_init(void) {
    uint64_t cr0, cr4;

    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 &= ~((uint64_t)1 << 2);     /* EM: no x87 emulation */
    cr0 &= ~((uint64_t)1 << 3);     /* TS: no lazy-switch trap */
    cr0 |= ((uint64_t)1 << 1);      /* MP */
    __asm__ volatile("mov %0, %%cr0" : : "r"(cr0));

    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= ((uint64_t)1 << 9);      /* OSFXSR: FXSAVE/FXRSTOR + SSE */
    cr4 |= ((uint64_t)1 << 10);     /* OSXMMEXCPT */
    __asm__ volatile("mov %0, %%cr4" : : "r"(cr4));

    /* Clean x87 state, default MXCSR (all exceptions masked) */
    uint32_t mxcsr = 0x1F80;
    __asm__ volatile("fninit");
    __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr));

    /* New programs start from the all-zero default image (arch.S), not a
     * snapshot of the boot context, so no kernel data in XMM/x87 registers
     * reaches userspace. */
    extern const uint8_t nx_fpu_default_state[];
    proc_memcpy(fpu_template, nx_fpu_default_state, FXSAVE_SIZE);
    fpu_ready = 1;

    serial_puts("[PROC] FPU/SSE enabled, per-process FXSAVE ready\n");
}

int32_t process_create_thread(const char *name, thread_entry_t entry, void *arg) {
    if (!entry) return -1;

    uint64_t flags = irq_save();
    process_t *proc = alloc_process();
    if (!proc) { irq_restore(flags); return -1; }

    proc_strcpy(proc->name, name ? name : "thread", PROCESS_NAME_MAX);
    proc->flags = PROC_FLAG_KERNEL;
    proc->priority = SQ_PRIORITY_SYSTEM;
    proc->ppid = current_process ? current_process->pid : 0;
    proc->start_time = pit_get_ticks();
    proc_strcpy(proc->cwd, "/", 256);

    if (alloc_kernel_stack(proc) != 0) {
        free_process(proc);
        irq_restore(flags);
        return -1;
    }
    prepare_kernel_stack(proc, kthread_first_entry, (uint64_t)entry, (uint64_t)arg);

    scheduler_add(proc);
    irq_restore(flags);

    serial_puts("[PROC] Created thread '");
    serial_puts(proc->name);
    serial_puts("' (PID ");
    serial_dec(proc->pid);
    serial_puts(")\n");

    return proc->pid;
}

process_t *process_current(void) {
    return current_process;
}

process_t *process_get(uint32_t pid) {
    if (pid >= MAX_PROCESSES) return NULL;
    return process_table[pid];
}

/* ============ Program Images ============ */

/*
 * Lay out argv on a new process's stack, top of the user window.
 *
 * NeolyxOS entry ABI: RDI = argc, RSI = argv, and RSP points at a zero
 * return address with RSP % 16 == 8, exactly as if _start had been
 * called. Above it: argc, argv[0..argc-1], NULL, envp NULL, strings.
 */
static int setup_user_stack(addrspace_t *as, int argc, const char *const *argv,
                            int envc, const char *const *envp, int max_len,
                            uint64_t *out_rsp, uint64_t *out_argv) {
    /* ret, argc, argv[argc], NULL, envp[envc], NULL */
    int nframe = argc + envc + 4;
    uint64_t *frame = (uint64_t *)kmalloc((uint64_t)nframe * 8);
    if (!frame) return -1;
    uint64_t sp = USER_STACK_TOP;
    int rc = -1;

    /* Strings first (environment above arguments), then the pointers */
    for (int i = envc - 1; i >= 0; i--) {
        int len = proc_strlen(envp[i]);
        if (len >= max_len) goto out;
        if (sp - (USER_STACK_TOP - USER_STACK_SIZE_MAX) < (uint64_t)len + 1 + 4096) goto out;
        sp -= (uint64_t)len + 1;
        if (addrspace_copy_in(as, sp, envp[i], (uint64_t)len + 1) != 0) goto out;
        frame[argc + 3 + i] = sp;
    }
    for (int i = argc - 1; i >= 0; i--) {
        int len = proc_strlen(argv[i]);
        if (len >= max_len) goto out;
        if (sp - (USER_STACK_TOP - USER_STACK_SIZE_MAX) < (uint64_t)len + 1 + 4096) goto out;
        sp -= (uint64_t)len + 1;
        if (addrspace_copy_in(as, sp, argv[i], (uint64_t)len + 1) != 0) goto out;
        frame[2 + i] = sp;
    }
    sp &= ~15ULL;

    frame[0] = 0;                           /* Fake return address */
    frame[1] = (uint64_t)argc;
    frame[2 + argc] = 0;                    /* argv terminator */
    frame[argc + 3 + envc] = 0;             /* envp terminator */

    uint64_t rsp = ((sp - (uint64_t)nframe * 8) & ~15ULL) - 8;
    if (rsp < USER_STACK_TOP - USER_STACK_SIZE_MAX + 4096) goto out;
    if (addrspace_copy_in(as, rsp, frame, (uint64_t)nframe * 8) != 0) goto out;

    *out_rsp = rsp;
    *out_argv = rsp + 16;
    rc = 0;
out:
    kfree(frame);
    return rc;
}

/*
 * Build a complete user image (code, data, BSS, stack, argv) in a fresh
 * address space. On success returns the space and fills the out values.
 */
static addrspace_t *build_image(const void *image, uint64_t size,
                                int argc, const char *const *argv,
                                int envc, const char *const *envp,
                                int max_args, int max_len, uint32_t proc_flags,
                                uint32_t sched_class,
                                elf_info_t *info, uint64_t *rsp, uint64_t *uargv) {
    if (argc < 0 || argc > max_args || (argc > 0 && !argv)) {
        serial_puts("[PROC] ERROR: bad argument vector\n");
        return NULL;
    }
    if (envc < 0 || envc > max_args || (envc > 0 && !envp)) {
        serial_puts("[PROC] ERROR: bad environment vector\n");
        return NULL;
    }
    for (int i = 0; i < argc; i++) {
        if (!argv[i]) return NULL;
    }
    for (int i = 0; i < envc; i++) {
        if (!envp[i]) return NULL;
    }

    addrspace_t *as = addrspace_create();
    if (!as) return NULL;
    as->reserve_class = reserve_class_for(proc_flags, sched_class);

    if (elf_load_user(as, image, size, info) != 0) {
        addrspace_destroy(as);
        return NULL;
    }
    if (addrspace_map_alloc(as, USER_STACK_TOP - USER_STACK_SIZE_MAX,
                            USER_STACK_SIZE_MAX, AS_MAP_WRITE) != 0) {
        serial_puts("[PROC] ERROR: cannot map user stack\n");
        addrspace_destroy(as);
        return NULL;
    }
    if (setup_user_stack(as, argc, argv, envc, envp, max_len, rsp, uargv) != 0) {
        serial_puts("[PROC] ERROR: arguments do not fit on the user stack\n");
        addrspace_destroy(as);
        return NULL;
    }
    return as;
}

/* Heap: from the end of the image up to the reserve, never into the stack */
static void init_heap(process_t *proc, const elf_info_t *info) {
    uint64_t limit = USER_STACK_TOP - USER_STACK_SIZE_MAX - PAGE_SIZE;
    proc->heap_start = info->brk;
    proc->heap_end = info->brk;
    proc->heap_mapped = info->brk;
    proc->heap_max = info->brk + USER_HEAP_RESERVE;
    if (proc->heap_max > limit) proc->heap_max = limit;
}

static int32_t spawn_image_common(const char *name, const void *image, uint64_t size,
                                  int argc, const char *const *argv, uint32_t flags,
                                  const process_spawn_opts_t *opts);

int32_t process_spawn_image(const char *name, const void *image, uint64_t size,
                            int argc, const char *const *argv, uint32_t flags) {
    return spawn_image_common(name, image, size, argc, argv, flags, NULL);
}

/*
 * Give a new process (not yet on the ready queue) its fd table, working
 * directory and job from spawn_ex options. Returns 0 or -ENOMEM; on failure
 * the caller frees the process, which drops any references taken here.
 */
static int apply_spawn_opts(process_t *proc, const process_spawn_opts_t *opts) {
    if (opts->cwd) proc_strcpy(proc->cwd, opts->cwd, 256);

    if (opts->new_job) proc->job = proc->pid;
    else if (opts->job) proc->job = opts->job;
    proc->proc_admin = opts->proc_admin ? 1 : 0;

    int any = 0;
    for (int fd = 0; fd < PROCESS_FD_MAX; fd++) if (opts->fds[fd]) any = 1;
    if (any) {
        nx_fdtab_t *t = nx_fd_table(proc, 1);
        if (!t) return -ENOMEM;
        for (int fd = 0; fd < PROCESS_FD_MAX; fd++) {
            if (!opts->fds[fd]) continue;
            nx_file_ref(opts->fds[fd]);
            t->e[fd].file = opts->fds[fd];
            t->e[fd].flags = 0;             /* as dup2: close-on-exec clear */
        }
    }
    return 0;
}

static int32_t spawn_image_common(const char *name, const void *image, uint64_t size,
                                  int argc, const char *const *argv, uint32_t flags,
                                  const process_spawn_opts_t *opts) {
    if (!image || size == 0) return -EINVAL;
    if (!fpu_ready) {
        serial_puts("[PROC] ERROR: spawn before process_fpu_init\n");
        return -EINVAL;
    }

    elf_info_t info;
    uint64_t user_rsp = 0, user_argv = 0;
    /* New apps start FOREGROUND (K1), so they get the foreground limit */
    addrspace_t *as = build_image(image, size, argc, argv,
                                  opts ? opts->envc : 0, opts ? opts->envp : NULL,
                                  opts ? opts->max_args : PROCESS_ARGV_MAX,
                                  opts ? opts->max_len : PROCESS_ARG_LEN,
                                  flags, NX_CLASS_FOREGROUND,
                                  &info, &user_rsp, &user_argv);
    if (!as) return -ENOEXEC;

    uint64_t irq = irq_save();
    process_t *proc = alloc_process();
    if (!proc) {
        irq_restore(irq);
        addrspace_destroy(as);
        return -EAGAIN;
    }

    proc_strcpy(proc->name, name ? name : "user", PROCESS_NAME_MAX);
    proc->flags = PROC_FLAG_USER | (flags & (PROC_FLAG_SYSTEM | PROC_FLAG_DETACHED));
    proc->sched_class = NX_CLASS_FOREGROUND;     /* new apps are in front (K1) */
    proc->priority = sq_priority_of(sq_class_of(proc));
    proc->ppid = current_process ? current_process->pid : 0;
    proc->start_time = pit_get_ticks();
    /* Children start in their parent's working directory */
    if (current_process && current_process->cwd[0] == '/') {
        proc_strcpy(proc->cwd, current_process->cwd, 256);
    } else {
        proc_strcpy(proc->cwd, "/", 256);
    }
    proc->as = as;
    /* Job (section 7.1): the caller's job, or the child's own PID when the
     * kernel starts it or the caller has none */
    proc->job = (current_process && (current_process->flags & PROC_FLAG_USER) && current_process->job)
                ? current_process->job : proc->pid;

    if (alloc_kernel_stack(proc) != 0 || alloc_fpu_area(proc) != 0 ||
        (opts && apply_spawn_opts(proc, opts) != 0)) {
        free_process(proc);     /* Also destroys the address space and drops fds */
        irq_restore(irq);
        return -ENOMEM;
    }
    if (opts && opts->log_file) {
        nx_log_file_set_owner(opts->log_file, proc->pid, proc->name);
    }

    init_heap(proc, &info);
    proc->user_entry = info.entry_point;
    proc->user_rsp = user_rsp;
    proc->user_argc = (uint64_t)argc;
    proc->user_argv = user_argv;
    proc->user_stack = USER_STACK_TOP - USER_STACK_SIZE_MAX;
    proc->user_stack_top = USER_STACK_TOP;
    proc->page_directory = as->pml4_phys;
    prepare_kernel_stack(proc, user_first_entry, 0, 0);

    /* Before the child can run, so no Ctrl-C or hang-up falls in between */
    if (opts && opts->fg_pty) nx_pty_fg_set(opts->fg_pty, proc->job);

    scheduler_add(proc);
    irq_restore(irq);

    serial_puts("[PROC] Spawned '");
    serial_puts(proc->name);
    serial_puts("' PID ");
    serial_dec(proc->pid);
    serial_puts(" (parent ");
    serial_dec(proc->ppid);
    serial_puts("), entry ");
    serial_hex64(info.entry_point);
    serial_puts(", image ");
    serial_hex64(info.base_addr);
    serial_puts("-");
    serial_hex64(info.top_addr);
    serial_puts(", ");
    serial_dec((uint32_t)as->pages_mapped);
    serial_puts(" pages\n");

    return (int32_t)proc->pid;
}

/*
 * Read a whole file into physically contiguous kernel pages (outside the
 * kernel heap, which is too small for large programs).
 * Returns 0 and fills *phys / *pages / *size, or a negative errno.
 */
static int read_program_file(const char *path, uint64_t *phys, uint64_t *pages, uint64_t *size) {
    vfs_file_t *file = vfs_open(path, VFS_O_RDONLY);
    if (!file) return -ENOENT;

    if (!file->node || file->node->type != VFS_FILE) {
        vfs_close(file);
        return -EACCES;
    }
    uint64_t fsize = file->node->size;
    if (fsize == 0 || fsize > SPAWN_FILE_MAX) {
        serial_puts("[PROC] ERROR: program file size not acceptable\n");
        vfs_close(file);
        return -ENOEXEC;
    }

    uint64_t npages = (fsize + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t buf = pmm_alloc_pages(npages);
    if (!buf) {
        vfs_close(file);
        return -ENOMEM;
    }
    if (!pmm_kernel_reachable(buf, npages * PAGE_SIZE)) {
        pmm_free_pages(buf, npages);
        vfs_close(file);
        return -ENOMEM;
    }

    uint64_t done = 0;
    while (done < fsize) {
        int64_t n = vfs_read(file, (uint8_t *)buf + done, fsize - done);
        if (n <= 0) break;
        done += (uint64_t)n;
    }
    vfs_close(file);

    if (done != fsize) {
        serial_puts("[PROC] ERROR: short read of program file\n");
        pmm_free_pages(buf, npages);
        return -EIO;
    }

    *phys = buf;
    *pages = npages;
    *size = fsize;
    return 0;
}

int32_t process_spawn_file(const char *path, int argc, const char *const *argv,
                           uint32_t flags) {
    if (!path || !path[0]) return -EINVAL;

    serial_puts("[PROC] Spawn from disk: ");
    serial_puts(path);
    serial_puts("\n");

    uint64_t buf = 0, pages = 0, size = 0;
    int err = read_program_file(path, &buf, &pages, &size);
    if (err != 0) {
        serial_puts("[PROC] Spawn failed: cannot read ");
        serial_puts(path);
        serial_puts(" (");
        serial_sdec(err);
        serial_puts(")\n");
        return err;
    }

    /* Default argv: just the program path */
    const char *default_argv[1] = { path };
    if (argc == 0 || !argv) {
        argc = 1;
        argv = default_argv;
    }

    int32_t pid = process_spawn_image(path_basename(path), (const void *)buf, size,
                                      argc, argv, flags);
    pmm_free_pages(buf, pages);
    return pid;
}

int32_t process_spawn_file_ex(const char *path, int argc, const char *const *argv,
                              uint32_t flags, const process_spawn_opts_t *opts) {
    if (!path || !path[0] || !opts) return -EINVAL;

    uint64_t buf = 0, pages = 0, size = 0;
    int err = read_program_file(path, &buf, &pages, &size);
    if (err != 0) {
        serial_puts("[PROC] spawn_ex failed: cannot read ");
        serial_puts(path);
        serial_puts(" (");
        serial_sdec(err);
        serial_puts(")\n");
        return err;
    }
    const char *default_argv[1] = { path };
    if (argc == 0 || !argv) {
        argc = 1;
        argv = default_argv;
    }
    int32_t pid = spawn_image_common(path_basename(path), (const void *)buf, size,
                                     argc, argv, flags, opts);
    pmm_free_pages(buf, pages);
    return pid;
}

/* ============ Exit / Kill ============ */

/*
 * Common teardown. The process must not be on the ready queue afterwards
 * and must not be the one whose CR3 is loaded (caller handles current).
 */
static void terminate(process_t *proc, int exit_code) {
    proc->exit_code = exit_code;
    desktop_supervisor_process_ended(proc, exit_code);
    if (proc->flags & PROC_FLAG_TERM_PENDING) {
        proc->flags &= ~(uint32_t)PROC_FLAG_TERM_PENDING;
        if (term_pending_count) term_pending_count--;
    }

    /* A process's files are its own: nothing it left open outlives it,
     * including the reference a read or write it was asleep in held */
    nx_fd_drop_io_hold(proc);
    nx_fd_close_all(proc);
    network_process_exit(proc->pid);   /* sockets it still held */

    /* Handles and shm mappings die with it; shm frames return to the PMM
     * once no other process holds them. Must run before addrspace_destroy. */
    nx_ipc_release(proc);

    /* mmap bookkeeping; the mapped frames are freed with the address
     * space below */
    nx_mmap_release(proc);

    scheduler_remove(proc);
    if (proc->state == PROC_STATE_SLEEPING && sleeping_count) sleeping_count--;
    proc->state = PROC_STATE_ZOMBIE;

    if (proc->as) {
        addrspace_destroy(proc->as);
        proc->as = NULL;
        proc->page_directory = 0;
    }

    /* Orphans are adopted by nobody: they are freed when they exit */
    for (uint32_t i = 1; i < MAX_PROCESSES; i++) {
        process_t *c = process_table[i];
        if (c && c != proc && c->ppid == proc->pid) {
            c->ppid = 0;
        }
    }

    /* Wake a parent blocked in wait() */
    process_t *parent = (proc->ppid < MAX_PROCESSES) ? process_table[proc->ppid] : NULL;
    if (parent && parent != proc && parent->state == PROC_STATE_BLOCKED) {
        scheduler_add(parent);
    }

    dead_pending++;
}

void process_exit(int exit_code) {
    __asm__ volatile("cli");
    process_t *self = current_process;

    if (!self || self == idle_process) {
        kernel_panic("Exit with no process", 0);
    }

    serial_puts("[PROC] Process ");
    serial_dec(self->pid);
    serial_puts(" ('");
    serial_puts(self->name);
    serial_puts("') exited with code ");
    serial_sdec(exit_code);
    serial_puts("\n");

    /* Leave the dying address space before freeing it */
    addrspace_activate(NULL);
    terminate(self, exit_code);

    schedule();

    /* A zombie is never scheduled again */
    kernel_panic("Zombie process resumed", self->pid);
}

void process_exit_on_fault(uint64_t vector) {
    process_t *self = current_process;
    serial_puts("[PROC] Terminating PID ");
    serial_dec(self ? self->pid : 0);
    serial_puts(" after CPU exception ");
    serial_dec((uint32_t)vector);
    serial_puts("\n");
    process_exit(128 + (int)vector);
}

int process_kill(uint32_t pid, int signal) {
    process_t *proc = process_get(pid);
    if (!proc || proc == idle_process) return -1;
    if (proc->state == PROC_STATE_ZOMBIE || proc->state == PROC_STATE_DEAD) return -1;

    if (proc->flags & PROC_FLAG_SYSTEM) {
        serial_puts("[PROC] Cannot kill system process\n");
        return -1;
    }

    serial_puts("[PROC] Killing PID ");
    serial_dec(pid);
    serial_puts("\n");

    if (proc == current_process) {
        process_exit(128 + signal);
    }

    uint64_t flags = irq_save();
    terminate(proc, 128 + signal);
    irq_restore(flags);
    return 0;
}

int process_end(process_t *proc, int exit_code) {
    if (!proc || proc == idle_process || proc == current_process) return -1;
    if (proc->state == PROC_STATE_ZOMBIE || proc->state == PROC_STATE_DEAD) return -1;
    if (proc->flags & (PROC_FLAG_SYSTEM | PROC_FLAG_KERNEL)) return -1;
    if (!(proc->flags & PROC_FLAG_USER)) return -1;

    uint64_t flags = irq_save();
    terminate(proc, exit_code);
    irq_restore(flags);
    return 0;
}

int process_request_term(process_t *proc, uint32_t grace_ms) {
    if (!proc || proc == idle_process) return -1;
    if (proc->state == PROC_STATE_ZOMBIE || proc->state == PROC_STATE_DEAD) return -1;
    if (proc->flags & (PROC_FLAG_SYSTEM | PROC_FLAG_KERNEL)) return -1;
    if (!(proc->flags & PROC_FLAG_USER)) return -1;

    uint64_t flags = irq_save();
    uint64_t ticks = ((uint64_t)grace_ms * PIT_TICK_RATE + 999) / 1000;
    uint64_t deadline = pit_get_ticks() + ticks;
    if (!(proc->flags & PROC_FLAG_TERM_PENDING)) {
        proc->flags |= PROC_FLAG_TERM_PENDING;
        proc->term_deadline = deadline;
        term_pending_count++;
    } else if (deadline < proc->term_deadline) {
        proc->term_deadline = deadline;
    }
    irq_restore(flags);
    return 0;
}

/*
 * End processes whose TERM deadline passed. Only called when the tick
 * interrupted ring 3 or the idle loop, so no kernel work is cut in half.
 * Does not return when the interrupted process itself is due.
 */
static void term_deadlines(void) {
    if (term_pending_count == 0) return;

    uint64_t now = pit_get_ticks();
    int self_due = 0;
    for (uint32_t i = 1; i < MAX_PROCESSES && term_pending_count; i++) {
        process_t *p = process_table[i];
        if (!p || !(p->flags & PROC_FLAG_TERM_PENDING) || now < p->term_deadline) continue;
        serial_puts("[PROC] PID ");
        serial_dec(p->pid);
        serial_puts(" ('");
        serial_puts(p->name);
        serial_puts("') did not end in time after TERM; ending it (exit 143)\n");
        if (p == current_process) {
            self_due = 1;               /* last: it does not come back */
        } else if (process_end(p, NX_STATUS_TERM) != 0) {
            /* Cannot happen (request_term checked it); never retry every tick */
            serial_puts("[PROC] ERROR: could not end it\n");
            p->flags &= ~(uint32_t)PROC_FLAG_TERM_PENDING;
            term_pending_count--;
        }
    }
    if (self_due) process_exit(NX_STATUS_TERM);
}

/* ============ Blocking ============ */

void process_yield(void) {
    schedule();
}

void process_sleep(uint32_t ms) {
    process_t *self = current_process;

    if (ms > 60000u) ms = 60000u;          /* bound a hostile request */

    if (!scheduler_running || !self || self == idle_process) {
        /* No scheduler yet: calibrated busy-wait (~100k loops per ms).
         * The PIT may not be programmed or unmasked this early, so HLT
         * could wait forever; once the scheduler runs, sleep blocks. */
        uint64_t delay_loops = (uint64_t)ms * 100000ULL;
        for (volatile uint64_t i = 0; i < delay_loops; i++) {
            __asm__ volatile("pause");
        }
        return;
    }

    uint64_t flags = irq_save();
    self->wake_tick = pit_get_ticks() + (ms ? ms : 1);
    self->state = PROC_STATE_SLEEPING;
    sleeping_count++;
    schedule();
    irq_restore(flags);
}

int process_sleep_until(uint64_t deadline_tick) {
    process_t *self = current_process;
    if (!scheduler_running || !self || self == idle_process) return -1;

    uint64_t flags = irq_save();
    self->wake_tick = deadline_tick;
    self->state = PROC_STATE_SLEEPING;
    sleeping_count++;
    schedule();
    irq_restore(flags);
    return 0;
}

void process_wake_sleeper(process_t *proc) {
    if (!proc || proc->state != PROC_STATE_SLEEPING) return;

    uint64_t flags = irq_save();
    if (sleeping_count) sleeping_count--;
    scheduler_add(proc);
    irq_restore(flags);
}

void process_block(void) {
    if (!current_process || current_process == idle_process) return;

    uint64_t flags = irq_save();
    current_process->state = PROC_STATE_BLOCKED;
    schedule();
    irq_restore(flags);
}

void process_unblock(process_t *proc) {
    if (!proc || proc->state != PROC_STATE_BLOCKED) return;

    uint64_t flags = irq_save();
    scheduler_add(proc);
    irq_restore(flags);
}

/* ============ Scheduler ============ */

void scheduler_init(void) {
    serial_puts("[SCHED] Initializing scheduler...\n");
    serial_puts("[SCHED] Ready (system:normal 3:1, round-robin per class, preempts ring 3 only)\n");
}

/* When the running process's turn began, in CPU cycles */
static uint64_t slice_start = 0;

/* Cycles the app in run_queues.cut had used when its turn was cut short.
 * There is one such app at most: it runs before any other app does. */
static uint64_t cut_ran = 0;

static inline uint64_t cycles_now(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static void slice_begin(process_t *p) {
    p->time_slice = SCHED_TIME_SLICE;
    slice_start = cycles_now();
}

/* Go on with a cut turn. time_slice still holds the rest of it, for a
 * machine without a usable cycle counter. */
static void slice_resume(void) {
    slice_start = cycles_now() - cut_ran;
}

/* schedule(); @cut: a SYSTEM wake-up ends the running app's turn early, so
 * it gets the rest of it afterwards. */
static void schedule_next(int cut) {
    uint64_t flags = irq_save();
    process_t *self = current_process;
    preempt_for_urgent = 0;

    /* The running process competes for the next turn too (at the tail
     * of its class), so the class weighting also holds when one
     * busy process of a class is the only one of that class. */
    int self_runnable = (self->state == PROC_STATE_RUNNING && self != idle_process);
    if (self_runnable) {
        if (cut) {
            cut_ran = cycles_now() - slice_start;
            sq_add_cut(&run_queues, self);
        } else {
            sq_add(&run_queues, self);
        }
        self->state = PROC_STATE_READY;
    }

    process_t *next = sq_pick(&run_queues);
    int resume = sq_is_cut(&run_queues, next);
    if (next) {
        sq_remove(&run_queues, next);
    } else {
        next = idle_process;
    }

    if (next == self) {
        self->state = PROC_STATE_RUNNING;
        if (resume) slice_resume(); else slice_begin(self);
        irq_restore(flags);
        return;
    }

    next->state = PROC_STATE_RUNNING;
    if (resume) slice_resume(); else slice_begin(next);
    switch_to(next);

    irq_restore(flags);
}

/*
 * Pick the next process and switch to it. Safe to call from syscalls and
 * from the timer IRQ. Returns when the caller is scheduled again (never
 * for a zombie).
 */
void schedule(void) {
    schedule_next(0);
}

/* Move sleepers whose deadline passed back to the ready queue */
static void wake_sleepers(void) {
    if (sleeping_count == 0) return;

    uint64_t now = pit_get_ticks();
    for (uint32_t i = 1; i < MAX_PROCESSES && sleeping_count; i++) {
        process_t *p = process_table[i];
        if (p && p->state == PROC_STATE_SLEEPING && now >= p->wake_tick) {
            sleeping_count--;
            scheduler_add(p);
        }
    }
}

void scheduler_tick_irq(int from_user) {
    if (!scheduler_running || !current_process) return;

    wake_sleepers();
    nx_mem_tick();      /* memory pressure change: log, wake waiters (K1) */
    /* K2 part 3: the kernel took memory below R/2. Only when the tick
     * interrupted user mode, so no kernel work is cut in half. */
    if (from_user) nx_mem_reclaim_tick();

    if (current_process == idle_process) {
        idle_process->total_time++;     /* sys.stats idle_ms */
        term_deadlines();
        if (sq_any(&run_queues)) schedule();
        return;
    }

    current_process->total_time++;

    /* Kernel code is never preempted; only ring 3 and idle */
    if (!from_user) return;
    term_deadlines();

    int over = sq_slice_charge(&current_process->time_slice, SCHED_TIME_SLICE,
                               cycles_now() - slice_start, pit_tsc_per_ms());

    /* A more urgent process woke while this one runs: switch now. The rest
     * of the turn is kept only when just SYSTEM woke: a FOREGROUND app must
     * not wait for a BACKGROUND one. */
    if (preempt_for_urgent && sq_class_of(current_process) != SQ_CLASS_SYSTEM) {
        schedule_next(!over && preempt_for_urgent == PREEMPT_SYSTEM);
        return;
    }

    if (over) {
        if (sq_any(&run_queues)) {
            schedule();
        } else {
            slice_begin(current_process);
        }
    }
}

/* Legacy hook (timer.c): wakes sleepers but never preempts kernel code */
void scheduler_tick(void) {
    scheduler_tick_irq(0);
}

void scheduler_run(void) {
    __asm__ volatile("cli");

    if (!idle_process) {
        kernel_panic("No idle process", 0);
    }

    serial_puts("[SCHED] Boot context becomes idle; starting scheduler\n");
    current_process = idle_process;
    idle_process->state = PROC_STATE_RUNNING;
    scheduler_running = 1;

    for (;;) {
        __asm__ volatile("cli");
        if (sq_any(&run_queues)) {
            schedule();
        }
        /* Atomically enable interrupts and wait for the next one */
        __asm__ volatile("sti; hlt" : : : "memory");
    }
}

void scheduler_start(void) {
    scheduler_run();
}

/* ============ Fork/Exec/Wait Implementation ============ */

/*
 * fork() is not supported: user processes have private address spaces and
 * the kernel has no copy-on-write. Use spawn (SYS_SPAWN) instead.
 */
int32_t process_fork(void) {
    serial_puts("[PROC] fork() is not supported; use spawn\n");
    return -ENOSYS;
}

/*
 * Exec replaces the current process image with a program from disk.
 * argv/envp must be kernel pointers (the syscall layer copies them in).
 * Returns a negative errno on failure, and does not return on success.
 *
 * @argstore: kmalloc'd memory the argv strings live in, or NULL. On success
 * it is freed once the arguments are in the new image, because the caller
 * never runs again to free it; on failure the caller still owns it.
 */
static int exec_image(const char *path, char *const argv[], char *const envp[], void *argstore) {
    (void)envp;
    process_t *self = current_process;
    if (!self || !path) return -EINVAL;
    if (self == idle_process || !(self->flags & PROC_FLAG_USER) || !fpu_ready) {
        serial_puts("[PROC] exec is only available to user processes\n");
        return -EPERM;
    }

    serial_puts("[PROC] Exec: ");
    serial_puts(path);
    serial_puts("\n");

    int argc = 0;
    if (argv) {
        while (argv[argc]) {
            if (++argc > PROCESS_ARGV_MAX) return -E2BIG;
        }
    }
    const char *default_argv[1] = { path };
    const char *const *use_argv = (const char *const *)argv;
    if (argc == 0) {
        argc = 1;
        use_argv = default_argv;
    }

    uint64_t buf = 0, pages = 0, size = 0;
    int err = read_program_file(path, &buf, &pages, &size);
    if (err != 0) return err;

    elf_info_t info;
    uint64_t user_rsp = 0, user_argv = 0;
    addrspace_t *as = build_image((const void *)buf, size, argc, use_argv, 0, NULL,
                                  PROCESS_ARGV_MAX, PROCESS_ARG_LEN, self->flags,
                                  self->sched_class, &info, &user_rsp, &user_argv);
    pmm_free_pages(buf, pages);
    if (!as) return -ENOEXEC;

    /* Point of no return: swap images */
    __asm__ volatile("cli");

    /* exec starts the new program with no handles and no mappings, and
     * without the fds marked close-on-exec */
    nx_ipc_release(self);
    nx_mmap_release(self);      /* frames go with the old address space */
    nx_fd_close_on_exec(self);
    self->proc_admin = 0;       /* granted to the program that was started, not this one */

    addrspace_t *old = self->as;
    self->as = as;
    self->page_directory = as->pml4_phys;
    addrspace_activate(as);
    if (old) addrspace_destroy(old);

    init_heap(self, &info);
    self->user_entry = info.entry_point;
    self->user_stack = USER_STACK_TOP - USER_STACK_SIZE_MAX;
    self->user_stack_top = USER_STACK_TOP;
    proc_strcpy(self->name, path_basename(path), PROCESS_NAME_MAX);
    if (self->fpu_state) {
        proc_memcpy(self->fpu_state, fpu_template, FXSAVE_SIZE);
        fpu_restore(self->fpu_state);
    }

    serial_puts("[PROC] PID ");
    serial_dec(self->pid);
    serial_puts(" now runs ");
    serial_puts(self->name);
    serial_puts("\n");

    /* build_image copied the arguments; the caller's frame is abandoned */
    if (argstore) kfree(argstore);

    /* Abandon the syscall frame: the next kernel entry starts at the top */
    enter_user_mode_args(user_rsp, info.entry_point, (uint64_t)argc, user_argv);
}

int process_exec(const char *path, char *const argv[], char *const envp[]) {
    return exec_image(path, argv, envp, NULL);
}

int process_exec_owned(const char *path, char *const argv[], void *argstore) {
    return exec_image(path, argv, NULL, argstore);
}

/*
 * Wait for child process to exit.
 * Returns: PID of exited child, or -1 on error.
 */
int32_t process_wait(int32_t pid, int *status) {
    process_t *self = current_process;
    if (!self || self == idle_process) return -1;

    uint64_t flags = irq_save();
    /* A child that is already dead (proc.kill) wakes nobody again: make it
     * collectable now, or the loop below would sleep forever */
    reap_dead();
    for (;;) {
        int has_child = 0;

        for (uint32_t i = 1; i < MAX_PROCESSES; i++) {
            process_t *child = process_table[i];
            if (!child || child == self || child->ppid != self->pid) continue;
            if (pid >= 0 && child->pid != (uint32_t)pid) continue;

            has_child = 1;
            if (child->state == PROC_STATE_ZOMBIE && child->stack_released) {
                int32_t child_pid = (int32_t)child->pid;
                if (status) *status = child->exit_code;
                free_process(child);
                irq_restore(flags);
                return child_pid;
            }
        }

        if (!has_child) {
            irq_restore(flags);
            return -1;
        }

        /* Sleep until a child exits (terminate() requeues us) */
        self->state = PROC_STATE_BLOCKED;
        schedule();
        reap_dead();
    }
}

/*
 * wait_ex (19): wait for a waitable child. Detached children are never
 * waitable. Returns the PID, 0 with nohang when none has exited yet, or
 * -ECHILD when there is no such child.
 */
int32_t process_wait_ex(int32_t pid, int *status, int nohang) {
    process_t *self = current_process;
    if (!self || self == idle_process) return -ECHILD;

    uint64_t flags = irq_save();
    reap_dead();                /* children that exited since we last ran */
    for (;;) {
        int has_child = 0;

        for (uint32_t i = 1; i < MAX_PROCESSES; i++) {
            process_t *child = process_table[i];
            if (!child || child == self || child->ppid != self->pid) continue;
            if (child->flags & PROC_FLAG_DETACHED) continue;
            if (pid > 0 && child->pid != (uint32_t)pid) continue;

            has_child = 1;
            if (child->state == PROC_STATE_ZOMBIE && child->stack_released) {
                int32_t child_pid = (int32_t)child->pid;
                if (status) *status = child->exit_code;
                free_process(child);
                irq_restore(flags);
                return child_pid;
            }
        }

        if (!has_child) {
            irq_restore(flags);
            return -ECHILD;
        }
        if (nohang) {
            /* A zombie whose stack is not yet released counts as not yet exited */
            irq_restore(flags);
            return 0;
        }

        self->state = PROC_STATE_BLOCKED;
        schedule();
        reap_dead();
    }
}
