/*
 * NeolyxOS open files, descriptor tables and file syscalls
 *
 * Spec: docs/kernel/proposals/beta-process-abi.md, sections 3, 4 and 6
 * (approved by the owner 2026-11-01).
 *
 * Moved here from syscall.c: open (20), close (21), read (22), write (23),
 * seek (24), stat (25), readdir (30), mkdir (31), rmdir (32), chdir (33),
 * getcwd (34), rename (35). New: dup (14), dup2 (15), fd.ctl (18),
 * fstat (26), unlink (27), ftruncate (28), pipe (16), fsync (36),
 * statfs (37). Pipe, PTY, log and null
 * files are handled by core/nx_stream.c and core/nx_pty.c.
 *
 * Rules that hold for every handler here:
 *   - results are -errno only, never raw VFS codes (nx_errno_from_vfs);
 *   - paths may be relative and are resolved against the caller's own
 *     working directory (nx_path_from_user);
 *   - open/dup allocate fds from NX_FD_FIRST_AUTO (3) up, so 0-2 are only
 *     ever set on purpose (dup2, spawn_ex);
 *   - every pointer is validated before use.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "core/nx_fdtab.h"
#include "core/nx_file.h"
#include "core/nx_stream.h"
#include "core/process.h"
#include "core/syscall.h"
#include "fs/vfs.h"
#include "mm/kheap.h"

extern void serial_puts(const char *s);
extern void serial_putc(char c);

/* Open files alive in the system (sys.stats) */
static uint32_t g_open_files;

/* ============ Small helpers ============ */

static void log_dec(uint64_t v) {
    char buf[21];
    int i = 20;
    buf[i] = '\0';
    if (v == 0) buf[--i] = '0';
    while (v > 0 && i > 0) {
        buf[--i] = (char)('0' + (v % 10));
        v /= 10;
    }
    serial_puts(&buf[i]);
}

static void log_pid_msg(const process_t *proc, const char *msg) {
    serial_puts("[FD] PID ");
    log_dec(proc ? proc->pid : 0);
    serial_puts(msg);
}

static uint32_t str_len(const char *s, uint32_t max) {
    uint32_t n = 0;
    while (n < max && s[n]) n++;
    return n;
}

int nx_errno_from_vfs(int64_t rc) {
    switch (rc) {
    case VFS_OK:             return 0;
    case VFS_ERR_NOT_FOUND:  return -ENOENT;
    case VFS_ERR_PERM:       return -EACCES;
    case VFS_ERR_IO:         return -EIO;
    case VFS_ERR_NO_MEM:     return -ENOMEM;
    case VFS_ERR_EXIST:      return -EEXIST;
    case VFS_ERR_NOT_DIR:    return -ENOTDIR;
    case VFS_ERR_IS_DIR:     return -EISDIR;
    case VFS_ERR_NOT_EMPTY:  return -ENOTEMPTY;
    case VFS_ERR_BUSY:       return -EBUSY;
    case VFS_ERR_INVALID:    return -EINVAL;
    case VFS_ERR_NO_SPACE:   return -ENOSPC;
    case VFS_ERR_READ_ONLY:  return -EROFS;
    case VFS_ERR_NFILE:      return -ENFILE;
    case VFS_ERR_FBIG:       return -EFBIG;
    default:                 return rc < 0 ? -EIO : 0;
    }
}

int nx_path_from_user(process_t *proc, const char *user_path, char *out) {
    char raw[NX_PATH_MAX];
    int n = syscall_strncpy_from_user(raw, user_path, sizeof(raw));
    if (n < 0) return n;                    /* -EFAULT or -ENAMETOOLONG */
    const char *cwd = (proc && proc->cwd[0] == '/') ? proc->cwd : "/";
    return nx_path_normalize(cwd, raw, out, NX_PATH_MAX);
}

/* ============ Open files ============ */

nx_file_t *nx_file_from_vfs(void *vf, uint32_t type, uint32_t status) {
    if (!vf) return NULL;
    nx_file_t *f = (nx_file_t *)kzalloc(sizeof(nx_file_t));
    if (!f) {
        serial_puts("[FD] ERROR: out of memory for an open file\n");
        vfs_close((vfs_file_t *)vf);
        return NULL;
    }
    f->type = type;
    f->refs = 1;
    f->status = status;
    f->vf = vf;
    g_open_files++;
    return f;
}

