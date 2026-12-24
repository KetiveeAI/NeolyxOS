/*
 * NeolyxOS System Call Interface
 * 
 * STABLE ABI - DO NOT BREAK ONCE PUBLISHED
 * 
 * Mechanism: SYSCALL/SYSRET (x86_64)
 * 
 * Register Convention:
 *   RAX  → syscall number
 *   RDI  → arg1
 *   RSI  → arg2
 *   RDX  → arg3
 *   R10  → arg4 (RCX clobbered by SYSCALL)
 *   R8   → arg5
 *   R9   → arg6
 *   RAX  ← return value
 * 
 * Error Convention:
 *   RAX < 0 → -errno
 * 
 * Copyright (c) 2025 KetiveeAI. All rights reserved.
 * See LICENSE.md for terms.
 */

#ifndef NEOLYX_SYSCALL_H
#define NEOLYX_SYSCALL_H

#include <stdint.h>
#include <stddef.h>

/* ============ Syscall Numbers ============ */
/* STABLE: Once published, these numbers NEVER change */
/* Allocation: docs/kernel/syscall-registry.md is the only place numbers are
 * allocated. Add defines only inside your stream's block, in number order. */

/* Process Control */
#define SYS_EXIT        1   /* void sys_exit(int code) */
#define SYS_SLEEP       2   /* int sys_sleep(uint32_t ms) */
#define SYS_TIME        3   /* uint64_t sys_time(void) */
#define SYS_YIELD       4   /* void sys_yield(void) */
#define SYS_GETPID      5   /* int32_t sys_getpid(void) */
#define SYS_GETPPID     6   /* int32_t sys_getppid(void) */
#define SYS_FORK        7   /* int32_t sys_fork(void) */
#define SYS_EXEC        8   /* int sys_exec(const char* path, char** argv, char** envp) */
#define SYS_WAIT        9   /* int32_t sys_wait(int32_t pid, int* status) */

/* Memory Management */
#define SYS_BRK         10  /* void* sys_brk(void* addr) */
/* --- S3: Kernel process, file and terminal (11-12) --- */
#define SYS_MMAP        11  /* void* mmap(uint64_t hint=0, uint64_t len, uint32_t prot, uint32_t flags=NX_MAP_ANON) */
#define SYS_MUNMAP      12  /* int munmap(uint64_t addr, uint64_t len); core/nx_file.h */
#define SYS_SPAWN       13  /* int32_t sys_spawn(const char* path, char** argv, uint32_t flags) */

/* sys_spawn flags */
#define SPAWN_WAITABLE  0x1 /* Keep the child for sys_wait(); default is detached */

/* --- S3: Kernel process, file and terminal (14-19: dup, dup2, pipe, spawn_ex) --- */
/* Descriptors: core/nx_file.h, beta-process-abi.md section 6 */
#define SYS_DUP         14  /* int32_t sys_dup(int32_t fd) */
#define SYS_DUP2        15  /* int32_t sys_dup2(int32_t fd, int32_t new_fd) */
#define SYS_PIPE        16  /* int sys_pipe(int32_t fds[2], uint32_t flags) */
#define SYS_SPAWN_EX    17  /* int32_t sys_spawn_ex(const nx_spawn_args_t *args), core/nx_proc.h */
#define SYS_FD_CTL      18  /* int64_t sys_fd_ctl(int32_t fd, uint32_t cmd, uint64_t arg) */
#define SYS_WAIT_EX     19  /* int32_t sys_wait_ex(int32_t pid, int32_t *status, uint32_t flags) */

/* File I/O (VFS-backed) */
#define SYS_OPEN        20  /* int sys_open(const char* path, int flags, int mode) */
#define SYS_CLOSE       21  /* int sys_close(int fd) */
#define SYS_READ        22  /* ssize_t sys_read(int fd, void* buf, size_t count) */
#define SYS_WRITE       23  /* ssize_t sys_write(int fd, const void* buf, size_t count) */
#define SYS_SEEK        24  /* off_t sys_seek(int fd, off_t offset, int whence) */
#define SYS_STAT        25  /* int sys_stat(const char* path, struct stat* st) */
/* --- S3: Kernel process, file and terminal (26-29: fstat, unlink, ftruncate) --- */
#define SYS_FSTAT       26  /* int sys_fstat(int32_t fd, stat_t* st) */
#define SYS_UNLINK      27  /* int sys_unlink(const char* path) - files only */
#define SYS_FTRUNCATE   28  /* int sys_ftruncate(int32_t fd, uint64_t length) */

