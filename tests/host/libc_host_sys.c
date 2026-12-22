/*
 * nxlibc host test shim: stands in for the NeolyxOS kernel so the real
 * library code (sdk/libc, everything but src/nx/syscall.c) runs unchanged
 * on the x86_64 Linux development machine.
 *
 * Only the system calls nxlibc itself uses are provided. Each one is built
 * on a raw Linux system call and returns what the NeolyxOS kernel returns,
 * including its error conventions:
 *
 *   NXC_TEST_FILEIO unset   the kernel before S3 (ABI 1.4): file
 *                           errors are -errno for open/stat/close and VFS
 *                           codes (-1..-12) for read/write/seek/mkdir/
 *                           rmdir/rename; no standard descriptors.
 *   NXC_TEST_FILEIO=1       the S3 file-I/O ABI (NX_ABI_FLAG_FILEIO): every
 *                           file call returns -errno; fds 0-2 are open.
 *   NXC_TEST_ERRNO=1        the kernel as it is today: file calls return
 *                           -errno, dup and unlink exist and rmdir takes
 *                           directories only, but the FILEIO flag is not
 *                           set yet. Implied by NXC_TEST_FILEIO=1.
 *   NXC_TEST_HEAP_MB=n      size of the brk reserve (default 64, as the
 *                           kernel), for out-of-memory tests.
 *   NXC_TEST_MMAP=0|1       mmap/munmap (11, 12) off (-ENOSYS, as kernels
 *                           before S3) or on. Default: on with FILEIO.
 *   NXC_TEST_MMAP_MB=n      size of the mmap area (default 160, about
 *                           what the kernel gives a small program).
 *                           Placement and accounting use the kernel's own
 *                           kernel/src/mm/mmap_area.c.
 *
 * The test programs are linked without the host C library:
 *   ld -static -nostdlib libc_host_sys.o test.o libnxc_host.a
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stddef.h>
#include <stdint.h>
#include <errno.h>
#include <nx/sys.h>

/* The kernel's mmap area bookkeeping, built into the shim as is */
#include "../../kernel/src/mm/mmap_area.c"

/* ---- Linux x86_64 system calls ---- */

#define LX_READ           0
#define LX_WRITE          1
#define LX_OPEN           2
#define LX_CLOSE          3
#define LX_STAT           4
#define LX_LSEEK          8
#define LX_MMAP           9
#define LX_MPROTECT       10
#define LX_DUP            32
#define LX_NANOSLEEP      35
#define LX_GETPID         39
#define LX_RENAME         82
#define LX_MKDIR          83
#define LX_RMDIR          84
#define LX_UNLINK         87
#define LX_CLOCK_GETTIME  228
#define LX_EXIT_GROUP     231

#define LX_O_RDONLY  0
#define LX_O_WRONLY  01
#define LX_O_RDWR    02
#define LX_O_CREAT   0100
#define LX_O_TRUNC   01000

#define LX_PROT_NONE  0
#define LX_PROT_RW    3
#define LX_MAP_PRIVATE 0x02
#define LX_MAP_FIXED   0x10
#define LX_MAP_ANON    0x20
#define LX_MAP_NORESERVE 0x4000

/* Linux errno values that differ from NeolyxOS or need a decision */
#define LX_ERANGE  34
#define LX_ELOOP   40