nx_file_t *nx_file_new_obj(uint32_t type, uint32_t status, void *obj) {
    nx_file_t *f = (nx_file_t *)kzalloc(sizeof(nx_file_t));
    if (!f) {
        serial_puts("[FD] ERROR: out of memory for an open file\n");
        return NULL;
    }
    f->type = type;
    f->refs = 1;
    f->status = status;
    f->obj = obj;
    g_open_files++;
    return f;
}

void nx_file_ref(nx_file_t *f) {
    if (f) f->refs++;
}

void nx_file_unref(nx_file_t *f) {
    if (!f) return;
    if (f->refs == 0) {
        serial_puts("[FD] BUG: open file released twice\n");
        return;
    }
    if (--f->refs > 0) return;

    if ((f->type == NX_FD_TYPE_FILE || f->type == NX_FD_TYPE_DIR) && f->vf) {
        if (vfs_close((vfs_file_t *)f->vf) != VFS_OK) {
            serial_puts("[FD] WARNING: VFS close failed\n");
        }
    }
    switch (f->type) {
    case NX_FD_TYPE_PIPE_READ:
    case NX_FD_TYPE_PIPE_WRITE:  nx_pipe_release(f); break;
    case NX_FD_TYPE_PTY_MASTER:
    case NX_FD_TYPE_PTY_SLAVE:   nx_pty_release(f);  break;
    case NX_FD_TYPE_LOG:         nx_log_release(f);  break;
    default: break;
    }
    f->vf = NULL;
    f->obj = NULL;
    if (g_open_files) g_open_files--;
    kfree(f);
}

uint32_t nx_file_open_count(void) {
    return g_open_files;
}

/* ============ Descriptor tables ============ */

nx_fdtab_t *nx_fd_table(process_t *proc, int create) {
    if (!proc) return NULL;
    if (!proc->fdtab && create) {
        proc->fdtab = (nx_fdtab_t *)kzalloc(sizeof(nx_fdtab_t));
        if (!proc->fdtab) log_pid_msg(proc, ": out of memory for the descriptor table\n");
    }
    return proc->fdtab;
}

static int32_t lowest_free(const nx_fdtab_t *t, int32_t min_fd) {
    if (min_fd < 0) min_fd = 0;
    for (int32_t fd = min_fd; fd < NX_FD_MAX; fd++) {
        if (!t->e[fd].file) return fd;
    }
    return -1;
}

int32_t nx_fd_install(process_t *proc, nx_file_t *f, uint32_t fd_flags, int32_t min_fd) {
    if (!proc || !f) return -EINVAL;
    nx_fdtab_t *t = nx_fd_table(proc, 1);
    if (!t) return -ENOMEM;
    int32_t fd = lowest_free(t, min_fd);
    if (fd < 0) {
        log_pid_msg(proc, ": descriptor table full\n");
        return -EMFILE;
    }
    t->e[fd].file = f;
    t->e[fd].flags = fd_flags & NX_FD_CLOEXEC;
    return fd;
}

nx_file_t *nx_fd_get(process_t *proc, int64_t fd) {
    if (!proc || !proc->fdtab || fd < 0 || fd >= NX_FD_MAX) return NULL;
    return proc->fdtab->e[fd].file;
}

int nx_fd_close(process_t *proc, int64_t fd) {
    nx_file_t *f = nx_fd_get(proc, fd);
    if (!f) return -EBADF;
    /* Clear the slot first so the fd can never be closed twice */
    proc->fdtab->e[fd].file = NULL;
    proc->fdtab->e[fd].flags = 0;
    nx_file_unref(f);
    return 0;
}

void nx_fd_close_all(process_t *proc) {
    if (!proc || !proc->fdtab) return;
    uint32_t closed = 0;
    for (int32_t fd = 0; fd < NX_FD_MAX; fd++) {
        if (nx_fd_close(proc, fd) == 0) closed++;
    }
    if (closed) {
        serial_puts("[PROC] Closed ");
        log_dec(closed);
        serial_puts(" open file(s) of PID ");
        log_dec(proc->pid);
        serial_puts("\n");
    }
}