/* Directory Operations */
#define SYS_READDIR     30  /* int sys_readdir(int fd, struct dirent* entry) */
#define SYS_MKDIR       31  /* int sys_mkdir(const char* path, int mode) */
#define SYS_RMDIR       32  /* int sys_rmdir(const char* path) - directories only */
#define SYS_CHDIR       33  /* int sys_chdir(const char* path) */
#define SYS_GETCWD      34  /* int sys_getcwd(char* buf, size_t size) */
#define SYS_RENAME      35  /* int sys_rename(const char* old_path, const char* new_path) */

/* --- S3: Kernel process, file and terminal (36-39: fsync, statfs) --- */
#define SYS_FSYNC       36  /* int sys_fsync(int32_t fd) - data and directory entry on the device */
#define SYS_STATFS      37  /* int sys_statfs(const char *path, nx_statfs_t *buf), core/nx_file.h */

/* Networking / Sockets */
#define SYS_SOCKET      40  /* int sys_socket(int type, int protocol) */
#define SYS_BIND        41  /* int sys_bind(int fd, sockaddr_in_t* addr) */
#define SYS_LISTEN      42  /* int sys_listen(int fd, int backlog) */
#define SYS_ACCEPT      43  /* int sys_accept(int fd, sockaddr_in_t* addr) */
#define SYS_CONNECT     44  /* int sys_connect(int fd, sockaddr_in_t* addr) */
#define SYS_SEND        45  /* ssize_t sys_send(int fd, void* buf, size_t len) */
#define SYS_RECV        46  /* ssize_t sys_recv(int fd, void* buf, size_t len) */
#define SYS_CLOSESOCK   47  /* int sys_closesock(int fd) */

/* --- N: Networking (48-49: socket options or poll) --- */
/* Beta ABI batch, awaiting owner sign-off. Types: core/nx_sock.h */
#define SYS_SOCK_SETOPT 48  /* int sys_sock_setopt(int fd, uint32_t name, uint32_t value) */
#define SYS_SOCK_POLL   49  /* int sys_sock_poll(nx_sock_pollfd_t *fds, uint32_t count, uint32_t timeout_ms) */

/* System Information */
#define SYS_INFO        50  /* int sys_info(struct sysinfo* info) */
/* --- S3: Kernel process, file and terminal (51-56: uname, proc.list, sys.stats, proc.kill, proc.setprio) --- */
/* Types: core/nx_proc.h */
#define SYS_UNAME        51 /* int sys_uname(nx_uname_t *buf) */
#define SYS_SYS_STATS    52 /* int sys_sys_stats(nx_sys_stats_t *buf, uint32_t size) */
#define SYS_PROC_LIST    53 /* int32_t sys_proc_list(nx_proc_entry_t *buf, uint32_t max, uint32_t entry_size) */
#define SYS_PROC_INFO    54 /* int sys_proc_info(uint32_t pid, nx_proc_entry_t *buf, uint32_t entry_size) */
#define SYS_PROC_KILL    55 /* int sys_proc_kill(uint32_t pid, uint32_t mode, uint32_t grace_ms) */
#define SYS_PROC_SETPRIO 56 /* int sys_proc_setprio(uint32_t pid, uint32_t level) */

/* --- S6: Crypto, TLS and HTTP (57: random.get) --- */
/* Beta ABI batch, awaiting owner sign-off. Spec: docs/kernel/proposals/random.md */
#define SYS_RANDOM_GET  57  /* int64_t sys_random_get(void *buf, uint64_t len, uint32_t flags) */

/* --- S3: Kernel process, file and terminal (58-69: spares, PTY 60-67) --- */

/* Pseudo-terminals (beta-process-abi.md section 8, core/nx_pty.h). PTY ends
 * are fds: read (22), write (23) and close (21) work on them. 66-69 spare. */
#define SYS_PTY_OPEN     60  /* int sys_pty_open(int32_t fds[2], uint32_t flags) */
#define SYS_PTY_SET_SIZE 61  /* int sys_pty_set_size(int32_t fd, const nx_pty_size_t *size) */
#define SYS_PTY_GET_SIZE 62  /* int sys_pty_get_size(int32_t fd, nx_pty_size_t *size) */
#define SYS_PTY_SET_MODE 63  /* int sys_pty_set_mode(int32_t fd, uint32_t mode) */
#define SYS_PTY_GET_MODE 64  /* int64_t sys_pty_get_mode(int32_t fd) */
#define SYS_PTY_SET_FG   65  /* int sys_pty_set_fg(int32_t fd, uint32_t job) */

/* 70-89: unallocated (threads and later work, not in the beta) */

