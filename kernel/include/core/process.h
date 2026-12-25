/*
 * NeolyxOS Process Management
 * 
 * Process control, scheduling, and context switching.
 * 
 * Design:
 *   - Process Control Block (PCB) for each process
 *   - Round-robin scheduler initially
 *   - Kernel threads first, then user mode
 *   - Fork/exec support later
 * 
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_PROCESS_H
#define NEOLYX_PROCESS_H

#include <stdint.h>
#include <stddef.h>
#include "core/nx_abi.h"

/* ============ Constants ============ */

#define MAX_PROCESSES       256
#define PROCESS_NAME_MAX    64
#define KERNEL_STACK_SIZE   (16 * 1024)  /* 16 KB */
#define USER_STACK_SIZE     (64 * 1024)  /* 64 KB */
#define PROCESS_ARGV_MAX    16           /* Max argv entries for spawn/exec */
#define PROCESS_ARG_LEN     256          /* Max length of one argument */
#define PROCESS_FD_MAX      64           /* Open files per process (= NX_FD_MAX, core/nx_file.h) */

/* Process states */
typedef enum {
    PROC_STATE_CREATED = 0,
    PROC_STATE_READY,
    PROC_STATE_RUNNING,
    PROC_STATE_BLOCKED,
    PROC_STATE_SLEEPING,
    PROC_STATE_ZOMBIE,
    PROC_STATE_DEAD,
} process_state_t;

/* Process flags */
#define PROC_FLAG_KERNEL    0x0001  /* Kernel process (ring 0) */
#define PROC_FLAG_USER      0x0002  /* User process (ring 3) */
#define PROC_FLAG_SYSTEM    0x0004  /* System process (cannot be killed) */
#define PROC_FLAG_DETACHED  0x0008  /* No parent waiting */
#define PROC_FLAG_TERM_PENDING 0x0010 /* Asked to end; ended at term_deadline (proc.kill) */

struct nx_proc_ipc;                     /* core/nx_handle.h */
struct nx_fdtab;                        /* core/nx_fdtab.h */
struct nx_mmap;                         /* core/nx_mmap.h */

/* ============ CPU Context ============ */

/* Saved registers for context switch */
typedef struct {
    /* General purpose registers */
    uint64_t r15, r14, r13, r12;
    uint64_t r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    
    /* Segment registers (for user mode) */
    uint64_t ds, es, fs, gs;
    
    /* Interrupt frame */
    uint64_t rip;
    uint64_t cs;
    uint64_t rflags;
    uint64_t rsp;
    uint64_t ss;
} __attribute__((packed)) cpu_context_t;

/* ============ Process Control Block ============ */

typedef struct process {
    /* Identity */
    uint32_t pid;                       /* Process ID */
    uint32_t ppid;                      /* Parent PID */
    char name[PROCESS_NAME_MAX];        /* Process name */
    
    /* State */
    process_state_t state;
    uint32_t flags;
    int exit_code;
    
    /* Scheduling */
    int priority;                       /* 0 = highest, 255 = lowest */
    uint64_t time_slice;                /* Rest of this turn (ms) */
    uint64_t total_time;                /* Total CPU time used */
    uint64_t start_time;                /* When process was created */
    
    /* Memory */
    uint64_t page_directory;            /* CR3 value (page table) */
    uint64_t kernel_stack;              /* Kernel stack base */
    uint64_t kernel_stack_top;          /* Kernel stack top (SP) */
    uint64_t user_stack;                /* User stack base */
    uint64_t user_stack_top;            /* User stack top */
    uint64_t heap_start;
    uint64_t heap_end;
    
    /* CPU Context */
    cpu_context_t context;
    
    /* File descriptors (core/nx_fdtab.h): PROCESS_FD_MAX entries, allocated
     * on first use. Closed by terminate(); kept across exec except those
     * marked close-on-exec; empty for a process created by spawn. */
    struct nx_fdtab *fdtab;
    
    /* Working directory: absolute, normalised; inherited at spawn, kept
     * across exec, changed by chdir (core/nx_file.c) */
    char cwd[256];
    
    /* Linked list for scheduler */
    struct process *next;
    struct process *prev;
    
    /* Wait list (for blocked processes) */
    struct process *wait_next;
    
    /* Syscall dispatch control (for sandboxing) */
    nx_syscall_dispatch_t syscall_dispatch;
    
    /* ---- Multi-process support (appended: keeps earlier offsets stable) ---- */
    struct addrspace *as;               /* Private user address space (NULL = kernel) */
    uint64_t ksp;                       /* Saved kernel RSP while switched out */
    uint64_t wake_tick;                 /* PIT tick at which a SLEEPING process wakes */
    uint64_t heap_max;                  /* Highest address brk may reach */
    uint64_t heap_mapped;               /* Heap is mapped up to here */
    uint8_t *fpu_state;                 /* 16-byte aligned FXSAVE area (512 bytes) */
    void *fpu_alloc;                    /* Allocation backing fpu_state */
    uint64_t user_entry;                /* First-run: user RIP */
    uint64_t user_rsp;                  /* First-run: user RSP */
    uint64_t user_argc;                 /* First-run: RDI */
    uint64_t user_argv;                 /* First-run: RSI */
    int stack_released;                 /* Kernel stack + FPU area already freed */
    struct nx_proc_ipc *ipc;            /* Handles + shm mappings (NULL until first use) */
    uint32_t sched_class;               /* NX_CLASS_* for apps (K1); ignored for system/kernel */
    struct nx_mmap *mmap;               /* mmap area bookkeeping (NULL until the first mmap) */
    uint32_t job;                       /* Job id (a PID) for Ctrl-C and proc.kill; see
                                         * beta-process-abi.md section 7.1 */
    struct nx_file *io_hold;            /* Open file a blocking read/write holds a
                                         * reference on while it may sleep; dropped
                                         * by terminate() if the process is ended
                                         * there (core/nx_file.c) */
    uint64_t term_deadline;             /* PIT tick; valid with PROC_FLAG_TERM_PENDING */
    uint8_t proc_admin;                 /* May end and lower any non-system process
                                         * (NX_SPAWN_GRANT_PROC_ADMIN). Never inherited,
                                         * cleared by exec */
    uint8_t low_prio;                   /* NX_PRIO_LOW: background queue whatever
                                         * sched_class says (proc.setprio) */
} process_t;