void nx_fd_close_on_exec(process_t *proc) {
    if (!proc || !proc->fdtab) return;
    for (int32_t fd = 0; fd < NX_FD_MAX; fd++) {
        if (proc->fdtab->e[fd].file && (proc->fdtab->e[fd].flags & NX_FD_CLOEXEC)) {
            nx_fd_close(proc, fd);
        }
    }
}

void nx_fd_free_table(process_t *proc) {
    if (!proc || !proc->fdtab) return;
    nx_fd_close_all(proc);              /* no-op unless a path skipped it */
    kfree(proc->fdtab);
    proc->fdtab = NULL;
}

/* ============ Syscalls: descriptors ============ */

static vfs_file_t *file_vf(nx_file_t *f) {
    if (!f || (f->type != NX_FD_TYPE_FILE && f->type != NX_FD_TYPE_DIR)) return NULL;
    return (vfs_file_t *)f->vf;
}

/*
 * int open(const char *path, uint32_t flags, uint32_t mode)
 * Returns the lowest free fd from 3 up, or -errno.
 */
int64_t sys_open_impl(uint64_t path_ptr, uint64_t flags, uint64_t mode, uint64_t a4, uint64_t a5) {
    (void)mode; (void)a4; (void)a5;
    process_t *proc = process_current();
    if (!proc) {
        serial_puts("[FD] ERROR: open outside a process\n");
        return -EPERM;
    }
    if (flags & ~(uint64_t)NX_O_VALID) return -EINVAL;
    /* Access mode 0 has always opened for reading (nximage passes flags 0);
     * keep that, so the status below always holds a real access mode. */
    if ((flags & NX_O_ACCMODE) == 0) flags |= NX_O_RDONLY;

    char path[NX_PATH_MAX];
    int rc = nx_path_from_user(proc, (const char *)path_ptr, path);
    if (rc < 0) return rc;

    /* Check for a free slot first so a full table never creates a file */
    nx_fdtab_t *t = nx_fd_table(proc, 1);
    if (!t) return -ENOMEM;
    if (lowest_free(t, NX_FD_FIRST_AUTO) < 0) {
        log_pid_msg(proc, ": descriptor table full\n");
        return -EMFILE;
    }

    uint32_t vflags = (uint32_t)flags & (NX_O_ACCMODE | NX_O_CREATE | NX_O_TRUNC |
                                         NX_O_APPEND | NX_O_EXCL);
    int err = VFS_OK;
    vfs_file_t *vf = vfs_open_ex(path, vflags, &err);
    if (!vf) return nx_errno_from_vfs(err ? err : VFS_ERR_NOT_FOUND);

    uint32_t type = (vf->node && vf->node->type == VFS_DIRECTORY) ? NX_FD_TYPE_DIR : NX_FD_TYPE_FILE;
    nx_file_t *f = nx_file_from_vfs(vf, type,
                                    (uint32_t)flags & (NX_O_ACCMODE | NX_O_APPEND | NX_O_NONBLOCK));
    if (!f) return -ENOMEM;

    int32_t fd = nx_fd_install(proc, f, (flags & NX_O_CLOEXEC) ? NX_FD_CLOEXEC : 0,
                               NX_FD_FIRST_AUTO);
    if (fd < 0) nx_file_unref(f);
    return fd;
}

int64_t sys_close_impl(uint64_t fd, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    return nx_fd_close(process_current(), (int64_t)fd);
}

/*
 * A stream read or write may sleep. It holds its own reference on the open
 * file meanwhile, recorded in the process: if the process is ended while
 * asleep (Ctrl-C, hang-up, proc.kill) the syscall never returns, and
 * terminate() drops the reference through nx_fd_drop_io_hold() instead.
 * Without that, a reader killed in read() kept the pipe end or PTY side open
 * for ever (the other side never saw end of file).
 */
static process_t *io_hold_begin(nx_file_t *f) {
    process_t *self = process_current();
    nx_file_ref(f);
    if (self) self->io_hold = f;
    return self;
}

static void io_hold_end(process_t *self, nx_file_t *f) {
    if (self && self->io_hold == f) self->io_hold = NULL;
    nx_file_unref(f);
}

