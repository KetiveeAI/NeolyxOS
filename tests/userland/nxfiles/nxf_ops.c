/*
 * NeolyxOS file commands - shared file operations. See nxf.h.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include "nxf.h"

/* open (20) flags beyond nxlibc's (beta-process-abi.md 4.3) */
#define O_EXCL_V  0x0800u

#define BUSY_SPINS 1000         /* yields before a full terminal counts as an error */

/* ============ Reading and writing ============ */

long nxf_write_all(int fd, const void *buf, size_t n) {
    const char *p = buf;
    int spins = 0;
    while (n > 0) {
        long w = nxsys_write(fd, p, n);
        if (w == -NXF_EAGAIN || w == -NXF_EINTR) {
            if (++spins > BUSY_SPINS) return w;
            nxsys_yield();
            continue;
        }
        if (w < 0) return w;
        if (w == 0 || (size_t)w > n) return -NXF_EIO;    /* no progress, or nonsense */
        spins = 0;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

long nxf_read(int fd, void *buf, size_t n) {
    for (;;) {
        long r = nxsys_read(fd, buf, n);
        if (r == -NXF_EAGAIN || r == -NXF_EINTR) { nxsys_yield(); continue; }
        if (r > 0 && (size_t)r > n) return -NXF_EIO;
        return r;
    }
}

/* ============ Messages ============ */

const char *nxf_strerror(long rc) {
    switch (-rc) {
    case 1:  return "not permitted";
    case 2:  return "no such file or folder";
    case 5:  return "input/output error";
    case 11: return "the system is busy, try again";
    case 12: return "out of memory";
    case 13: return "protected by the system, or permission denied";
    case 16: return "it is open or in use";
    case 17: return "already exists";
    case 20: return "a part of the path is not a folder";
    case 21: return "is a folder";
    case 22: return "not allowed for this name or place";
    case 23: case 24: return "too many open files";
    case 27: return "too large for this disk";
    case 28: return "no space left on the disk";
    case 30: return "read-only file or disk";
    case 32: return "nobody reads the output";
    case 36: return "path too long (255 bytes at most)";
    case 38: return "not supported by this kernel";
    case 39: return "the folder is not empty";
    case NXF_E_SAME:      return "source and target are the same file";
    case NXF_E_EXISTS:    return "already exists; not replaced (use -f to replace it)";
    case NXF_E_CHANGED:   return "the source changed while it was copied; nothing was written";
    case NXF_E_CHECK:     return "the copy did not have the right size and was removed";
    case NXF_E_NAME:      return "this name on the disk is damaged; stopped";
    case NXF_E_INUSE_CWD: return "is the current folder or holds it; cd somewhere else first";
    case NXF_E_TOO_MANY:  return "too many items; stopped";
    case NXF_E_NOT_FILE:  return "is not a regular file";
    case NXF_E_SET_ASIDE: return "failed, and the old file could not be put back; it is kept as";
    case NXF_E_OLD_LEFT:  return "done, but the replaced file could not be deleted; it is kept as";
    default: return "error";
    }
}

static size_t put_clean(char *o, size_t at, size_t cap, const char *s) {
    for (; s && *s && at + 1 < cap; s++) {
        unsigned char c = (unsigned char)*s;
        o[at++] = (c < 0x20 || c == 0x7F) ? '?' : (char)c;
    }
    return at;
}

void nxf_error(const char *cmd, const char *what, const char *why) {
    char m[NXF_PATH_MAX + 512];
    size_t n = put_clean(m, 0, sizeof(m), cmd);
    n = put_clean(m, n, sizeof(m), ": ");
    if (what) {
        n = put_clean(m, n, sizeof(m), what);
        n = put_clean(m, n, sizeof(m), ": ");
    }
    n = put_clean(m, n, sizeof(m), why);
    m[n++] = '\n';
    (void)nxf_write_all(2, m, n);       /* nowhere left to report a failure */
}

/* ============ Paths ============ */

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }

long nxf_abs(const char *path, char out[NXF_PATH_MAX]) {
    size_t n = 0;
    if (!path || !path[0]) return -NXF_ENOENT;
    if (path[0] != '/') {
        long r = nxsys_getcwd(out, NXF_PATH_MAX);
        if (r < 0) return r;
        out[NXF_PATH_MAX - 1] = '\0';
        n = strlen(out);
        if (n == 0 || out[0] != '/') return -NXF_EIO;
        while (n > 0 && out[n - 1] == '/') n--;     /* "/" becomes "" */
    }
    while (*path) {
        while (*path == '/') path++;
        size_t c = 0;
        while (path[c] && path[c] != '/') c++;
        if (c == 0) break;
        if (c == 1 && path[0] == '.') {
            /* stays */
        } else if (c == 2 && path[0] == '.' && path[1] == '.') {
            while (n > 0 && out[n - 1] != '/') n--;
            if (n > 0) n--;
        } else {
            if (n + 1 + c >= NXF_PATH_MAX) return -NXF_ENAMETOOLONG;
            out[n++] = '/';
            memcpy(out + n, path, c);
            n += c;
        }
        path += c;
    }
    if (n == 0) out[n++] = '/';
    out[n] = '\0';
    return 0;
}

int nxf_holds_cwd(const char *abs) {
    char cwd[NXF_PATH_MAX];
    if (strcmp(abs, "/") == 0) return 1;
    long r = nxsys_getcwd(cwd, sizeof(cwd));
    if (r < 0) return 1;                /* unknown: refuse rather than guess */
    cwd[sizeof(cwd) - 1] = '\0';
    size_t i = 0;                       /* names ignore case, on FAT and NXFS */
    while (abs[i] && lower(abs[i]) == lower(cwd[i])) i++;
    return abs[i] == '\0' && (cwd[i] == '\0' || cwd[i] == '/');
}

long nxf_join(const char *dir, const char *name, char out[NXF_PATH_MAX]) {
    size_t d = strlen(dir), n = strlen(name);
    while (d > 0 && dir[d - 1] == '/') d--;
    if (d + 1 + n >= NXF_PATH_MAX) return -NXF_ENAMETOOLONG;
    memmove(out, dir, d);
    out[d] = '/';
    memcpy(out + d + 1, name, n + 1);
    return 0;
}

const char *nxf_base(const char *abs) {
    const char *s = strrchr(abs, '/');
    return s ? s + 1 : abs;
}

long nxf_is_dir(const char *path) {
    nxsys_stat_t st;
    long r = nxsys_stat(path, &st);
    if (r < 0) return r;
    return (st.st_mode & NXSYS_S_IFMT) == NXSYS_S_IFDIR;
}

long nxf_unlink(const char *path) {
    return nxsys_call(NXSYS_UNLINK, (long)(uintptr_t)path, 0, 0, 0, 0);
}

/* ============ Putting a finished file in place ============ */

/* "<folder of dst>/nxcp-<pid>-<n>.<ext>" */
static long temp_name(const char *dst, int n, const char *ext, char out[NXF_PATH_MAX]) {
    char dir[NXF_PATH_MAX], name[48], num[24];
    size_t d = (size_t)(nxf_base(dst) - dst);
    memcpy(dir, dst, d);
    dir[d] = '\0';

    unsigned long pid = (unsigned long)nxsys_getpid();
    int k = (int)sizeof(num) - 1;
    num[k] = '\0';
    do { num[--k] = (char)('0' + pid % 10); pid /= 10; } while (pid && k > 0);
    strcpy(name, "nxcp-");
    strcat(name, num + k);
    size_t l = strlen(name);
    name[l] = '-';
    name[l + 1] = (char)('0' + n % 10);
    name[l + 2] = '\0';
    strcat(name, ext);
    return nxf_join(dir, name, out);
}

/* Rename from to a free temporary name next to dst. */
static long set_aside(const char *from, const char *dst, char aside[NXF_PATH_MAX]) {
    long r = -NXF_EEXIST;
    for (int n = 0; n < 10 && r == -NXF_EEXIST; n++) {
        r = temp_name(dst, n, ".replaced", aside);
        if (r == 0) r = nxsys_rename(from, aside);
    }
    return r;
}

/* Is dst there, and may it be replaced by src? 0 free, 1 replace, or -error */
static long check_target(const nxsys_stat_t *src, const char *dst, int replace) {
    nxsys_stat_t st;
    long r = nxsys_stat(dst, &st);
    if (r == -NXF_ENOENT) return 0;
    if (r < 0) return r;
    if (src->st_ino && st.st_ino == src->st_ino && st.st_size == src->st_size &&
        st.st_mode == src->st_mode) return -NXF_E_SAME;
    if ((st.st_mode & NXSYS_S_IFMT) == NXSYS_S_IFDIR) return -NXF_EISDIR;
    return replace ? 1 : -NXF_E_EXISTS;
}

/*
 * Give from (complete, same volume) the name dst. With exists, the old dst is
 * renamed first and put back if that fails, so at every moment the old or the
 * new content is on the disk under some name.
 */
static long put_in_place(const char *from, const char *dst, int exists, char aside[NXF_PATH_MAX]) {
    if (!exists) return nxsys_rename(from, dst);
    long r = set_aside(dst, dst, aside);
    if (r < 0) return r;
    r = nxsys_rename(from, dst);
    if (r < 0) return nxsys_rename(aside, dst) < 0 ? -NXF_E_SET_ASIDE : r;
    return nxf_unlink(aside) < 0 ? -NXF_E_OLD_LEFT : 0;
}

/* Data and directory entry on the device. */
static long sync_fd(int fd) {
    long r = nxsys_fsync(fd);
    return r == -NXF_ENOSYS ? 0 : r;    /* kernels before fsync write through */
}

static long sync_path(const char *path) {
    long fd = nxsys_open(path, NXSYS_O_RDONLY, 0);
    if (fd < 0) return fd;
    long r = sync_fd((int)fd);
    long c = nxsys_close((int)fd);
    return r < 0 ? r : c;
}

/* ============ Copy ============ */

static char g_buf[16384];

/* Everything from in to out. @return 0 or -error; *total counts the bytes */
static long pump(int in, int out, uint64_t *total) {
    *total = 0;
    for (;;) {
        long r = nxf_read(in, g_buf, sizeof(g_buf));
        if (r <= 0) return r;
        long w = nxf_write_all(out, g_buf, (size_t)r);
        if (w < 0) return w;
        *total += (uint64_t)r;
    }
}

long nxf_copy(const char *src, const char *dst, int replace, char aside[NXF_PATH_MAX]) {
    nxsys_stat_t st, now;
    char part[NXF_PATH_MAX];
    aside[0] = '\0';

    long r = nxsys_stat(src, &st);
    if (r < 0) return r;
    if ((st.st_mode & NXSYS_S_IFMT) == NXSYS_S_IFDIR) return -NXF_EISDIR;
    if ((st.st_mode & NXSYS_S_IFMT) != NXSYS_S_IFREG) return -NXF_E_NOT_FILE;
    long exists = check_target(&st, dst, replace);
    if (exists < 0) return exists;

    long in = nxsys_open(src, NXSYS_O_RDONLY, 0);
    if (in < 0) return in;
    long out = -NXF_EEXIST;
    for (int n = 0; n < 10 && out == -NXF_EEXIST; n++) {
        out = temp_name(dst, n, ".partial", part);
        if (out == 0) out = nxsys_open(part, NXSYS_O_WRONLY | NXSYS_O_CREATE | O_EXCL_V, 0644);
    }
    if (out < 0) { (void)nxsys_close((int)in); return out; }

    uint64_t total = 0;
    r = pump((int)in, (int)out, &total);
    if (r == 0 && total < st.st_size) r = -NXF_E_CHANGED;
    if (r == 0) r = sync_fd((int)out);
    long c = nxsys_close((int)out);
    if (r == 0) r = c;
    (void)nxsys_close((int)in);         /* only read from */

    if (r == 0) r = nxsys_stat(part, &now);
    if (r == 0 && now.st_size != total) r = -NXF_E_CHECK;
    if (r == 0) r = put_in_place(part, dst, (int)exists, aside);
    if (r < 0 && r != -NXF_E_OLD_LEFT) {
        /* If this fails too, the ".partial" name still says what it is */
        if (nxf_unlink(part) < 0) nxf_error("copy", part, "an unfinished copy was left behind");
        return r;
    }
    long s = sync_path(dst);
    return r < 0 ? r : s;
}

/* ============ Move ============ */

long nxf_move(const char *src, const char *dst, int replace,
              char aside[NXF_PATH_MAX], int *copied) {
    nxsys_stat_t st;
    aside[0] = '\0';
    *copied = 0;
    long r = nxsys_stat(src, &st);
    if (r < 0) return r;
    long exists = check_target(&st, dst, replace);
    if (exists == -NXF_E_SAME && strcmp(src, dst) != 0) {
        exists = 0;                     /* the same file under other letters: a case change */
    }
    if (exists < 0) return exists;

    /* Plain rename first: it never replaces, and it tells another volume
     * (-EINVAL) apart before the old target has to be moved out of the way. */
    r = nxsys_rename(src, dst);
    if (r == -NXF_EEXIST && exists) r = put_in_place(src, dst, 1, aside);
    if (r != -NXF_EINVAL) return r;

    /* -EINVAL: another volume, a bad name, or a folder into itself. Only a
     * file can go on: the copy fails by itself when the name is the reason. */
    if ((st.st_mode & NXSYS_S_IFMT) != NXSYS_S_IFREG) return r;
    r = nxf_copy(src, dst, replace, aside);
    if (r < 0 && r != -NXF_E_OLD_LEFT) return r;
    long d = nxf_unlink(src);
    if (d < 0) { *copied = 1; return d; }
    return r;
}

/* ============ Delete a folder with its contents ============ */

static int name_usable(const char *s) {
    size_t n = 0;
    while (n <= NXSYS_NAME_MAX && s[n]) {
        if (s[n] == '/') return 0;
        n++;
    }
    return n > 0 && n <= NXSYS_NAME_MAX;
}

static int is_dots(const char *s) { return strcmp(s, ".") == 0 || strcmp(s, "..") == 0; }

/*
 * Works down one path without recursion: list the folder, delete the files
 * seen, step into the first folder seen; when nothing is left delete the
 * folder and step up. Each step deletes something or goes deeper, and the
 * step limit ends it if a damaged disk makes that untrue.
 */
long nxf_remove_tree(const char *abs, char at[NXF_PATH_MAX]) {
    static nxsys_dirent_t ent[32];
    size_t root = strlen(abs);
    uint32_t steps = 0;
    if (root == 0 || root >= NXF_PATH_MAX) return -NXF_ENAMETOOLONG;
    memcpy(at, abs, root + 1);

    for (;;) {
        uint32_t n = 0;
        int seen = 0, deeper = 0;
        long r = nxsys_readdir(at, ent, 32, &n);
        if (r < 0) return r;
        if (n > 32) return -NXF_EIO;
        for (uint32_t i = 0; i < n && !deeper; i++) {
            if (is_dots(ent[i].name)) continue;
            if (++steps > NXF_RM_STEPS) return -NXF_E_TOO_MANY;
            if (!name_usable(ent[i].name)) return -NXF_E_NAME;
            seen = 1;
            size_t len = strlen(at);
            if ((r = nxf_join(at, ent[i].name, at)) < 0) return r;
            if (ent[i].type == NXSYS_DT_DIR) { deeper = 1; break; }
            if ((r = nxf_unlink(at)) < 0) return r;
            at[len] = '\0';
        }
        if (deeper || seen) continue;           /* list again: more than fits, or below */

        if ((r = nxsys_rmdir(at)) < 0) return r;
        size_t len = strlen(at);
        if (len <= root) return 0;              /* that was the folder asked for */
        while (len > 0 && at[len - 1] != '/') len--;
        at[len > 1 ? len - 1 : 1] = '\0';
    }
}