/* ============ Process API ============ */

/**
 * Initialize the process subsystem.
 */
void process_init(void);

/**
 * Create a new kernel thread.
 * 
 * @param name      Thread name
 * @param entry     Entry point function
 * @param arg       Argument to pass
 * @return Process ID or -1 on error
 */
typedef void (*thread_entry_t)(void *arg);
int32_t process_create_thread(const char *name, thread_entry_t entry, void *arg);

/**
 * Create a new user process (fork).
 * 
 * @return Child PID in parent, 0 in child, -1 on error
 */
int32_t process_fork(void);

/**
 * Replace current process with new executable (exec).
 * 
 * @param path Path to executable
 * @param argv Arguments
 * @param envp Environment
 * @return -1 on error (does not return on success)
 */
int process_exec(const char *path, char *const argv[], char *const envp[]);

/**
 * exec for the syscall layer: like process_exec, with the argv strings in
 * @argstore (from kmalloc). On success @argstore is freed once the
 * arguments are in the new image (the caller never resumes to free it);
 * on failure it is not freed and the caller frees it.
 */
int process_exec_owned(const char *path, char *const argv[], void *argstore);

/**
 * Exit current process.
 * 
 * @param exit_code Exit status
 */
void process_exit(int exit_code) __attribute__((noreturn));

/**
 * Create a user process from an ELF image held in kernel memory.
 * The process gets its own address space and starts on the next schedule.
 *
 * @param name   Process name (copied)
 * @param image  ELF file contents
 * @param size   Size of image in bytes
 * @param argc   Number of arguments (0-PROCESS_ARGV_MAX)
 * @param argv   Argument strings (may be NULL when argc == 0)
 * @param flags  PROC_FLAG_SYSTEM and/or PROC_FLAG_DETACHED
 * @return PID (> 0) or negative errno
 */
int32_t process_spawn_image(const char *name, const void *image, uint64_t size,
                            int argc, const char *const *argv, uint32_t flags);

/**
 * Create a user process from an ELF file on a mounted filesystem.
 * Same as process_spawn_image() but loads the file through the VFS.
 */
int32_t process_spawn_file(const char *path, int argc, const char *const *argv,
                           uint32_t flags);

/**
 * Extra start-up state for process_spawn_file_ex() (spawn_ex, section 7 of
 * docs/kernel/proposals/beta-process-abi.md). Everything here is validated
 * by the caller; the spawn takes its own references on the files.
 */
struct nx_file;
typedef struct {
    int envc;                           /* 0..NX_SPAWN_ENVP_MAX */
    const char *const *envp;            /* kernel strings, may be NULL when envc == 0 */
    int max_args;                       /* argv limit for this call */
    int max_len;                        /* bytes per string, with the NUL */
    int new_job;                        /* the child's job is its own PID */
    uint32_t job;                       /* explicit job (already checked), 0 = caller's */
    const char *cwd;                    /* normalised directory, or NULL = caller's */
    struct nx_file *fds[PROCESS_FD_MAX];/* child fd -> open file, NULL = closed */
    struct nx_file *log_file;           /* owner is set to the child once it exists */
    int proc_admin;                     /* the caller was allowed to grant it */
    struct nx_file *fg_pty;             /* PTY end (already checked) whose foreground job
                                         * becomes the child's, or NULL */
} process_spawn_opts_t;

/**
 * process_spawn_file() with an fd table, environment, working directory and
 * job (spawn_ex). Nothing is created and no reference is taken on failure.
 * @return PID (> 0) or negative errno
 */