void nx_fd_drop_io_hold(process_t *proc) {
    if (!proc || !proc->io_hold) return;
    nx_file_t *f = proc->io_hold;
    proc->io_hold = NULL;
    nx_file_unref(f);
}

int64_t sys_read_impl(uint64_t fd, uint64_t buf_ptr, uint64_t count, uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    nx_file_t *f = nx_fd_get(process_current(), (int64_t)fd);
    if (!f) return -EBADF;
    if (f->type == NX_FD_TYPE_DIR) return -EISDIR;
    if (!(f->status & NX_O_RDONLY)) return -EBADF;      /* not open for reading */
    if (count == 0) return 0;
    if (count > 0x7FFFFFFFULL) count = 0x7FFFFFFFULL;
    if (syscall_validate_ptr((void *)buf_ptr, count, 1) != 0) return -EFAULT;

    /* Hold a reference while a stream read may sleep (io_hold_begin) */
    switch (f->type) {
    case NX_FD_TYPE_PIPE_READ:
    case NX_FD_TYPE_PTY_MASTER:
    case NX_FD_TYPE_PTY_SLAVE: {
        process_t *self = io_hold_begin(f);
        int64_t r = (f->type == NX_FD_TYPE_PIPE_READ) ? nx_pipe_read(f, buf_ptr, count)
                                                       : nx_pty_read(f, buf_ptr, count);
        io_hold_end(self, f);
        return r;
    }
    case NX_FD_TYPE_NULL:
        return 0;
    default:
        break;
    }
    vfs_file_t *vf = file_vf(f);
    if (!vf) return -EBADF;

    int64_t r = vfs_read(vf, (void *)buf_ptr, count);
    return r < 0 ? nx_errno_from_vfs(r) : r;
}

int64_t sys_write_impl(uint64_t fd, uint64_t buf_ptr, uint64_t count, uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    nx_file_t *f = nx_fd_get(process_current(), (int64_t)fd);
    if (!f) return -EBADF;
    if (f->type == NX_FD_TYPE_DIR) return -EISDIR;
    if (!(f->status & NX_O_WRONLY)) return -EBADF;      /* not open for writing */
    if (count == 0) return 0;
    if (count > 0x7FFFFFFFULL) count = 0x7FFFFFFFULL;
    if (syscall_validate_ptr((void *)buf_ptr, count, 0) != 0) return -EFAULT;

    switch (f->type) {
    case NX_FD_TYPE_PIPE_WRITE:
    case NX_FD_TYPE_PTY_MASTER:
    case NX_FD_TYPE_PTY_SLAVE:
    case NX_FD_TYPE_LOG: {
        process_t *self = io_hold_begin(f);
        int64_t w;
        if (f->type == NX_FD_TYPE_PIPE_WRITE) w = nx_pipe_write(f, buf_ptr, count);
        else if (f->type == NX_FD_TYPE_LOG)   w = nx_log_write(f, buf_ptr, count);
        else                                  w = nx_pty_write(f, buf_ptr, count);
        io_hold_end(self, f);
        return w;
    }
    case NX_FD_TYPE_NULL:
        return (int64_t)count;
    default:
        break;
    }
    vfs_file_t *vf = file_vf(f);
    if (!vf) return -EBADF;

    if ((f->status & NX_O_APPEND) && vf->node) vf->offset = vf->node->size;
    int64_t w = vfs_write(vf, (const void *)buf_ptr, count);
    return w < 0 ? nx_errno_from_vfs(w) : w;
}

int64_t sys_seek_impl(uint64_t fd, uint64_t offset, uint64_t whence, uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    nx_file_t *f = nx_fd_get(process_current(), (int64_t)fd);
    if (!f) return -EBADF;
    vfs_file_t *vf = file_vf(f);
    if (!vf) return -ESPIPE;
    if (whence > VFS_SEEK_END) return -EINVAL;
    int64_t r = vfs_seek(vf, (int64_t)offset, (int)whence);
    return r < 0 ? nx_errno_from_vfs(r) : r;
}

/*
 * int pipe(int32_t fds[2], uint32_t flags)   flags: NX_O_CLOEXEC | NX_O_NONBLOCK
 * fds[0] is the read end, fds[1] the write end (section 6.2).
 */
