/*
 * NeolyxOS - desktop implementation of the security platform seam
 * (see nxsec_platform.h)
 *
 * Saving: the new content goes to "<path>.new" and is flushed to the device
 * (fsync, drive cache included), read back and compared, then the old file
 * is removed and "<path>.new" is renamed over it (the VFS rename does not
 * replace an existing target), and the renamed file is flushed again so
 * the directory change is on the device too. A save reports success only
 * after both flushes; once it does, a power cut cannot lose it.
 *
 * States a stop (power loss, crash) can leave behind:
 *   <path> only               normal
 *   <path> and <path>.new     stopped while writing or verifying: <path> is
 *                             the good copy, the next save overwrites .new
 *   <path>.new only           stopped between the remove and the rename:
 *                             .new was verified, so it is the good copy.
 *                             Reads fall back to it, and the next save first
 *                             renames it to <path> so it is never truncated.
 * The one exception is a first save on a disk that never had <path>: a stop
 * mid-write leaves a partial ".new" only. Readers must therefore still
 * check what they read (nxpolicy checks a CRC; nxconfig skips bad lines).
 *
 * Only -ENOENT from open counts as "missing". Any other open failure is
 * NXSEC_IO_ERROR, so callers never mistake an unreadable file for a fresh
 * disk and overwrite it with defaults.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include "nxsec_platform.h"
#include "nxsyscall.h"

extern void serial_puts(const char *s);

#define NXSEC_PATH_MAX 128
#define NXSEC_VERIFY_CHUNK 256
#define NXSEC_ENOENT 2            /* kernel errno for a missing file */