/* --- S3: Kernel process, file and terminal (90-99: process capabilities) --- */

/* System Control (requires SYS privilege) */
#define SYS_REBOOT      100 /* int64_t sys_reboot(uint32_t flags) - system processes; core/nx_power.h */
#define SYS_FS_RECLAIM  104 /* int64_t sys_fs_reclaim(const char *path, uint64_t from) - system processes; docs/kernel/proposals/fs-reclaim.md */
#define SYS_SHUTDOWN    101 /* int64_t sys_shutdown(uint32_t flags) - system processes; core/nx_power.h */
/* --- S9: Platform and boot (102-109: mount, umount, power, boot volume) --- */
#define SYS_MOUNT       102 /* int sys_mount(...) - SYS ONLY */
#define SYS_UMOUNT      103 /* int sys_umount(const char* path) - SYS ONLY */

#define SYS_NXGAME_CREATE       110 /* Create NXGame session */
#define SYS_NXGAME_DESTROY      111 /* Destroy NXGame session */
#define SYS_NXGAME_START        112 /* Start exclusive mode */
#define SYS_NXGAME_STOP         113 /* Stop exclusive mode */
#define SYS_NXGAME_GPU_ACQUIRE  114 /* Acquire exclusive GPU */
#define SYS_NXGAME_GPU_RELEASE  115 /* Release GPU */
#define SYS_NXGAME_GPU_PRESENT  116 /* Present frame (flip) */
#define SYS_NXGAME_AUDIO        117 /* Audio control */
#define SYS_NXGAME_INPUT        118 /* Poll raw input */
#define SYS_NXGAME_GET_BUFFER   119 /* Get framebuffer info */

/* ============ Framebuffer Syscalls (for userspace desktop) ============ */
/* These enable proper kernel/userspace separation for the desktop shell */
#define SYS_FB_MAP              120 /* int sys_fb_map(fb_info_t* info) - Screen info, returns 1; no address (system only) */
#define SYS_FB_INFO             121 /* int sys_fb_info(fb_info_t* info) - Get framebuffer info (base_addr 0 for apps) */
#define SYS_FB_FLIP             122 /* int sys_fb_flip(const void* back) - Copy a whole frame (system only) */

/* ============ Input Syscalls (for userspace desktop) ============ */
#define SYS_INPUT_POLL          123 /* int sys_input_poll(input_event_t* events, int max) (system only) */
#define SYS_INPUT_REGISTER      124 /* int sys_input_register(uint32_t types) (system only) */

/* --- S1: Window server, input and display security (125-126) --- */

/* ============ Debug Syscalls ============ */
#define SYS_DEBUG_PRINT         127 /* void sys_debug_print(const char* msg) - Print to serial */

/* ============ Cursor Syscalls (kernel cursor compositor) ============ */
#define SYS_CURSOR_SET          128 /* int sys_cursor_set(int x, int y, int visible) (system only); 0, or NX_CURSOR_SOFTWARE (core/nx_fb.h) */

/* --- S1: Window server, input and display security (129) --- */

/* ============ RTC Syscalls (Real-Time Clock) ============ */
#define SYS_RTC_GET             130 /* int sys_rtc_get(rtc_time_t* time) - Get real time */
#define SYS_RTC_SET             131 /* int sys_rtc_set(rtc_time_t* time) - Set real time */
#define SYS_RTC_UNIX            132 /* uint64_t sys_rtc_unix(void) - Get Unix timestamp */

/* --- N: Networking (133-139) --- */
/* ============ Network Status (ABI v1.4, core/nx_net.h) ============ */
#define SYS_NET_IF_LIST         133 /* int sys_net_if_list(nx_net_if_info_t *buf, uint32_t cap, uint32_t elem_size) */
/* Beta ABI batch, awaiting owner sign-off. Types: core/nx_sock.h */
#define SYS_NET_RESOLVE         134 /* int sys_net_resolve(const char *name, uint32_t len, uint8_t (*out)[4], uint32_t cap, uint32_t timeout_ms) */

/* ============ Handles, Shared Memory and IPC (ABI v1.1) ============ */
/* Spec: docs/desktop/proposals/kernel-shm-ipc.md. Types: core/nx_ipc.h.
 * 148 (fb.flip_rects, ABI v1.2) is in core/nx_fb.h and
 * docs/desktop/proposals/nxserver-window-protocol.md. */