int64_t sys_pipe_impl(uint64_t ufds, uint64_t flags, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    process_t *proc = process_current();
    if (!proc) return -EPERM;
    if (flags & ~(uint64_t)(NX_O_CLOEXEC | NX_O_NONBLOCK)) return -EINVAL;
    if (syscall_validate_ptr((void *)ufds, 2 * sizeof(int32_t), 1) != 0) return -EFAULT;

    /* Two free fds first, so a full table never creates a pipe */
    nx_fdtab_t *t = nx_fd_table(proc, 1);
    if (!t) return -ENOMEM;
    int32_t a = lowest_free(t, NX_FD_FIRST_AUTO);
    int32_t b = a >= 0 ? lowest_free(t, a + 1) : -1;
    if (b < 0) {
        log_pid_msg(proc, ": descriptor table full\n");
        return -EMFILE;
    }

    nx_file_t *rd = NULL, *wr = NULL;
    int rc = nx_pipe_create((uint32_t)flags & NX_O_NONBLOCK, &rd, &wr);
    if (rc < 0) return rc;

    uint32_t fdf = (flags & NX_O_CLOEXEC) ? NX_FD_CLOEXEC : 0;
    int32_t rfd = nx_fd_install(proc, rd, fdf, NX_FD_FIRST_AUTO);
    int32_t wfd = rfd >= 0 ? nx_fd_install(proc, wr, fdf, NX_FD_FIRST_AUTO) : -EMFILE;
    if (rfd < 0 || wfd < 0) {
        if (rfd >= 0) nx_fd_close(proc, rfd); else nx_file_unref(rd);
        nx_file_unref(wr);
        return -EMFILE;
    }
    int32_t out[2] = { rfd, wfd };
    if (syscall_copy_to_user((void *)ufds, out, sizeof(out)) != 0) {
        nx_fd_close(proc, rfd);
        nx_fd_close(proc, wfd);
        return -EFAULT;
    }
    return 0;
}

/* int32_t dup(int32_t fd) */
int64_t sys_dup_impl(uint64_t fd, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    process_t *proc = process_current();
    nx_file_t *f = nx_fd_get(proc, (int64_t)fd);
    if (!f) return -EBADF;
    nx_file_ref(f);
    int32_t nfd = nx_fd_install(proc, f, 0, NX_FD_FIRST_AUTO);
    if (nfd < 0) nx_file_unref(f);
    return nfd;
}

/* int32_t dup2(int32_t fd, int32_t new_fd) */
int64_t sys_dup2_impl(uint64_t fd, uint64_t new_fd, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    process_t *proc = process_current();
    nx_file_t *f = nx_fd_get(proc, (int64_t)fd);
    if (!f) return -EBADF;
    if (new_fd >= NX_FD_MAX) return -EBADF;
    if (fd == new_fd) return (int64_t)new_fd;

    nx_fdtab_t *t = proc->fdtab;            /* exists: fd is open */
    nx_file_ref(f);
    nx_file_t *old = t->e[new_fd].file;
    t->e[new_fd].file = f;
    t->e[new_fd].flags = 0;
    if (old) nx_file_unref(old);
    return (int64_t)new_fd;
}

/* int64_t fd_ctl(int32_t fd, uint32_t cmd, uint64_t arg) */
int64_t sys_fd_ctl_impl(uint64_t fd, uint64_t cmd, uint64_t arg, uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    process_t *proc = process_current();
    nx_file_t *f = nx_fd_get(proc, (int64_t)fd);
    if (!f) return -EBADF;
    nx_fd_entry_t *e = &proc->fdtab->e[fd];

    switch (cmd) {
    case NX_FD_GET_FLAGS:
        return e->flags;
    case NX_FD_SET_FLAGS:
        if (arg & ~(uint64_t)NX_FD_CLOEXEC) return -EINVAL;
        e->flags = (uint32_t)arg;
        return 0;
    case NX_FD_GET_STATUS:
        return f->status;
    case NX_FD_SET_STATUS: {
        /* The access mode cannot change; libc passes it back unchanged */
        uint64_t change = arg & ~(uint64_t)NX_O_ACCMODE;
        if (change & ~(uint64_t)(NX_O_APPEND | NX_O_NONBLOCK)) return -EINVAL;
        if ((arg & NX_O_ACCMODE) && (arg & NX_O_ACCMODE) != (f->status & NX_O_ACCMODE)) {
            return -EINVAL;
        }
        f->status = (f->status & NX_O_ACCMODE) | (uint32_t)change;
        return 0;
    }
    case NX_FD_GET_TYPE:
        return f->type;
    default:
        return -EINVAL;
    }
}