static int sec_strlen(const char *s) {
    int n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

/* "<path>.new" into out; -1 when it does not fit. */
static int new_path(const char *path, char *out, int cap) {
    int n = sec_strlen(path);
    if (n == 0 || n + 5 > cap) return -1;
    for (int i = 0; i < n; i++) out[i] = path[i];
    out[n] = '.'; out[n + 1] = 'n'; out[n + 2] = 'e'; out[n + 3] = 'w'; out[n + 4] = '\0';
    return 0;
}

void nxsec_log(const char *line) {
    if (!line) return;
    serial_puts(line);
    serial_puts("\n");
}

#define NXSEC_SYS_RANDOM_GET 57
#define NXSEC_RANDOM_CHUNK   4096u   /* the kernel's per-call limit */

int nxsec_random(uint8_t *out, size_t n) {
    if (!out) return -1;
    size_t done = 0;
    while (done < n) {
        size_t want = n - done < NXSEC_RANDOM_CHUNK ? n - done : NXSEC_RANDOM_CHUNK;
        int64_t r = syscall3(NXSEC_SYS_RANDOM_GET, (int64_t)(uintptr_t)(out + done), (int64_t)want, 0);
        if (r != (int64_t)want) {
            for (size_t i = 0; i < n; i++) ((volatile uint8_t *)out)[i] = 0;
            serial_puts("[SECURITY] ERROR: random.get failed\n");
            return -1;
        }
        done += want;
    }
    return 0;
}

uint64_t nxsec_uptime_ms(void) {
    return nx_gettime();
}

/* Map an open() failure: only -ENOENT means the file does not exist. */
static int open_error(int fd) {
    return fd == -NXSEC_ENOENT ? NXSEC_IO_NOT_FOUND : NXSEC_IO_ERROR;
}

/* NXSEC_IO_OK when path exists, NXSEC_IO_NOT_FOUND, or NXSEC_IO_ERROR. */
static int probe(const char *path) {
    int fd = nx_open(path, O_RDONLY);
    if (fd < 0) return open_error(fd);
    (void)nx_close(fd);
    return NXSEC_IO_OK;
}

/* Read one file. NXSEC_IO_NOT_FOUND only when open says it is missing. */
static int read_one(const char *path, void *buf, size_t cap, size_t *len) {
    int fd = nx_open(path, O_RDONLY);
    if (fd < 0) return open_error(fd);
    size_t got = 0;
    int rc = NXSEC_IO_OK;
    for (;;) {
        if (got == cap) {
            /* Full: one more byte means the file is larger than allowed. */
            uint8_t extra;
            int64_t r = nx_read(fd, &extra, 1);
            if (r > 0) rc = NXSEC_IO_TOO_LARGE;
            else if (r < 0) rc = NXSEC_IO_ERROR;
            break;
        }
        int64_t r = nx_read(fd, (uint8_t *)buf + got, (uint64_t)(cap - got));
        if (r < 0) { rc = NXSEC_IO_ERROR; break; }
        if (r == 0) break;
        got += (size_t)r;
    }
    if (nx_close(fd) < 0 && rc == NXSEC_IO_OK) rc = NXSEC_IO_ERROR;
    *len = rc == NXSEC_IO_OK ? got : 0;
    return rc;
}

int nxsec_file_read(const char *path, void *buf, size_t cap, size_t *len) {
    if (!path || !buf || !len) return NXSEC_IO_ERROR;
    *len = 0;
    int rc = read_one(path, buf, cap, len);
    if (rc != NXSEC_IO_NOT_FOUND) return rc;
    /* A save that stopped between "remove old" and "rename new". */
    char np[NXSEC_PATH_MAX];
    if (new_path(path, np, (int)sizeof(np)) != 0) return NXSEC_IO_NOT_FOUND;
    rc = read_one(np, buf, cap, len);
    if (rc == NXSEC_IO_OK) {
        serial_puts("[SECURITY] using an unfinished save: ");
        serial_puts(np);
        serial_puts("\n");
    }
    return rc;
}

/* Compare the file at path with buf[0..len). */
static int verify_file(const char *path, const void *buf, size_t len) {
    int fd = nx_open(path, O_RDONLY);
    if (fd < 0) return NXSEC_IO_ERROR;
    uint8_t chunk[NXSEC_VERIFY_CHUNK];
    size_t off = 0;
    int rc = NXSEC_IO_OK;
    while (rc == NXSEC_IO_OK) {
        int64_t r = nx_read(fd, chunk, sizeof(chunk));
        if (r < 0) { rc = NXSEC_IO_ERROR; break; }
        if (r == 0) break;
        if (off + (size_t)r > len) { rc = NXSEC_IO_ERROR; break; }
        for (int64_t i = 0; i < r; i++) {
            if (chunk[i] != ((const uint8_t *)buf)[off + (size_t)i]) { rc = NXSEC_IO_ERROR; break; }
        }
        off += (size_t)r;
    }
    if (nx_close(fd) < 0) rc = NXSEC_IO_ERROR;
    if (rc == NXSEC_IO_OK && off != len) rc = NXSEC_IO_ERROR;
    return rc;
}

static int write_fail(const char *what, const char *path) {
    serial_puts("[SECURITY] ERROR: ");
    serial_puts(what);
    serial_puts(" ");
    serial_puts(path);
    serial_puts("\n");
    return NXSEC_IO_ERROR;
}

int nxsec_file_write(const char *path, const void *buf, size_t len) {
    if (!path || (!buf && len != 0)) return NXSEC_IO_ERROR;
    char np[NXSEC_PATH_MAX];
    if (new_path(path, np, (int)sizeof(np)) != 0) return write_fail("path too long:", path);

    /* The folder (/System/Config, /System/Security) may not exist on a
     * fresh disk. mkdir fails harmlessly when it does, and a real failure
     * shows up at the open below. Only "/System/<name>/<file>" parents are
     * created here; deeper folders must already exist. */
    (void)nx_mkdir("/System");
    {
        char dir[NXSEC_PATH_MAX];
        int n = sec_strlen(path), cut = -1;
        for (int i = n - 1; i > 0; i--) if (path[i] == '/') { cut = i; break; }
        if (cut > 0 && cut < (int)sizeof(dir)) {
            for (int i = 0; i < cut; i++) dir[i] = path[i];
            dir[cut] = '\0';
            (void)nx_mkdir(dir);
        }
    }

    /* Finish an earlier save that stopped between remove and rename, so the
     * verified ".new" (the only good copy) is not truncated below. */
    int have = probe(path);
    if (have == NXSEC_IO_ERROR) return write_fail("cannot check", path);
    if (have == NXSEC_IO_NOT_FOUND) {
        int have_new = probe(np);
        if (have_new == NXSEC_IO_ERROR) return write_fail("cannot check", np);
        if (have_new == NXSEC_IO_OK) {
            if (nx_rename(np, path) != NX_FS_OK)
                return write_fail("cannot recover the unfinished save", np);
            serial_puts("[SECURITY] recovered an unfinished save: ");
            serial_puts(path);
            serial_puts("\n");
        }
    }

    int fd = nx_open(np, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0) return write_fail("cannot create", np);
    size_t done = 0;
    int ok = 1;
    while (done < len) {
        int64_t w = nx_write(fd, (const uint8_t *)buf + done, (uint64_t)(len - done));
        if (w <= 0) { ok = 0; break; }
        done += (size_t)w;
    }
    int flushed = ok ? nx_fsync(fd) : 0;
    if (nx_close(fd) < 0) ok = 0;
    if (!ok) {
        (void)nx_remove(np);
        return write_fail("incomplete write to", np);
    }
    if (flushed < 0) {
        (void)nx_remove(np);
        return write_fail("cannot flush to the device:", np);
    }
    if (verify_file(np, buf, len) != NXSEC_IO_OK) {
        (void)nx_remove(np);
        return write_fail("read-back does not match", np);
    }
    int rm = nx_remove(path);
    if (rm != NX_FS_OK && rm != NX_FS_NOT_FOUND) {
        (void)nx_remove(np);
        return write_fail("cannot replace", path);
    }
    if (nx_rename(np, path) != NX_FS_OK) {
        /* The verified copy stays as "<path>.new"; the next read uses it. */
        return write_fail("cannot rename the new copy over", path);
    }
    /* Put the rename (directory entries) on the device as well. */
    fd = nx_open(path, O_RDONLY);
    if (fd < 0) return write_fail("cannot reopen after rename:", path);
    flushed = nx_fsync(fd);
    if (nx_close(fd) < 0 && flushed == 0) flushed = -1;
    if (flushed < 0) return write_fail("cannot flush the renamed file to the device:", path);
    return NXSEC_IO_OK;
}