int32_t process_spawn_file_ex(const char *path, int argc, const char *const *argv,
                              uint32_t flags, const process_spawn_opts_t *opts);

/**
 * Prepare FXSAVE support and the clean FPU image new processes start from.
 * Sets CR0.MP, clears CR0.EM/TS, sets CR4.OSFXSR/OSXMMEXCPT.
 */
void process_fpu_init(void);

/**
 * Turn the calling (boot) context into the idle thread and start running
 * ready processes. Never returns.
 */
void scheduler_run(void) __attribute__((noreturn));

/**
 * Timer hook, called from IRQ0 after EOI.
 * @param from_user  non-zero when the interrupt arrived in ring 3
 */
void scheduler_tick_irq(int from_user);

/**
 * Terminate the current user process after a CPU exception. Never returns.
 */
void process_exit_on_fault(uint64_t vector) __attribute__((noreturn));

/**
 * Wait for child process.
 * 
 * @param pid PID to wait for (-1 for any)
 * @param status Pointer to store exit status
 * @return PID of exited child or -1 on error
 */
int32_t process_wait(int32_t pid, int *status);

/**
 * Wait for a waitable (not detached) child (wait_ex, section 7.2).
 * @param pid    > 0 for that child, -1 for any
 * @param nohang return 0 instead of blocking when no child has exited
 * @return PID, 0 (nohang, nothing yet), or -ECHILD
 */
int32_t process_wait_ex(int32_t pid, int *status, int nohang);

/**
 * Get current process.
 */
process_t *process_current(void);

/**
 * Get process by PID.
 */
process_t *process_get(uint32_t pid);

/**
 * Move an app between NX_CLASS_FOREGROUND and NX_CLASS_BACKGROUND (K1).
 * Requeues it if it is ready, updates priority, and preempts a running
 * background app at the next tick when a ready app moves to foreground.
 * The caller (proc.set_class) has validated the target and permission.
 * @return the previous class
 */
uint32_t process_set_class(process_t *proc, uint32_t cls);

/**
 * Pin an app to the background queue (low != 0) or let its queue follow
 * its class again (proc.setprio). The memory limit stays with the class.
 * The caller has validated the target and permission.
 */
void process_set_low_priority(process_t *proc, int low);

/**
 * Ask a user process to end: sets PROC_FLAG_TERM_PENDING. If it is still
 * there after grace_ms the timer ends it with NX_STATUS_TERM. A process
 * already asked keeps the earlier deadline.
 * @return 0 on success, -1 if the process cannot be ended
 */
int process_request_term(process_t *proc, uint32_t grace_ms);

/**
 * Yield CPU to next process.
 */
void process_yield(void);

/**
 * Sleep for specified milliseconds.
 */
void process_sleep(uint32_t ms);

/**
 * Block current process.
 */
void process_block(void);

/**
 * Sleep until the PIT reaches deadline_tick (absolute; UINT64_MAX means no
 * deadline) or process_wake_sleeper() is called for this process. Used by
 * obj.wait.
 * @return 0 after sleeping, -1 (without sleeping) when the scheduler is not
 *         running or the caller is the idle process
 */
int process_sleep_until(uint64_t deadline_tick);

/**
 * Wake a process sleeping in process_sleep() / process_sleep_until()
 * before its deadline. No effect on a process in any other state.
 */
void process_wake_sleeper(process_t *proc);

/**
 * Unblock a process.
 */
void process_unblock(process_t *proc);

/**
 * Kill a process.
 * 
 * @param pid Process to kill
 * @param signal Signal number
 * @return 0 on success, -1 on error
 */
int process_kill(uint32_t pid, int signal);

/**
 * End another user process with an exact exit code (K2 memory reclaim).
 * Refuses system and kernel processes and the running process. Must run
 * where the kernel is not in the middle of other work: a syscall, or a
 * timer tick that interrupted user mode.
 *
 * @return 0 on success, -1 if the process cannot be ended
 */
int process_end(process_t *proc, int exit_code);

/* ============ Scheduler API ============ */

/**
 * Initialize the scheduler.
 */
void scheduler_init(void);

/**
 * Start the scheduler (called once from kernel_main).
 */
void scheduler_start(void) __attribute__((noreturn));

/**
 * Called by timer interrupt to switch processes.
 */
void scheduler_tick(void);

/**
 * Schedule next process (called from scheduler_tick or yield).
 */
void schedule(void);

/**
 * Add process to ready queue.
 */
void scheduler_add(process_t *proc);

/**
 * Remove process from ready queue.
 */
void scheduler_remove(process_t *proc);

/* ============ Context Switch ============ */

/**
 * Switch context from old to new process.
 * Implemented in assembly.
 */
extern void context_switch(cpu_context_t *old_ctx, cpu_context_t *new_ctx);

/**
 * Enter user mode (ring 3).
 * Implemented in assembly.
 */
extern void enter_usermode(uint64_t entry, uint64_t stack) __attribute__((noreturn));

#endif /* NEOLYX_PROCESS_H */