/* ============ Syscalls: metadata ============ */

static void fill_stat(const vfs_node_t *node, stat_t *st) {
    st->st_ino = node->inode;
    st->st_mode = (node->permissions & 07777) |
                  (node->type == VFS_DIRECTORY ? NX_S_IFDIR : NX_S_IFREG);
    st->st_nlink = 1;
    st->st_uid = node->uid;
    st->st_gid = node->gid;
    st->st_size = node->size;
    st->st_atime = node->accessed;
    st->st_mtime = node->modified;
    st->st_ctime = node->created;
}

int64_t sys_stat_impl(uint64_t path_ptr, uint64_t stat_ptr, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    char path[NX_PATH_MAX];
    int rc = nx_path_from_user(process_current(), (const char *)path_ptr, path);
    if (rc < 0) return rc;

    vfs_node_t node;
    int vr = vfs_stat(path, &node);
    if (vr != VFS_OK) return nx_errno_from_vfs(vr);

    stat_t st;
    fill_stat(&node, &st);
    if (syscall_copy_to_user((void *)stat_ptr, &st, sizeof(st)) != 0) return -EFAULT;
    return 0;
}

/* int fstat(int32_t fd, stat_t *st) */
int64_t sys_fstat_impl(uint64_t fd, uint64_t stat_ptr, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    nx_file_t *f = nx_fd_get(process_current(), (int64_t)fd);
    if (!f) return -EBADF;

    stat_t st;
    vfs_file_t *vf = file_vf(f);
    if (vf && vf->node) {
        fill_stat(vf->node, &st);
    } else {
        /* Pipes, PTYs, log and null (later PRs): type bits only */
        st.st_ino = 0;
        st.st_mode = (f->type == NX_FD_TYPE_PIPE_READ || f->type == NX_FD_TYPE_PIPE_WRITE)
                     ? NX_S_IFIFO : NX_S_IFCHR;
        st.st_nlink = 1;
        st.st_uid = 0;
        st.st_gid = 0;
        st.st_size = 0;
        st.st_atime = 0;
        st.st_mtime = 0;
        st.st_ctime = 0;
    }
    if (syscall_copy_to_user((void *)stat_ptr, &st, sizeof(st)) != 0) return -EFAULT;
    return 0;
}

/*
 * int fsync(int32_t fd)  (36, beta-process-abi.md 6.7)
 *
 * When it returns 0, everything written to this file through any fd, and
 * its directory entry, are on the device: the volume's sync runs, which
 * also flushes the drive's write cache. Pipes, PTYs, log and null have
 * nothing on a device and return 0. -EBADF for a closed fd, -EIO when the
 * volume could not be synced (logged by the VFS and the driver).
 */
int64_t sys_fsync_impl(uint64_t fd, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    process_t *proc = process_current();
    nx_file_t *f = nx_fd_get(proc, (int64_t)fd);
    if (!f) return -EBADF;

    vfs_file_t *vf = file_vf(f);
    if (!vf) return 0;                  /* pipe, PTY, log, null */
    if (!vf->node) return -EBADF;

    int rc = vfs_sync_node(vf->node);
    if (rc != VFS_OK) {
        log_pid_msg(proc, ": fsync FAILED, data may not be on the device\n");
        return -EIO;
    }
    return 0;
}

/*
 * int ftruncate(int32_t fd, uint64_t length)  (28, beta-process-abi.md 6.6)
 *
 * Sets the length of a regular file open for writing; growing adds zeros.
 * The offset does not move. -EBADF (closed, or not open for writing),
 * -EINVAL (not a regular file), -EFBIG, -ENOSPC, -EIO, -EROFS.
 */