#define SYS_HANDLE_CLOSE        140 /* int sys_handle_close(nx_handle_t h) */
#define SYS_SHM_CREATE          141 /* nx_handle_t sys_shm_create(uint64_t size, uint32_t flags) */
#define SYS_SHM_MAP             142 /* void *sys_shm_map(nx_handle_t h, uint32_t prot, uint64_t *out_size) */
#define SYS_SHM_UNMAP           143 /* int sys_shm_unmap(void *addr) */
#define SYS_CHAN_CREATE         144 /* int sys_chan_create(nx_handle_t out[2], uint32_t flags) */
#define SYS_CHAN_SEND           145 /* int sys_chan_send(nx_handle_t h, const nx_chan_msg_t *msg) */
#define SYS_CHAN_RECV           146 /* int sys_chan_recv(nx_handle_t h, nx_chan_msg_t *msg) */
#define SYS_OBJ_WAIT            147 /* int sys_obj_wait(nx_wait_item_t *items, uint32_t count, uint64_t timeout_ms) */
#define SYS_FB_FLIP_RECTS       148 /* int sys_fb_flip_rects(const void *src, const nx_fb_rect_t *rects, uint32_t count) */
#define SYS_HANDLE_DUP          149 /* nx_handle_t sys_handle_dup(nx_handle_t h, uint32_t rights) */
#define SYS_PORT_LISTEN         150 /* nx_handle_t sys_port_listen(const char *name, uint32_t flags) */
#define SYS_PORT_CONNECT        151 /* nx_handle_t sys_port_connect(const char *name, uint32_t flags) */
#define SYS_PORT_ACCEPT         152 /* nx_handle_t sys_port_accept(nx_handle_t port, uint32_t *out_pid) */

/* ============ App Classes and Memory Pressure (ABI v1.3, core/nx_mem.h) ============ */
#define SYS_PROC_SET_CLASS      153 /* int sys_proc_set_class(uint32_t pid, uint32_t cls) */
#define SYS_MEM_PRESSURE_OPEN   154 /* nx_handle_t sys_mem_pressure_open(uint32_t flags) */
#define SYS_MEM_PRESSURE_READ   155 /* int sys_mem_pressure_read(nx_handle_t h) */
#define SYS_MEM_STATS           156 /* int sys_mem_stats(nx_mem_stats_t *buf, uint32_t size) */

/* --- S1: Window server, input and display security (157-167) --- */

/* --- S9: Platform and boot (168-175: display backend, GPU) --- */
/* NXGPU G3.3 hardware cursor; constants in core/nx_fb.h */
#define SYS_CURSOR_IMAGE        168 /* int sys_cursor_image(const uint32_t *pixels, uint32_t size, uint32_t hot) */

/* 176-255: unallocated; ask S10 (docs/kernel/syscall-registry.md) */

/* Maximum syscall number */
#define SYS_MAX         256 /* must equal NX_SYSCALL_MAX in core/nx_abi.h */

/* ============ Error Codes ============ */
/* POSIX-compatible */

#define EPERM           1   /* Operation not permitted */
#define ENOENT          2   /* No such file or directory */
#define ESRCH           3   /* No such process */
#define EINTR           4   /* Interrupted syscall */
#define EIO             5   /* I/O error */
#define ENXIO           6   /* No such device */
#define E2BIG           7   /* Argument list too long */
#define ENOEXEC         8   /* Exec format error */
#define EBADF           9   /* Bad file descriptor */
#define ECHILD          10  /* No child processes */
#define EAGAIN          11  /* Try again */
#define ENOMEM          12  /* Out of memory */
#define EACCES          13  /* Permission denied */
#define EFAULT          14  /* Bad address */
#define EBUSY           16  /* Device busy */
#define EEXIST          17  /* File exists */
#define EXDEV           18  /* Cross-device link */
#define ENODEV          19  /* No such device */
#define ENOTDIR         20  /* Not a directory */
#define EISDIR          21  /* Is a directory */
#define EINVAL          22  /* Invalid argument */
#define ENFILE          23  /* Too many open files (system) */
#define EMFILE          24  /* Too many open files (process) */
#define ENOTTY          25  /* Not a tty */
#define EFBIG           27  /* File too large */
#define ENOSPC          28  /* No space left */
#define ESPIPE          29  /* Illegal seek */
#define EROFS           30  /* Read-only filesystem */
#define EPIPE           32  /* Broken pipe */
#define ENAMETOOLONG    36  /* Name too long */
#define ENOSYS          38  /* Function not implemented */
#define ENOTEMPTY       39  /* Directory not empty */
#define ERANGE          40  /* Math result not representable */
#define EMSGSIZE        90  /* Message too long / receive buffer too small */
#define EADDRINUSE      98  /* Address already in use */
#define ENETUNREACH     101 /* No configured interface or no route */
#define ECONNRESET      104 /* Connection reset by peer */
#define EISCONN         106 /* Socket already connected */
#define ENOTCONN        107 /* Socket not connected */
#define ETIMEDOUT       110 /* Wait timed out */
#define ECONNREFUSED    111 /* Connection refused (RST in reply to SYN) */
#define EHOSTUNREACH    113 /* Next hop did not answer ARP */
#define EALREADY        114 /* Non-blocking connect still in progress */
#define EINPROGRESS     115 /* Non-blocking connect started */