static long lx(long n, long a1, long a2, long a3, long a4, long a5, long a6) {
    long r;
    register long r10 __asm__("r10") = a4;
    register long r8 __asm__("r8") = a5;
    register long r9 __asm__("r9") = a6;
    __asm__ volatile("syscall"
                     : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}
#define LX0(n)                lx((n), 0, 0, 0, 0, 0, 0)
#define LX1(n, a)             lx((n), (long)(a), 0, 0, 0, 0, 0)
#define LX2(n, a, b)          lx((n), (long)(a), (long)(b), 0, 0, 0, 0)
#define LX3(n, a, b, c)       lx((n), (long)(a), (long)(b), (long)(c), 0, 0, 0)

/* ---- process entry ---- */

/* The Linux kernel starts a static program with RSP -> argc, argv[], NULL,
 * envp[], NULL. NeolyxOS passes argc/argv/envp in RDI/RSI/RDX; translate
 * and enter nxlibc exactly as crt/crt0.S does. */
_Noreturn void __nxc_start(long argc, char **argv, char **envp);
_Noreturn void __host_start(long *sp);

__asm__(
    ".text\n"
    ".globl _start\n"
    ".type _start,@function\n"
    "_start:\n"
    "    xor %ebp, %ebp\n"
    "    mov %rsp, %rdi\n"
    "    and $-16, %rsp\n"
    "    call __host_start\n"
    "    hlt\n");

static char **g_envp;
static int    g_fileio;
static int    g_errno_abi;
static uint64_t g_heap_reserve = 64ull << 20;
static int    g_mmap_on;
static uint64_t g_mmap_size = 160ull << 20;

static int env_is(const char *entry, const char *name, const char **value) {
    while (*name && *entry == *name) { entry++; name++; }
    if (*name || *entry != '=') return 0;
    *value = entry + 1;
    return 1;
}

static const char *host_getenv(const char *name) {
    for (char **e = g_envp; e && *e; e++) {
        const char *v;
        if (env_is(*e, name, &v)) return v;
    }
    return NULL;
}

_Noreturn void __host_start(long *sp) {
    long argc = sp[0];
    char **argv = (char **)(sp + 1);
    g_envp = argv + argc + 1;
    const char *v = host_getenv("NXC_TEST_FILEIO");
    g_fileio = (v && v[0] == '1');
    v = host_getenv("NXC_TEST_HEAP_MB");
    if (v) {
        uint64_t mb = 0;
        while (*v >= '0' && *v <= '9') mb = mb * 10 + (uint64_t)(*v++ - '0');
        if (mb >= 1 && mb <= 4096) g_heap_reserve = mb << 20;
    }
    v = host_getenv("NXC_TEST_ERRNO");
    g_errno_abi = g_fileio || (v && v[0] == '1');
    g_mmap_on = g_fileio;
    v = host_getenv("NXC_TEST_MMAP");
    if (v) g_mmap_on = (v[0] == '1');
    v = host_getenv("NXC_TEST_MMAP_MB");
    if (v) {
        uint64_t mb = 0;
        while (*v >= '0' && *v <= '9') mb = mb * 10 + (uint64_t)(*v++ - '0');
        if (mb >= 1 && mb <= 1024) g_mmap_size = mb << 20;
    }
    /* NeolyxOS passes envp only inline after argv; today the kernel
     * passes none, which the tests do not depend on */
    __nxc_start(argc, argv, g_envp);
}

/* ---- error conventions ---- */

static int nx_errno(long lx_err) {
    switch (lx_err) {
    case LX_ERANGE: return ERANGE;
    case LX_ELOOP:  return EINVAL;
    default:
        if (lx_err >= 1 && lx_err <= 39) return (int)lx_err;  /* same numbers */
        return EIO;
    }
}

/* The kernel before S3 turns VFS failures into VFS codes, not errno */
static long vfs_code(long lx_err) {
    switch (nx_errno(lx_err)) {
    case ENOENT:    return -1;
    case EPERM:
    case EACCES:    return -2;
    case ENOMEM:    return -4;
    case EEXIST:    return -5;
    case ENOTDIR:   return -6;
    case EISDIR:    return -7;
    case ENOTEMPTY: return -8;
    case EBUSY:     return -9;
    case EINVAL:    return -10;
    case ENOSPC:    return -11;
    case EROFS:     return -12;
    default:        return -3;
    }
}

/* -errno style result (open, stat, close; everything on newer kernels) */
static long ret_errno(long r) { return (r < 0) ? -(long)nx_errno(-r) : r; }

/* read/write/seek: -EBADF / -EFAULT, or a VFS code */
static long ret_rw(long r) {
    if (r >= 0 || g_errno_abi) return ret_errno(r);
    if (r == -9) return -EBADF;
    if (r == -14) return -EFAULT;
    return vfs_code(-r);
}

/* readdir/mkdir/rmdir/rename: -EFAULT or a VFS code */
static long ret_vfs(long r) {
    if (r >= 0 || g_errno_abi) return ret_errno(r);
    if (r == -14) return -EFAULT;
    return vfs_code(-r);
}

/* ---- ABI ---- */

long nxsys_abi_query(nxsys_abi_info_t *info) {
    if (!info) return -EFAULT;
    info->major = 1;
    info->minor = 4;
    info->patch = 0;
    info->flags = (uint16_t)(NXSYS_ABI_FLAG_SHM | NXSYS_ABI_FLAG_IPC | NXSYS_ABI_FLAG_FB_RECTS |
                             NXSYS_ABI_FLAG_MEMCLASS | NXSYS_ABI_FLAG_NET |
                             (g_fileio ? NXSYS_ABI_FLAG_FILEIO : 0));
    info->syscall_count = 0;
    info->reserved[0] = info->reserved[1] = info->reserved[2] = 0;
    return 0;
}

/* ---- process ---- */

_Noreturn void nxsys_exit(int code) {
    for (;;) LX1(LX_EXIT_GROUP, code);
}

struct lx_timespec { long sec; long nsec; };

uint64_t nxsys_time(void) {
    struct lx_timespec ts;
    if (LX2(LX_CLOCK_GETTIME, 1 /* MONOTONIC */, &ts) != 0) return 0;
    return (uint64_t)ts.sec * 1000u + (uint64_t)ts.nsec / 1000000u;
}

/* Test hook: make rtc.unix answer like a kernel whose clock was never
 * set up (a negative value), as kernels before the RTC fix do */
static int g_rtc_broken;
void nxc_host_rtc_broken(int on);
void nxc_host_rtc_broken(int on) { g_rtc_broken = on; }

uint64_t nxsys_rtc_unix(void) {
    if (g_rtc_broken) return (uint64_t)-86365LL;
    struct lx_timespec ts;
    if (LX2(LX_CLOCK_GETTIME, 0 /* REALTIME */, &ts) != 0) return 0;
    return (uint64_t)ts.sec;
}

long nxsys_sleep(uint32_t ms) {
    struct lx_timespec ts = { (long)(ms / 1000u), (long)(ms % 1000u) * 1000000L };
    return ret_errno(LX2(LX_NANOSLEEP, &ts, 0));
}

long nxsys_getpid(void) { return LX0(LX_GETPID); }

/* brk: a fixed reserve; growing maps zeroed pages, shrinking drops them
 * (replacing the range with fresh inaccessible pages), as the kernel does */
static uintptr_t g_heap_start, g_heap_end, g_heap_mapped;

static int heap_reserve(void) {
    if (g_heap_start) return 0;
    long r = lx(LX_MMAP, 0, (long)g_heap_reserve, LX_PROT_NONE,
                LX_MAP_PRIVATE | LX_MAP_ANON | LX_MAP_NORESERVE, -1, 0);
    if (r < 0) return -1;
    g_heap_start = g_heap_end = g_heap_mapped = (uintptr_t)r;
    return 0;
}

long nxsys_brk(void *addr) {
    if (heap_reserve() != 0) return -ENOMEM;
    uintptr_t a = (uintptr_t)addr;
    if (a == 0) return (long)g_heap_end;
    if (a < g_heap_start) return -EINVAL;
    if (a > g_heap_start + g_heap_reserve) return -ENOMEM;
    uintptr_t aligned = (a + 4095u) & ~(uintptr_t)4095u;
    if (aligned > g_heap_mapped) {
        if (LX3(LX_MPROTECT, g_heap_mapped, aligned - g_heap_mapped, LX_PROT_RW) != 0)
            return -ENOMEM;
        g_heap_mapped = aligned;
    } else if (aligned < g_heap_mapped) {
        long r = lx(LX_MMAP, (long)aligned, (long)(g_heap_mapped - aligned), LX_PROT_NONE,
                    LX_MAP_PRIVATE | LX_MAP_ANON | LX_MAP_FIXED | LX_MAP_NORESERVE, -1, 0);
        if (r < 0) return -ENOMEM;
        g_heap_mapped = aligned;
    }
    g_heap_end = aligned;
    return (long)aligned;
}

/* mmap/munmap: an area reserved inaccessible; mapping makes pages
 * read/write (fresh, so zero-filled), unmapping replaces them with fresh
 * inaccessible pages, so a use after munmap faults as on NeolyxOS */
static mmap_area_t g_area;
static uint64_t g_area_bits[MMAP_AREA_BITMAP_BYTES((1024ull << 20) / 4096u) / 8];
static int g_area_ready;

static int area_reserve(void) {
    if (g_area_ready) return 0;
    long r = lx(LX_MMAP, 0, (long)g_mmap_size, LX_PROT_NONE,
                LX_MAP_PRIVATE | LX_MAP_ANON | LX_MAP_NORESERVE, -1, 0);
    if (r < 0) return -1;
    if (mmap_area_init(&g_area, (uint64_t)r, (uint64_t)r + g_mmap_size, g_area_bits) != 0) return -1;
    g_area_ready = 1;
    return 0;
}

static int area_drop(uint64_t va, uint64_t pages) {
    long r = lx(LX_MMAP, (long)va, (long)(pages * 4096u), LX_PROT_NONE,
                LX_MAP_PRIVATE | LX_MAP_ANON | LX_MAP_FIXED | LX_MAP_NORESERVE, -1, 0);
    return r < 0 ? -1 : 0;
}

long nxsys_mmap(uint64_t hint, uint64_t len, uint32_t prot, uint32_t flags) {
    if (!g_mmap_on) return -ENOSYS;
    if (hint != 0 || flags != NXSYS_MAP_ANON) return -EINVAL;
    if (prot != NXSYS_PROT_READ && prot != (NXSYS_PROT_READ | NXSYS_PROT_WRITE)) return -EINVAL;
    uint64_t pages = mmap_area_len_pages(len);
    if (pages == 0) return -EINVAL;
    if (area_reserve() != 0) return -ENOMEM;
    uint64_t va = 0;
    if (pages > g_area.pages - g_area.used || mmap_area_find(&g_area, pages, &va) != 0) return -ENOMEM;
    long lprot = (prot & NXSYS_PROT_WRITE) ? LX_PROT_RW : 1 /* PROT_READ */;
    if (LX3(LX_MPROTECT, va, pages * 4096u, lprot) != 0) return -ENOMEM;
    mmap_area_set(&g_area, va, pages);
    return (long)va;
}

long nxsys_munmap(void *addr, uint64_t len) {
    if (!g_mmap_on) return -ENOSYS;
    uint64_t va = (uint64_t)(uintptr_t)addr;
    uint64_t pages = mmap_area_len_pages(len);
    if ((va & 4095u) || pages == 0 || area_reserve() != 0) return -EINVAL;
    if (!mmap_area_contains(&g_area, va, pages)) return -EINVAL;
    if (area_drop(va, pages) != 0) return -EINVAL;
    mmap_area_clear(&g_area, va, pages);
    return 0;
}

/* For the tests: pages currently mapped with nxsys_mmap, and the area */
int __host_mmap_on(void) { return g_mmap_on; }
uint64_t __host_mmap_pages(void) { return g_area_ready ? g_area.used : 0; }
uint64_t __host_mmap_area_pages(void) { return g_area_ready ? g_area.pages : g_mmap_size / 4096u; }

/* ---- files ---- */

long nxsys_open(const char *path, uint32_t flags, uint32_t mode) {
    (void)mode;
    if (!path) return -EFAULT;
    long lf;
    switch (flags & 3u) {
    case NXSYS_O_RDONLY: lf = LX_O_RDONLY; break;
    case NXSYS_O_WRONLY: lf = LX_O_WRONLY; break;
    case NXSYS_O_RDWR:   lf = LX_O_RDWR; break;
    default:             return -EINVAL;
    }
    if (flags & NXSYS_O_CREATE) lf |= LX_O_CREAT;
    if (flags & NXSYS_O_TRUNC)  lf |= LX_O_TRUNC;
    long fd = LX3(LX_OPEN, path, lf, 0644);
    if (fd < 0) return ret_errno(fd);
    if (flags & NXSYS_O_APPEND) {
        /* the kernel only starts the offset at the end */
        if (LX3(LX_LSEEK, fd, 0, 2) < 0) {
            LX1(LX_CLOSE, fd);
            return -EIO;
        }
    }
    return fd;
}

long nxsys_close(int fd) { return ret_errno(LX1(LX_CLOSE, fd)); }

long nxsys_read(int fd, void *buf, size_t count) {
    if (!buf) return -EFAULT;
    return ret_rw(LX3(LX_READ, fd, buf, count));
}

long nxsys_write(int fd, const void *buf, size_t count) {
    if (!buf) return -EFAULT;
    return ret_rw(LX3(LX_WRITE, fd, buf, count));
}

long nxsys_seek(int fd, int64_t offset, int whence) {
    if (whence < 0 || whence > 2) return g_errno_abi ? -EINVAL : -10;
    return ret_rw(LX3(LX_LSEEK, fd, offset, whence));
}

struct lx_stat {
    uint64_t dev, ino, nlink;
    uint32_t mode, uid, gid, pad0;
    uint64_t rdev;
    int64_t  size, blksize, blocks;
    uint64_t atime, atime_ns, mtime, mtime_ns, ctime, ctime_ns;
    int64_t  unused[3];
};
_Static_assert(sizeof(struct lx_stat) == 144, "Linux x86_64 struct stat");

long nxsys_stat(const char *path, nxsys_stat_t *st) {
    if (!path || !st) return -EFAULT;
    struct lx_stat ls;
    long r = LX2(LX_STAT, path, &ls);
    if (r < 0) return ret_errno(r);
    st->st_ino = ls.ino;
    st->st_mode = ls.mode;
    st->st_nlink = (uint32_t)ls.nlink;
    st->st_uid = ls.uid;
    st->st_gid = ls.gid;
    st->st_size = (uint64_t)ls.size;
    st->st_atime = ls.atime;
    st->st_mtime = ls.mtime;
    st->st_ctime = ls.ctime;
    return 0;
}

long nxsys_mkdir(const char *path, uint32_t mode) {
    if (!path) return -EFAULT;
    return ret_vfs(LX2(LX_MKDIR, path, mode ? mode : 0755));
}

/* Only the refusal matters to nxlibc: it probes with dup(-1) */
long nxsys_dup(int fd) {
    if (!g_errno_abi) return -ENOSYS;
    return ret_errno(LX1(LX_DUP, fd));
}

long nxsys_unlink(const char *path) {
    if (!g_errno_abi) return -ENOSYS;
    if (!path) return -EFAULT;
    return ret_errno(LX1(LX_UNLINK, path));
}

/* An empty directory; before S3 the kernel's rmdir removed files too */
long nxsys_rmdir(const char *path) {
    if (!path) return -EFAULT;
    if (g_errno_abi) return ret_errno(LX1(LX_RMDIR, path));
    long r = LX1(LX_UNLINK, path);
    if (r == -21 /* EISDIR */) r = LX1(LX_RMDIR, path);
    return ret_vfs(r);
}

long nxsys_rename(const char *oldpath, const char *newpath) {
    if (!oldpath || !newpath) return -EFAULT;
    return ret_vfs(LX2(LX_RENAME, oldpath, newpath));
}

/* ---- debug log: stderr of the host process ---- */

long nxsys_debug_print(const char *msg) {
    if (!msg) return -EFAULT;
    size_t n = 0;
    while (n < 255 && msg[n]) n++;   /* the kernel copies at most 255 bytes */
    long r = LX3(LX_WRITE, 2, msg, n);
    return (r < 0) ? -EIO : 0;
}