int64_t sys_ftruncate_impl(uint64_t fd, uint64_t length, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    nx_file_t *f = nx_fd_get(process_current(), (int64_t)fd);
    if (!f) return -EBADF;
    if (f->type != NX_FD_TYPE_FILE) return -EINVAL;
    if (!(f->status & NX_O_WRONLY)) return -EBADF;
    vfs_file_t *vf = file_vf(f);
    if (!vf) return -EBADF;
    return nx_errno_from_vfs(vfs_truncate(vf, length));
}

/*
 * int statfs(const char *path, nx_statfs_t *buf)  (37, section 6.8)
 *
 * Describes the volume that holds an existing path. buf->size says how much
 * the caller has; at least the v1 size.
 */
int64_t sys_statfs_impl(uint64_t path_ptr, uint64_t buf_ptr, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    uint32_t size = 0;
    if (syscall_copy_from_user(&size, (const void *)buf_ptr, sizeof(size)) != 0) return -EFAULT;
    if (size < NX_STATFS_V1_SIZE) return -EINVAL;
    if (syscall_validate_ptr((void *)buf_ptr, NX_STATFS_V1_SIZE, 1) != 0) return -EFAULT;

    char path[NX_PATH_MAX];
    int rc = nx_path_from_user(process_current(), (const char *)path_ptr, path);
    if (rc < 0) return rc;

    vfs_statfs_t *vs = (vfs_statfs_t *)kzalloc(sizeof(vfs_statfs_t));
    if (!vs) return -ENOMEM;
    int64_t result = nx_errno_from_vfs(vfs_statfs(path, vs));
    if (result == 0) {
        nx_statfs_t out;
        uint8_t *z = (uint8_t *)&out;
        for (uint32_t i = 0; i < sizeof(out); i++) z[i] = 0;
        out.size = NX_STATFS_V1_SIZE;
        out.version = 1;
        out.block_size = vs->block_size;
        out.flags = vs->read_only ? NX_STATFS_READONLY : 0;
        out.total_blocks = vs->total_blocks;
        out.free_blocks = vs->free_blocks;
        uint32_t n = str_len(vs->fs_type, sizeof(out.fs_type) - 1);
        for (uint32_t i = 0; i < n; i++) out.fs_type[i] = vs->fs_type[i];
        n = str_len(vs->mount_path, sizeof(out.mount_path));
        if (n >= sizeof(out.mount_path)) {
            result = -ENAMETOOLONG;         /* never a cut-off path */
        } else {
            for (uint32_t i = 0; i < n; i++) out.mount_path[i] = vs->mount_path[i];
            if (syscall_copy_to_user((void *)buf_ptr, &out, sizeof(out)) != 0) result = -EFAULT;
        }
    }
    kfree(vs);
    return result;
}

/*
 * int64_t fs.reclaim(const char *path, uint64_t from)  (104, fs-reclaim.md)
 *
 * Frees blocks of the volume that holds @path which are marked as used and
 * have no name, a part of the volume per call. Returns where to go on (pass it
 * as @from), 0 when the volume is done, or -errno: -EPERM (not a system
 * process), -EINVAL (bad @from, or a filesystem without this), -EROFS,
 * -ENOMEM, -EIO (also a damaged volume: nothing was freed in this part).
 */
int64_t sys_fs_reclaim_impl(uint64_t path_ptr, uint64_t from, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    process_t *proc = process_current();
    if (!proc || !(proc->flags & PROC_FLAG_SYSTEM)) {
        log_pid_msg(proc, ": fs.reclaim refused, not a system process\n");
        return -EPERM;
    }
    char path[NX_PATH_MAX];
    int rc = nx_path_from_user(proc, (const char *)path_ptr, path);
    if (rc < 0) return rc;

    vfs_reclaim_t r;
    rc = vfs_reclaim(path, from, &r);
    if (rc != VFS_OK) return nx_errno_from_vfs(rc);
    if (r.next >> 63) return -EIO;             /* would look like an error */
    return (int64_t)r.next;
}

