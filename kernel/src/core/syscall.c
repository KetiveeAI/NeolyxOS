/*
 * NeolyxOS System Call Implementation
 * 
 * C dispatch handler and syscall implementations.
 * 
 * Copyright (c) 2025 KetiveeAI.
 */

#include "core/syscall.h"
#include "core/nx_abi.h"
#include "core/process.h"
#include "core/panic.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "mm/pmm.h"
#include "mm/addrspace.h"
#include "core/nx_fdtab.h"
#include "core/acpi_power.h"
#include "core/nx_power.h"
#include "drivers/pit.h"
#include "core/nx_display.h"
#include "core/nx_procinfo.h"

/* ============ External Dependencies ============ */

extern void serial_puts(const char *s);
extern void serial_putc(char c);
extern void syscall_msr_init(void);
extern void syscall_enable(void);
extern uint64_t pit_get_ticks(void);

/* New dynamic syscall system */
extern void nx_syscall_init(void);
extern int64_t nx_syscall_dispatch(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

/* ============ Syscall Table ============ */

typedef int64_t (*syscall_fn_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
static syscall_fn_t syscall_table[SYS_MAX];

/* Privilege requirements */
static uint8_t syscall_priv[SYS_MAX];

/* ============ Helpers ============ */

static void serial_dec(int64_t val) {
    if (val < 0) { serial_putc('-'); val = -val; }
    char buf[21];
    int i = 20;
    buf[i--] = '\0';
    if (val == 0) { serial_putc('0'); return; }
    while (val > 0) { buf[i--] = '0' + (val % 10); val /= 10; }
    serial_puts(&buf[i + 1]);
}

/* String length helper - reserved for future syscall string handling */
static int sc_strlen(const char *s) __attribute__((unused));
static int sc_strlen(const char *s) {
    int len = 0;
    while (s[len]) len++;
    return len;
}

/* Copy at most max - 1 characters and always terminate (max > 0) */
static void sc_strcpy(char *dst, const char *src, int max) {
    if (!dst || max <= 0) return;
    int i = 0;
    while (src && src[i] && i < max - 1) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

/*
 * sc_zero - Clear a structure before it is filled and copied to user space,
 * so no byte of it (padding, unused string tails) carries old kernel stack.
 */
static void sc_zero(void *p, size_t n) {
    volatile uint8_t *b = (volatile uint8_t *)p;
    while (n--) *b++ = 0;
}

static void serial_hex64(uint64_t v) {
    serial_puts("0x");
    for (int i = 60; i >= 0; i -= 4) {
        int nibble = (v >> i) & 0xF;
        if (nibble < 10) serial_putc('0' + nibble);
        else serial_putc('A' + nibble - 10);
    }
}

/* ============ User Memory Validation ============ */

/*
 * Validate a user buffer against the calling process's page tables: the
 * whole range must be inside the user window and mapped user-accessible
 * (and writable when write != 0). Kernel-mode callers without an address
 * space keep the old lower-half check.
 */
int syscall_validate_ptr(const void *ptr, size_t size, int write) {
    if (!ptr) return -EFAULT;
    
    uint64_t addr = (uint64_t)ptr;
    process_t *proc = process_current();
    
    if (proc && proc->as) {
        if (addrspace_check_range(proc->as, addr, size, write) != 0) {
            return -EFAULT;
        }
        return 0;
    }
    
    /* No user address space: only reject kernel-half pointers */
    if (addr >= 0x0000800000000000ULL || addr + size < addr) {
        return -EFAULT;
    }
    return 0;
}

int syscall_copy_from_user(void *dst, const void *src, size_t size) {
    if (syscall_validate_ptr(src, size, 0) != 0) {
        return -EFAULT;
    }
    
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (size--) *d++ = *s++;
    
    return 0;
}

int syscall_copy_to_user(void *dst, const void *src, size_t size) {
    if (syscall_validate_ptr(dst, size, 1) != 0) {
        return -EFAULT;
    }
    
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (size--) *d++ = *s++;
    
    return 0;
}

/*
 * Copy a NUL-terminated user string. Each page is validated before the
 * first byte in it is read, so a string running off the end of mapped
 * memory fails with -EFAULT instead of faulting the kernel.
 * Returns the string length, -EFAULT, or -ENAMETOOLONG if it does not fit.
 */
int syscall_strncpy_from_user(char *dst, const char *src, size_t max) {
    if (!dst || max == 0) return -EINVAL;
    
    uint64_t addr = (uint64_t)src;
    uint64_t checked_until = addr;  /* First byte not yet validated */
    
    for (size_t i = 0; i < max; i++) {
        uint64_t cur = addr + i;
        if (cur >= checked_until) {
            if (syscall_validate_ptr((const void *)cur, 1, 0) != 0) {
                dst[0] = '\0';
                return -EFAULT;
            }
            checked_until = (cur & ~0xFFFULL) + 0x1000;
        }
        dst[i] = src[i];
        if (dst[i] == '\0') return (int)i;
    }
    dst[max - 1] = '\0';
    return -ENAMETOOLONG;
}

/*
 * Copy a user argv array (NULL-terminated) into kernel storage.
 * storage must hold PROCESS_ARGV_MAX * PROCESS_ARG_LEN bytes and ptrs
 * PROCESS_ARGV_MAX + 1 entries. Returns argc or a negative errno.
 */
static int copy_user_argv(uint64_t argv_ptr, char *storage, const char **ptrs) {
    int argc = 0;
    ptrs[0] = NULL;
    if (argv_ptr == 0) return 0;
    
    for (;;) {
        uint64_t uptr;
        if (syscall_copy_from_user(&uptr, (const void *)(argv_ptr + (uint64_t)argc * 8),
                                   sizeof(uptr)) != 0) {
            return -EFAULT;
        }
        if (uptr == 0) break;
        if (argc >= PROCESS_ARGV_MAX) return -E2BIG;
        
        char *slot = storage + (uint64_t)argc * PROCESS_ARG_LEN;
        int len = syscall_strncpy_from_user(slot, (const char *)uptr, PROCESS_ARG_LEN);
        if (len < 0) return (len == -ENAMETOOLONG) ? -E2BIG : len;
        ptrs[argc++] = slot;
    }
    ptrs[argc] = NULL;
    return argc;
}

/* ============ Privilege Check ============ */

static int current_priv = PRIV_USER;

int syscall_has_priv(int level) {
    return current_priv >= level;
}

int syscall_elevate(void) {
    /* TODO: Implement proper elevation check */
    current_priv = PRIV_SYSTEM;
    return 0;
}

/* ============ Syscall Implementations ============ */

/* Process Control */

int64_t sys_exit_impl(uint64_t code, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    process_exit((int)code);
    return 0;  /* Never reached */
}

int64_t sys_sleep_impl(uint64_t ms, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    /* NOTE: Debug prints removed - corrupted syscall return path */
    
    process_sleep((uint32_t)ms);
    return 0;
}

int64_t sys_time_impl(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return pit_get_ticks();
}

int64_t sys_yield_impl(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    process_yield();
    return 0;
}

int64_t sys_getpid_impl(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    process_t *proc = process_current();
    return proc ? proc->pid : -1;
}

int64_t sys_getppid_impl(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    process_t *proc = process_current();
    return proc ? proc->ppid : -1;
}

int64_t sys_fork_impl(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return process_fork();
}

int64_t sys_exec_impl(uint64_t path_ptr, uint64_t argv_ptr, uint64_t envp_ptr, uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    
    (void)envp_ptr;  /* Environment is not supported yet */
    
    /* Relative paths resolve against the caller's working directory */
    char path[NX_PATH_MAX];
    int prc = nx_path_from_user(process_current(), (const char *)path_ptr, path);
    if (prc < 0) return prc;
    
    /* Arguments are copied into kernel memory before the old image goes away */
    char *storage = (char *)kmalloc(PROCESS_ARGV_MAX * PROCESS_ARG_LEN);
    if (!storage) return -ENOMEM;
    const char *argv[PROCESS_ARGV_MAX + 1];
    int argc = copy_user_argv(argv_ptr, storage, argv);
    if (argc < 0) {
        kfree(storage);
        return argc;
    }
    
    /* Only returns on failure; on success exec frees storage itself */
    int ret = process_exec_owned(path, argc ? (char *const *)argv : NULL, storage);
    kfree(storage);
    return ret;
}

/*
 * int32_t sys_spawn(const char *path, char *const argv[], uint32_t flags)
 *
 * Start a program from disk as a new process with its own address space,
 * running alongside the caller. Returns the child's PID or a negative errno.
 * flags: SPAWN_WAITABLE keeps the child for sys_wait(); otherwise the child
 * is detached and freed as soon as it exits.
 */
int64_t sys_spawn_impl(uint64_t path_ptr, uint64_t argv_ptr, uint64_t flags,
                       uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    
    if (flags & ~(uint64_t)SPAWN_WAITABLE) return -EINVAL;
    
    /* Relative paths resolve against the caller's working directory */
    char path[NX_PATH_MAX];
    int prc = nx_path_from_user(process_current(), (const char *)path_ptr, path);
    if (prc < 0) return prc;
    
    char *storage = (char *)kmalloc(PROCESS_ARGV_MAX * PROCESS_ARG_LEN);
    if (!storage) return -ENOMEM;
    const char *argv[PROCESS_ARGV_MAX + 1];
    int argc = copy_user_argv(argv_ptr, storage, argv);
    if (argc < 0) {
        kfree(storage);
        return argc;
    }
    
    process_t *caller = process_current();
    serial_puts("[SYSCALL] spawn '");
    serial_puts(path);
    serial_puts("' requested by PID ");
    serial_dec(caller ? caller->pid : 0);
    serial_puts("\n");
    
    uint32_t pflags = (flags & SPAWN_WAITABLE) ? 0 : PROC_FLAG_DETACHED;
    int32_t pid = process_spawn_file(path, argc, argc ? argv : NULL, pflags);
    kfree(storage);
    return pid;
}

int64_t sys_wait_impl(uint64_t pid, uint64_t status_ptr, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    
    int status = 0;
    int32_t result = process_wait((int32_t)pid, &status);
    if (result < 0) return -ECHILD;     /* no such child (was -1) */
    
    if (result >= 0 && status_ptr) {
        if (syscall_copy_to_user((void *)status_ptr, &status, sizeof(int)) != 0) {
            return -EFAULT;
        }
    }
    
    return result;
}

/* Memory */

/*
 * void *sys_brk(void *addr)
 *
 * Per-process program break. addr == 0 queries the current break. Growing
 * maps fresh zero-filled pages into the caller's address space on demand;
 * the reserve ends at heap_max (64MB, or earlier if it would reach the
 * stack). Shrinking unmaps the whole pages above the new break and gives
 * them back to the system (K2); growing again maps fresh zeroed pages.
 * Returns the new (page-aligned) break or a negative errno.
 */
int64_t sys_brk_impl(uint64_t addr, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    
    process_t *proc = process_current();
    if (!proc || !proc->as || proc->heap_start == 0) {
        serial_puts("[BRK] ERROR: caller has no user heap\n");
        return -ENOMEM;
    }
    
    if (addr == 0) {
        return (int64_t)proc->heap_end;
    }
    if (addr < proc->heap_start) {
        return -EINVAL;
    }
    if (addr > proc->heap_max) {
        serial_puts("[BRK] PID ");
        serial_dec(proc->pid);
        serial_puts(": request exceeds heap reserve\n");
        return -ENOMEM;
    }
    
    uint64_t aligned = (addr + 4095) & ~4095ULL;
    if (aligned > proc->heap_mapped) {
        if (addrspace_map_alloc(proc->as, proc->heap_mapped, aligned - proc->heap_mapped,
                                AS_MAP_WRITE) != 0) {
            serial_puts("[BRK] PID ");
            serial_dec(proc->pid);
            serial_puts(": out of memory\n");
            return -ENOMEM;
        }
        proc->heap_mapped = aligned;
    } else if (aligned < proc->heap_mapped) {
        /* heap_start and aligned are page aligned (the ELF loader rounds
         * the break up), so only heap pages are released */
        int64_t freed = addrspace_unmap_range(proc->as, aligned, proc->heap_mapped - aligned);
        if (freed < 0) {
            serial_puts("[BRK] PID ");
            serial_dec(proc->pid);
            serial_puts(": cannot release heap pages (bad range); keeping them\n");
        } else {
            proc->heap_mapped = aligned;
            if ((uint64_t)freed * 4096ULL >= (1ULL << 20)) {
                serial_puts("[BRK] PID ");
                serial_dec(proc->pid);
                serial_puts(": returned ");
                serial_dec((uint64_t)freed * 4096ULL / 1024ULL);
                serial_puts(" KB to the system\n");
            }
        }
    }
    
    proc->heap_end = aligned;
    return (int64_t)aligned;
}

/* File I/O, metadata and working directory: core/nx_file.c
 * (docs/kernel/proposals/beta-process-abi.md, sections 4 and 6). */

/* System Info */

int64_t sys_info_impl(uint64_t info_ptr, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    
    sysinfo_t info;
    sc_zero(&info, sizeof(info));
    sc_strcpy(info.os_name, "NeolyxOS", 32);
    sc_strcpy(info.os_version, "1.0.0", 32);
    sc_strcpy(info.arch, "x86_64", 16);
    info.uptime_ms = pit_get_ticks() * 1000 / PIT_TICK_RATE;
    
    pmm_stats_t stats;
    pmm_get_stats(&stats);
    info.total_memory = stats.total_memory;
    info.free_memory = stats.free_memory;
    info.num_cpus = 1;
    info.num_processes = nx_proc_count();
    
    if (syscall_copy_to_user((void *)info_ptr, &info, sizeof(info)) != 0) {
        return -EFAULT;
    }
    
    return 0;
}

/* System Control: reboot (100), shutdown (101)
 * Spec: docs/kernel/proposals/shutdown-flush.md (approved 2026-12-07) */

/* Checks shared by both calls. Returns 0 to go ahead, or -errno. */
static int64_t power_request_check(const char *what, uint64_t flags) {
    process_t *proc = process_current();
    if (!proc || !(proc->flags & PROC_FLAG_SYSTEM)) {
        serial_puts("[POWER] ");
        serial_puts(what);
        serial_puts(" refused: caller is not a system process\n");
        return -EPERM;
    }
    if (flags & ~(uint64_t)NX_POWER_VALID) {
        serial_puts("[POWER] ");
        serial_puts(what);
        serial_puts(" refused: unknown flags\n");
        return -EINVAL;
    }
    return 0;
}

/* Put every volume on its disk. Returns 0 to go on, -EIO to stop. */
static int64_t power_flush(const char *what, uint64_t flags) {
    vfs_sync_report_t rep;
    int rc = vfs_sync_all(&rep);
    if (rc == VFS_OK) return 0;
    serial_puts("[POWER] ");
    serial_puts(what);
    if (flags & NX_POWER_FORCE) {
        serial_puts(": flush FAILED (first: ");
        serial_puts(rep.first_failed);
        serial_puts("); going ahead because NX_POWER_FORCE is set\n");
        return 0;
    }
    serial_puts(": flush FAILED (first: ");
    serial_puts(rep.first_failed);
    serial_puts("); nothing turned off\n");
    return -EIO;
}

int64_t sys_reboot_impl(uint64_t flags, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    int64_t rc = power_request_check("restart", flags);
    if (rc != 0) return rc;
    serial_puts("[POWER] Restart requested: saving files\n");
    rc = power_flush("restart", flags);
    if (rc != 0) return rc;
    acpi_power_reset();             /* does not return */
}

int64_t sys_shutdown_impl(uint64_t flags, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    int64_t rc = power_request_check("shut down", flags);
    if (rc != 0) return rc;
    serial_puts("[POWER] Shut down requested: saving files\n");
    rc = power_flush("shut down", flags);
    if (rc != 0) return rc;
    acpi_power_off();               /* does not return */
}

/* ============ NXGame Bridge Syscalls ============ */
/* System processes only (core/nx_display.h): sessions take over the screen,
 * and the handles are global slots with no owner. Games draw in a window. */

/* External NXGame Bridge functions */
extern int nxgame_init(void);
extern void *nxgame_session_create(int type, uint32_t caps, void *quotas);
extern int nxgame_session_destroy(void *session);
extern const uint32_t g_nxgame_quotas_size;
extern const uint32_t g_nxgame_buffer_size;
extern int nxgame_session_start(void *session);
extern int nxgame_session_stop(void *session);
extern int nxgame_gpu_acquire(void *session);
extern void nxgame_gpu_release(void *session);
extern void *nxgame_gpu_get_buffer(void *session);
extern void nxgame_buffer_hide_addresses(void *buffer);
extern int nxgame_gpu_present(void *session, int wait_vsync);
extern int nxgame_audio_acquire(void *session, uint32_t sample_rate, uint32_t channels, uint32_t buffer_frames);
extern void nxgame_audio_release(void *session);
extern int nxgame_input_acquire(void *session, uint32_t types);
extern void nxgame_input_release(void *session);
extern int nxgame_input_poll(void *session, void *state);

/* Active sessions table (per-process, max 4) */
static void *nxgame_sessions[4] = {NULL, NULL, NULL, NULL};

/* Find free session slot */
static int find_free_session_slot(void) {
    for (int i = 0; i < 4; i++) {
        if (nxgame_sessions[i] == NULL) return i;
    }
    return -1;
}

/* Validate session handle */
static void *get_session(int handle) {
    if (handle < 0 || handle >= 4) return NULL;
    return nxgame_sessions[handle];
}

int64_t sys_nxgame_create_impl(uint64_t type, uint64_t caps, uint64_t quotas_ptr, uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    if (nx_display_require_system(SYS_NXGAME_CREATE) != 0) return -EPERM;
    
    serial_puts("[SYSCALL] nxgame_create type=");
    serial_dec(type);
    serial_puts("\n");
    
    int slot = find_free_session_slot();
    if (slot < 0) {
        return -EMFILE;  /* Too many sessions */
    }
    
    /* Quotas come from user memory: copy them in before the bridge reads them */
    void *quotas = NULL;
    if (quotas_ptr) {
        if (g_nxgame_quotas_size == 0 || g_nxgame_quotas_size > 4096) {
            return -EINVAL;
        }
        quotas = kmalloc(g_nxgame_quotas_size);
        if (!quotas) {
            return -ENOMEM;
        }
        if (syscall_copy_from_user(quotas, (const void *)quotas_ptr, g_nxgame_quotas_size) != 0) {
            kfree(quotas);
            return -EFAULT;
        }
    }
    void *session = nxgame_session_create((int)type, (uint32_t)caps, quotas);
    if (quotas) {
        kfree(quotas);  /* the session keeps its own copy */
    }
    if (!session) {
        return -ENOMEM;
    }
    
    nxgame_sessions[slot] = session;
    return slot;  /* Return handle */
}

int64_t sys_nxgame_destroy_impl(uint64_t handle, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    if (nx_display_require_system(SYS_NXGAME_DESTROY) != 0) return -EPERM;
    
    void *session = get_session((int)handle);
    if (!session) {
        return -EBADF;
    }
    
    int ret = nxgame_session_destroy(session);
    nxgame_sessions[handle] = NULL;
    return ret;
}

int64_t sys_nxgame_start_impl(uint64_t handle, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    if (nx_display_require_system(SYS_NXGAME_START) != 0) return -EPERM;
    
    void *session = get_session((int)handle);
    if (!session) {
        return -EBADF;
    }
    
    return nxgame_session_start(session);
}

int64_t sys_nxgame_stop_impl(uint64_t handle, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    if (nx_display_require_system(SYS_NXGAME_STOP) != 0) return -EPERM;
    
    void *session = get_session((int)handle);
    if (!session) {
        return -EBADF;
    }
    
    return nxgame_session_stop(session);
}

int64_t sys_nxgame_gpu_acquire_impl(uint64_t handle, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    if (nx_display_require_system(SYS_NXGAME_GPU_ACQUIRE) != 0) return -EPERM;
    
    void *session = get_session((int)handle);
    if (!session) {
        return -EBADF;
    }
    
    return nxgame_gpu_acquire(session);
}

int64_t sys_nxgame_gpu_release_impl(uint64_t handle, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    if (nx_display_require_system(SYS_NXGAME_GPU_RELEASE) != 0) return -EPERM;
    
    void *session = get_session((int)handle);
    if (!session) {
        return -EBADF;
    }
    
    nxgame_gpu_release(session);
    return 0;
}

int64_t sys_nxgame_gpu_present_impl(uint64_t handle, uint64_t wait_vsync, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    if (nx_display_require_system(SYS_NXGAME_GPU_PRESENT) != 0) return -EPERM;
    
    void *session = get_session((int)handle);
    if (!session) {
        return -EBADF;
    }
    
    return nxgame_gpu_present(session, (int)wait_vsync);
}

int64_t sys_nxgame_audio_impl(uint64_t handle, uint64_t cmd, uint64_t arg1, uint64_t arg2, uint64_t arg3) {
    if (nx_display_require_system(SYS_NXGAME_AUDIO) != 0) return -EPERM;
    void *session = get_session((int)handle);
    if (!session) {
        return -EBADF;
    }
    
    switch (cmd) {
        case 0:  /* Acquire */
            return nxgame_audio_acquire(session, (uint32_t)arg1, (uint32_t)arg2, (uint32_t)arg3);
        case 1:  /* Release */
            nxgame_audio_release(session);
            return 0;
        default:
            return -EINVAL;
    }
}

int64_t sys_nxgame_input_impl(uint64_t handle, uint64_t state_ptr, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    if (nx_display_require_system(SYS_NXGAME_INPUT) != 0) return -EPERM;
    
    void *session = get_session((int)handle);
    if (!session) {
        return -EBADF;
    }
    
    if (!state_ptr) {
        return -EFAULT;
    }
    
    /* Validate user pointer */
    if (syscall_validate_ptr((void *)state_ptr, 512, 1) != 0) {
        return -EFAULT;
    }
    
    return nxgame_input_poll(session, (void *)state_ptr);
}

int64_t sys_nxgame_get_buffer_impl(uint64_t handle, uint64_t buf_info_ptr, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    if (nx_display_require_system(SYS_NXGAME_GET_BUFFER) != 0) return -EPERM;
    
    void *session = get_session((int)handle);
    if (!session) {
        return -EBADF;
    }
    
    void *buffer = nxgame_gpu_get_buffer(session);
    if (!buffer) {
        return -ENODEV;
    }
    
    /* Copy buffer info to user: 64 bytes, nxgame_buffer_t first, the rest
     * zero, and without the kernel's addresses (user mode cannot use them).
     * The kernel struct is smaller than 64 bytes and lives inside the
     * session, so copying 64 bytes straight from it would hand out the
     * session fields that follow it. */
    _Alignas(8) uint8_t info[64];
    sc_zero(info, sizeof(info));
    uint32_t n = g_nxgame_buffer_size < sizeof(info) ? g_nxgame_buffer_size : (uint32_t)sizeof(info);
    const uint8_t *src = (const uint8_t *)buffer;
    for (uint32_t i = 0; i < n; i++) info[i] = src[i];
    nxgame_buffer_hide_addresses(info);
    if (syscall_copy_to_user((void *)buf_info_ptr, info, sizeof(info)) != 0) {
        return -EFAULT;
    }
    
    return 0;
}

/* ============ Socket Syscalls ============ */

/* External socket API from TCP/IP stack */
extern int socket_create(int type, int protocol);
extern int socket_bind(int fd, void *addr);
extern int socket_listen(int fd, int backlog);
extern int socket_accept(int fd, void *addr);
extern int socket_connect(int fd, void *addr);
extern int socket_send(int fd, const void *data, uint32_t len);
extern int socket_recv(int fd, void *buf, uint32_t len);
extern int socket_close(int fd);

int64_t sys_socket_impl(uint64_t type, uint64_t protocol, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    return socket_create((int)type, (int)protocol);
}

int64_t sys_bind_impl(uint64_t fd, uint64_t addr_ptr, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    if (syscall_validate_ptr((void *)addr_ptr, 16, 0) != 0) {
        return -EFAULT;
    }
    return socket_bind((int)fd, (void *)addr_ptr);
}

int64_t sys_listen_impl(uint64_t fd, uint64_t backlog, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    return socket_listen((int)fd, (int)backlog);
}

int64_t sys_accept_impl(uint64_t fd, uint64_t addr_ptr, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    if (addr_ptr && syscall_validate_ptr((void *)addr_ptr, 16, 1) != 0) {
        return -EFAULT;
    }
    return socket_accept((int)fd, (void *)addr_ptr);
}

int64_t sys_connect_impl(uint64_t fd, uint64_t addr_ptr, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    if (syscall_validate_ptr((void *)addr_ptr, 16, 0) != 0) {
        return -EFAULT;
    }
    return socket_connect((int)fd, (void *)addr_ptr);
}

int64_t sys_send_impl(uint64_t fd, uint64_t data_ptr, uint64_t len, uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    if (syscall_validate_ptr((void *)data_ptr, len, 0) != 0) {
        return -EFAULT;
    }
    return socket_send((int)fd, (void *)data_ptr, (uint32_t)len);
}

int64_t sys_recv_impl(uint64_t fd, uint64_t buf_ptr, uint64_t len, uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    if (syscall_validate_ptr((void *)buf_ptr, len, 1) != 0) {
        return -EFAULT;
    }
    return socket_recv((int)fd, (void *)buf_ptr, (uint32_t)len);
}

int64_t sys_closesock_impl(uint64_t fd, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    return socket_close((int)fd);
}

/* fb.* (120-122, 148): core/nx_fb.c
 * cursor.* (128, 168): core/nx_cursor.c
 * input.* (123-124): core/nx_input.c */

/* ============ Debug Syscalls ============ */

int64_t sys_debug_print_impl(uint64_t str_ptr, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    
    char kbuf[256];
    
    /* Use strncpy to copy from user space (handles validation) */
    int len = syscall_strncpy_from_user(kbuf, (const char *)str_ptr, sizeof(kbuf));
    
    if (len < 0) {
        serial_puts("[SYSCALL] DEBUG_PRINT FAULT: ptr=");
        serial_hex64(str_ptr);
        serial_puts("\n");
        return -EFAULT;
    }
    
    /* Ensure null termination and print */
    kbuf[sizeof(kbuf) - 1] = '\0';
    serial_puts(kbuf);
    
    return 0;
}

/* ============ RTC Syscalls (Real-Time Clock) ============ */

/* External RTC functions */
extern void rtc_read_time(void *time);
extern void rtc_write_time(const void *time);
extern uint64_t rtc_get_unix_time(void);

/* RTC time structure (must match drivers/rtc.h) */
typedef struct {
    uint16_t year;
    uint8_t  month;
    uint8_t  day;
    uint8_t  hour;
    uint8_t  minute;
    uint8_t  second;
    uint8_t  weekday;
} __attribute__((packed)) rtc_time_syscall_t;

int64_t sys_rtc_get_impl(uint64_t time_ptr, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    
    if (!time_ptr) return -EINVAL;
    
    if (syscall_validate_ptr((void *)time_ptr, sizeof(rtc_time_syscall_t), 1) != 0) {
        return -EFAULT;
    }
    
    rtc_time_syscall_t time;
    sc_zero(&time, sizeof(time));   /* packed, but zeroed in case rtc_read_time stops early */
    rtc_read_time(&time);
    
    if (syscall_copy_to_user((void *)time_ptr, &time, sizeof(time)) != 0) {
        return -EFAULT;
    }
    
    return 0;
}

int64_t sys_rtc_set_impl(uint64_t time_ptr, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    
    /* Requires system privilege */
    if (!syscall_has_priv(PRIV_SYSTEM)) {
        return -EPERM;
    }
    
    if (!time_ptr) return -EINVAL;
    
    if (syscall_validate_ptr((void *)time_ptr, sizeof(rtc_time_syscall_t), 0) != 0) {
        return -EFAULT;
    }
    
    rtc_time_syscall_t time;
    if (syscall_copy_from_user(&time, (void *)time_ptr, sizeof(time)) != 0) {
        return -EFAULT;
    }
    
    rtc_write_time(&time);
    return 0;
}

int64_t sys_rtc_unix_impl(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return (int64_t)rtc_get_unix_time();
}

/* ============ Syscall Dispatch ============ */

int64_t syscall_handler(uint64_t num, uint64_t arg1, uint64_t arg2,
                        uint64_t arg3, uint64_t arg4, uint64_t arg5) {
    /* Debug trace - log first 50 syscalls - DISABLED for clarity */
    /* static int sc_count = 0;
    if (sc_count < 50) {
        serial_puts("[SYSCALL] #");
        serial_dec(++sc_count);
        serial_puts(" num=");
        serial_dec(num);
        serial_puts("\n");
    } */
    
    /* Use new dynamic syscall dispatch system */
    return nx_syscall_dispatch(num, arg1, arg2, arg3, arg4, arg5);
}

/* ============ Initialization ============ */

void syscall_init(void) {
    /* Initialize new dynamic syscall system */
    nx_syscall_init();
    
    /* Set up x86_64 SYSCALL/SYSRET MSRs */
    syscall_msr_init();
    syscall_enable();
}

void syscall_trace(uint64_t num, uint64_t ret) {
    serial_puts("[TRACE] syscall ");
    serial_dec(num);
    serial_puts(" = ");
    serial_dec(ret);
    serial_puts("\n");
}