/* ============ Privilege Levels ============ */

#define PRIV_USER       0   /* Normal user syscalls */
#define PRIV_SYSTEM     1   /* Elevated syscalls (sys command) */

/* ============ Structures ============ */

/* System info structure */
typedef struct {
    char os_name[32];       /* "NeolyxOS" */
    char os_version[32];    /* "1.0.0" */
    char arch[16];          /* "x86_64" */
    uint64_t uptime_ms;
    uint64_t total_memory;
    uint64_t free_memory;
    uint32_t num_cpus;
    uint32_t num_processes;
} sysinfo_t;

/* File stat structure */
typedef struct {
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_size;
    uint64_t st_atime;
    uint64_t st_mtime;
    uint64_t st_ctime;
} stat_t;

/* Framebuffer info structure (for userspace desktop) */
typedef struct {
    uint64_t base_addr;     /* Physical address; not mapped for user mode, 0 for apps */
    uint32_t width;         /* Width in pixels */
    uint32_t height;        /* Height in pixels */
    uint32_t pitch;         /* Bytes per row */
    uint32_t bpp;           /* Bits per pixel (usually 32) */
    uint32_t format;        /* Pixel format (0=BGRA, 1=RGBA) */
    uint64_t size;          /* Total framebuffer size in bytes */
} fb_info_t;

/* Input event structure (for userspace desktop) */
typedef struct {
    uint32_t type;          /* 0=keyboard, 1=mouse_move, 2=mouse_button */
    uint32_t timestamp;     /* Milliseconds since boot */
    union {
        struct {
            uint8_t scancode;
            uint8_t ascii;
            uint8_t pressed;    /* 1=pressed, 0=released */
            uint8_t modifiers;  /* shift, ctrl, alt flags */
        } keyboard;
        struct {
            int16_t dx;         /* Delta X movement */
            int16_t dy;         /* Delta Y movement */
            uint8_t buttons;    /* Button state bitmap */
            int8_t  wheel;      /* Vertical wheel notches since the last
                                 * event; > 0 = toward the user (scroll
                                 * down). Was padding: older readers see 0. */
            uint8_t _pad[2];
        } mouse;
    };
} input_event_t;

/* Input event types */
#define INPUT_TYPE_KEYBOARD     0
#define INPUT_TYPE_MOUSE_MOVE   1
#define INPUT_TYPE_MOUSE_BUTTON 2

/* ============ Capability Check ============ */

/**
 * Check if current process has system privilege.
 */
int syscall_has_priv(int level);

/**
 * Elevate to system privilege (temporary, for single syscall).
 */
int syscall_elevate(void);

/* ============ User Memory Validation ============ */

/**
 * Validate user pointer (check if accessible).
 * @return 0 if valid, -EFAULT if invalid
 */
int syscall_validate_ptr(const void *ptr, size_t size, int write);

/**
 * Copy from user space to kernel.
 * @return 0 on success, -EFAULT on error
 */
int syscall_copy_from_user(void *dst, const void *src, size_t size);

/**
 * Copy from kernel to user space.
 * @return 0 on success, -EFAULT on error
 */
int syscall_copy_to_user(void *dst, const void *src, size_t size);

/**
 * Copy string from user space.
 * @return string length, or -EFAULT
 */
int syscall_strncpy_from_user(char *dst, const char *src, size_t max);

/* ============ Syscall Dispatch ============ */

/**
 * Initialize syscall subsystem (MSRs for SYSCALL/SYSRET).
 */
void syscall_init(void);

/**
 * Main syscall handler (called from assembly stub).
 */
int64_t syscall_handler(uint64_t num, uint64_t arg1, uint64_t arg2, 
                        uint64_t arg3, uint64_t arg4, uint64_t arg5);

/* ============ Debug ============ */

#ifdef SYSCALL_TRACE
#define SYSCALL_TRACE_ENABLED 1
#else
#define SYSCALL_TRACE_ENABLED 0
#endif

/**
 * Log syscall for debugging.
 */
void syscall_trace(uint64_t num, uint64_t ret);

#endif /* NEOLYX_SYSCALL_H */