int64_t sys_readdir_impl(uint64_t path_ptr, uint64_t entries_ptr, uint64_t count, uint64_t read_ptr, uint64_t a5) {
    (void)a5;
    char path[NX_PATH_MAX];
    int rc = nx_path_from_user(process_current(), (const char *)path_ptr, path);
    if (rc < 0) return rc;
    if (count == 0 || count > 4096) return -EINVAL;
    if (syscall_validate_ptr((void *)entries_ptr, count * sizeof(vfs_dirent_t), 1) != 0) {
        return -EFAULT;
    }
    if (read_ptr && syscall_validate_ptr((void *)read_ptr, sizeof(uint32_t), 1) != 0) {
        return -EFAULT;
    }

    uint32_t nread = 0;
    int vr = vfs_readdir(path, (vfs_dirent_t *)entries_ptr, (uint32_t)count, &nread);
    if (read_ptr && syscall_copy_to_user((void *)read_ptr, &nread, sizeof(nread)) != 0) {
        return -EFAULT;
    }
    return nx_errno_from_vfs(vr);
}

/* ============ Syscalls: names ============ */

int64_t sys_mkdir_impl(uint64_t path_ptr, uint64_t mode, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    char path[NX_PATH_MAX];
    int rc = nx_path_from_user(process_current(), (const char *)path_ptr, path);
    if (rc < 0) return rc;
    return nx_errno_from_vfs(vfs_create(path, VFS_DIRECTORY, (uint32_t)mode & 07777));
}

/* Remove path after checking it is (want_dir) or is not a directory */
static int64_t remove_checked(uint64_t path_ptr, int want_dir) {
    char path[NX_PATH_MAX];
    int rc = nx_path_from_user(process_current(), (const char *)path_ptr, path);
    if (rc < 0) return rc;

    vfs_node_t node;
    int vr = vfs_stat(path, &node);
    if (vr != VFS_OK) return nx_errno_from_vfs(vr);
    int is_dir = node.type == VFS_DIRECTORY;
    if (want_dir && !is_dir) return -ENOTDIR;
    if (!want_dir && is_dir) return -EISDIR;
    return nx_errno_from_vfs(vfs_unlink(path));
}

/* int rmdir(const char *path) - directories only */
int64_t sys_rmdir_impl(uint64_t path_ptr, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    return remove_checked(path_ptr, 1);
}

/* int unlink(const char *path) - files only; -EBUSY while open anywhere */
int64_t sys_unlink_impl(uint64_t path_ptr, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    return remove_checked(path_ptr, 0);
}

/*
 * Rename or move a file or directory on one volume. Both paths are resolved
 * against the caller's cwd and checked by SIP in vfs_rename.
 */
int64_t sys_rename_impl(uint64_t old_ptr, uint64_t new_ptr, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    process_t *proc = process_current();
    char old_path[NX_PATH_MAX];
    char new_path[NX_PATH_MAX];
    int rc = nx_path_from_user(proc, (const char *)old_ptr, old_path);
    if (rc < 0) return rc;
    rc = nx_path_from_user(proc, (const char *)new_ptr, new_path);
    if (rc < 0) return rc;
    return nx_errno_from_vfs(vfs_rename(old_path, new_path));
}

/* Working directory: per process (process_t.cwd) */
int64_t sys_chdir_impl(uint64_t path_ptr, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    process_t *proc = process_current();
    if (!proc) return -EPERM;
    char path[NX_PATH_MAX];
    int rc = nx_path_from_user(proc, (const char *)path_ptr, path);
    if (rc < 0) return rc;

    vfs_node_t node;
    int vr = vfs_stat(path, &node);
    if (vr != VFS_OK) return nx_errno_from_vfs(vr);
    if (node.type != VFS_DIRECTORY) return -ENOTDIR;

    uint32_t len = str_len(path, sizeof(proc->cwd) - 1);
    for (uint32_t i = 0; i < len; i++) proc->cwd[i] = path[i];
    proc->cwd[len] = '\0';
    return 0;
}

int64_t sys_getcwd_impl(uint64_t buf_ptr, uint64_t size, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    process_t *proc = process_current();
    if (!proc) return -EPERM;
    const char *cwd = proc->cwd[0] == '/' ? proc->cwd : "/";
    uint32_t len = str_len(cwd, sizeof(proc->cwd) - 1);
    if ((uint64_t)len + 1 > size) return -ERANGE;
    if (syscall_copy_to_user((void *)buf_ptr, cwd, len + 1) != 0) return -EFAULT;
    return len;
}
