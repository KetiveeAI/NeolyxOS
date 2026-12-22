/*
 * NeolyxOS file commands - ls cat cp mv rm mkdir rmdir. See nxf.h.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdlib.h>
#include <string.h>

#include "nxf.h"

/* ============ Options ============ */

/*
 * Read leading "-abc" options made of the letters in allowed; "--" ends
 * them and a lone "-" is an operand. Bit k of *set stands for allowed[k].
 * @return index of the first operand, or -1 after reporting an unknown one
 */
static int options(int argc, char **argv, const char *cmd, const char *allowed, unsigned *set) {
    int i = 1;
    *set = 0;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (strcmp(argv[i], "--") == 0) return i + 1;
        for (const char *p = argv[i] + 1; *p; p++) {
            const char *hit = strchr(allowed, *p);
            if (!hit) { nxf_error(cmd, argv[i], "unknown option"); return -1; }
            *set |= 1u << (hit - allowed);
        }
    }
    return i;
}

static int usage(const char *text) {
    (void)nxf_write_all(2, text, strlen(text));
    return 2;
}

/* Report rc for path; returns the exit status 1. */
static int failed(const char *cmd, const char *path, long rc, const char *aside) {
    nxf_error(cmd, path, nxf_strerror(rc));
    if ((rc == -NXF_E_SET_ASIDE || rc == -NXF_E_OLD_LEFT) && aside && aside[0]) {
        nxf_error(cmd, NULL, aside);
    }
    return 1;
}

/* ============ Buffered output ============ */

typedef struct { char b[4096]; size_t n; long err; } out_t;
static out_t g_out;

static void out_flush(void) {
    if (g_out.n && !g_out.err) g_out.err = nxf_write_all(1, g_out.b, g_out.n);
    g_out.n = 0;
}

static void out_n(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (g_out.n == sizeof(g_out.b)) out_flush();
        g_out.b[g_out.n++] = s[i];
    }
}

static void out(const char *s) { out_n(s, strlen(s)); }

static void out_name(const char *s) {               /* names are untrusted */
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        out_n((c < 0x20 || c == 0x7F) ? "?" : s, 1);
    }
}

static void out_u64(uint64_t v, int width) {
    char d[24];
    int k = (int)sizeof(d);
    do { d[--k] = (char)('0' + v % 10); v /= 10; } while (v);
    for (int pad = (int)sizeof(d) - k; pad < width; pad++) out(" ");
    out_n(d + k, sizeof(d) - (size_t)k);
}

/* Last flush. A reader that went away (ls | head) is no error to report. */
static int out_end(const char *cmd, int status) {
    out_flush();
    if (!g_out.err) return status;
    if (g_out.err != -NXF_EPIPE) nxf_error(cmd, "output", nxf_strerror(g_out.err));
    g_out.err = 0;
    return 1;
}

/* ============ ls ============ */

static int by_name(const void *a, const void *b) {
    return strcmp(((const nxsys_dirent_t *)a)->name, ((const nxsys_dirent_t *)b)->name);
}

/*
 * All entries of a folder, malloc'd. readdir (30) has no position, so the
 * array grows until the folder fits; *cut is set when it does not fit the
 * kernel's limit.
 */
static long read_folder(const char *path, nxsys_dirent_t **list, uint32_t *count, int *cut) {
    uint32_t cap = 64;
    *list = NULL;
    *count = 0;
    *cut = 0;
    for (;;) {
        nxsys_dirent_t *e = malloc((size_t)cap * sizeof(*e));
        if (!e) return -NXF_ENOMEM;
        uint32_t n = 0;
        long r = nxsys_readdir(path, e, cap, &n);
        if (r < 0 || n > cap) { free(e); return r < 0 ? r : -NXF_EIO; }
        if (n < cap || cap >= NXF_LIST_MAX) {
            for (uint32_t i = 0; i < n; i++) e[i].name[NXSYS_NAME_MAX] = '\0';
            *list = e;
            *count = n;
            *cut = n == cap;
            return 0;
        }
        free(e);
        cap *= 4;
        if (cap > NXF_LIST_MAX) cap = NXF_LIST_MAX;
    }
}

static void ls_entry(const char *name, int dir, uint64_t size, int details) {
    if (details) {
        out(dir ? "folder " : "file   ");
        if (dir) out("           -");
        else out_u64(size, 12);
        out("  ");
    }
    out_name(name);
    out(dir ? "/\n" : "\n");
}

#define LS_USAGE "usage: ls [-a] [-l] [file or folder]...\n" \
                 "  -a  also names that start with \".\"    -l  type and size in bytes\n"

int nxf_ls(int argc, char **argv) {
    unsigned opt;
    int i = options(argc, argv, "ls", "al", &opt);
    if (i < 0) return usage(LS_USAGE);
    int all = opt & 1u, details = (opt & 2u) != 0, status = 0;
    static char here[] = ".";
    char *one[] = { here };
    int count = argc - i;
    char **paths = argv + i;
    if (count == 0) { paths = one; count = 1; }

    for (int k = 0; k < count && !g_out.err; k++) {
        nxsys_stat_t st;
        long r = nxsys_stat(paths[k], &st);
        if (r < 0) { out_flush(); status = failed("ls", paths[k], r, NULL); continue; }
        if ((st.st_mode & NXSYS_S_IFMT) != NXSYS_S_IFDIR) {
            ls_entry(paths[k], 0, st.st_size, details);
            continue;
        }
        nxsys_dirent_t *e;
        uint32_t n;
        int cut;
        r = read_folder(paths[k], &e, &n, &cut);
        if (r < 0) { out_flush(); status = failed("ls", paths[k], r, NULL); continue; }
        qsort(e, n, sizeof(*e), by_name);
        if (count > 1) { if (k) out("\n"); out_name(paths[k]); out(":\n"); }
        for (uint32_t j = 0; j < n; j++) {
            if (e[j].name[0] == '.' && !all) continue;
            ls_entry(e[j].name, e[j].type == NXSYS_DT_DIR, e[j].size, details);
        }
        free(e);
        if (cut) {
            out_flush();
            nxf_error("ls", paths[k], "more than 4096 entries; the rest is not shown");
            status = 1;
        }
    }
    return out_end("ls", status);
}

/* ============ cat ============ */

/* Is fd the regular file standard output goes to? Reading it would never end. */
static int is_output(int fd) {
    nxsys_stat_t a, b;
    if (nxsys_call(NXSYS_FSTAT, fd, (long)(uintptr_t)&a, 0, 0, 0) < 0) return 0;
    if (nxsys_call(NXSYS_FSTAT, 1, (long)(uintptr_t)&b, 0, 0, 0) < 0) return 0;
    return (a.st_mode & NXSYS_S_IFMT) == NXSYS_S_IFREG &&
           (b.st_mode & NXSYS_S_IFMT) == NXSYS_S_IFREG && a.st_ino && a.st_ino == b.st_ino;
}

int nxf_cat(int argc, char **argv) {
    static char buf[16384];
    unsigned opt;
    int i = options(argc, argv, "cat", "", &opt), status = 0;
    if (i < 0) return usage("usage: cat [file]...   (\"-\" or no file: what is typed or piped in)\n");
    static char dash[] = "-";
    char *one[] = { dash };
    int count = argc - i;
    char **paths = argv + i;
    if (count == 0) { paths = one; count = 1; }

    for (int k = 0; k < count; k++) {
        int input = strcmp(paths[k], "-") == 0;
        long fd = input ? 0 : nxsys_open(paths[k], NXSYS_O_RDONLY, 0);
        if (fd < 0) { status = failed("cat", paths[k], fd, NULL); continue; }
        long r = 1, w = 0;
        if (is_output((int)fd)) {
            nxf_error("cat", paths[k], "is also the output file");
            status = 1;
        } else {
            while ((r = nxf_read((int)fd, buf, sizeof(buf))) > 0 &&
                   (w = nxf_write_all(1, buf, (size_t)r)) == 0) { }
        }
        if (!input) (void)nxsys_close((int)fd);
        if (r < 0) status = failed("cat", paths[k], r, NULL);
        if (w < 0) {
            if (w != -NXF_EPIPE) nxf_error("cat", "output", nxf_strerror(w));
            return 1;
        }
    }
    return status;
}

/* ============ cp and mv ============ */

/*
 * Full source path and full target path of one operand; a target folder
 * receives the source's name.
 */
static long resolve(const char *src, const char *dst_abs, int into,
                    char from[NXF_PATH_MAX], char to[NXF_PATH_MAX]) {
    long r = nxf_abs(src, from);
    if (r < 0) return r;
    if (!into) { memcpy(to, dst_abs, strlen(dst_abs) + 1); return 0; }
    if (!nxf_base(from)[0]) return -NXF_E_INUSE_CWD;        /* "/" */
    return nxf_join(dst_abs, nxf_base(from), to);
}

static int copy_or_move(int argc, char **argv, const char *cmd, int move, const char *text) {
    unsigned opt;
    char dst[NXF_PATH_MAX], from[NXF_PATH_MAX], to[NXF_PATH_MAX], aside[NXF_PATH_MAX];
    int i = options(argc, argv, cmd, "f", &opt), status = 0;
    if (i < 0 || argc - i < 2) return usage(text);
    const char *target = argv[argc - 1];

    long r = nxf_abs(target, dst);
    if (r < 0) return failed(cmd, target, r, NULL);
    long into = nxf_is_dir(dst);
    if (into < 0 && into != -NXF_ENOENT) return failed(cmd, target, into, NULL);
    if (into < 0) into = 0;
    if (!into && target[strlen(target) - 1] == '/') {
        nxf_error(cmd, target, "no such folder");
        return 1;
    }
    if (!into && argc - i > 2) {
        nxf_error(cmd, target, "must be a folder to take several files");
        return 1;
    }

    for (; i < argc - 1; i++) {
        int copied = 0;
        aside[0] = '\0';
        r = resolve(argv[i], dst, (int)into, from, to);
        if (r == 0 && move && nxf_holds_cwd(from)) r = -NXF_E_INUSE_CWD;
        if (r == 0) {
            r = move ? nxf_move(from, to, opt & 1u, aside, &copied)
                     : nxf_copy(from, to, opt & 1u, aside);
        }
        if (r == 0) continue;
        status = 1;
        if (copied) {
            nxf_error(cmd, argv[i], "was copied, but the original could not be deleted");
            (void)failed(cmd, argv[i], r, NULL);
        } else if (r == -NXF_EISDIR && !move && nxf_is_dir(from) == 1) {
            nxf_error(cmd, argv[i], "is a folder; cp copies files only");
        } else if (r == -NXF_EISDIR || r == -NXF_E_EXISTS) {
            (void)failed(cmd, to, r, NULL);                 /* about the target */
        } else if (r == -NXF_EINVAL && move && nxf_is_dir(from) == 1) {
            nxf_error(cmd, argv[i], "a folder can only be moved on the same disk, and not into itself");
        } else {
            (void)failed(cmd, argv[i], r, aside);
        }
    }
    return status;
}

int nxf_cp(int argc, char **argv) {
    return copy_or_move(argc, argv, "cp", 0,
        "usage: cp [-f] file target   or   cp [-f] file... folder\n"
        "  -f  replace files that exist (without it they are left alone)\n");
}

int nxf_mv(int argc, char **argv) {
    return copy_or_move(argc, argv, "mv", 1,
        "usage: mv [-f] source target   or   mv [-f] source... folder\n"
        "  -f  replace files that exist (without it they are left alone)\n");
}

/* ============ rm, mkdir, rmdir ============ */

int nxf_rm(int argc, char **argv) {
    unsigned opt;
    char abs[NXF_PATH_MAX], at[NXF_PATH_MAX];
    int i = options(argc, argv, "rm", "rf", &opt), status = 0;
    int tree = opt & 1u, quiet = (opt & 2u) != 0;
    if (i < 0 || (i >= argc && !quiet)) {
        return usage("usage: rm [-r] [-f] path...\n"
                     "  -r  also folders, with everything in them    -f  no error for a missing path\n"
                     "Deleted files cannot be brought back.\n");
    }
    for (; i < argc; i++) {
        long r = nxf_abs(argv[i], abs);
        long dir = r < 0 ? r : nxf_is_dir(abs);
        if (dir == -NXF_ENOENT && quiet) continue;
        if (dir < 0) { status = failed("rm", argv[i], dir, NULL); continue; }
        if (!dir) {
            if ((r = nxf_unlink(abs)) < 0) status = failed("rm", argv[i], r, NULL);
            continue;
        }
        if (!tree) {
            nxf_error("rm", argv[i], "is a folder (rmdir deletes an empty one, rm -r one with everything in it)");
            status = 1;
            continue;
        }
        if (nxf_holds_cwd(abs)) { status = failed("rm", argv[i], -NXF_E_INUSE_CWD, NULL); continue; }
        if ((r = nxf_remove_tree(abs, at)) < 0) {
            status = failed("rm", at, r, NULL);
            nxf_error("rm", argv[i], "stopped; what was not deleted yet is still there");
        }
    }
    return status;
}

/* Create abs and the folders above it that are missing. */
static long make_parents(const char *abs) {
    char p[NXF_PATH_MAX];
    size_t n = 0;
    do {
        n++;
        while (abs[n] && abs[n] != '/') n++;
        memcpy(p, abs, n);
        p[n] = '\0';
        long dir = nxf_is_dir(p);
        if (dir == 0) return -20;                           /* -ENOTDIR */
        if (dir < 0 && dir != -NXF_ENOENT) return dir;
        if (dir < 0) {
            long r = nxsys_mkdir(p, 0755);
            if (r < 0) return r;
        }
    } while (abs[n]);
    return 0;
}

int nxf_mkdir(int argc, char **argv) {
    unsigned opt;
    char abs[NXF_PATH_MAX];
    int i = options(argc, argv, "mkdir", "p", &opt), status = 0;
    if (i < 0 || i >= argc) {
        return usage("usage: mkdir [-p] folder...\n"
                     "  -p  also the folders above it; no error when it exists\n");
    }
    for (; i < argc; i++) {
        long r = nxf_abs(argv[i], abs);
        if (r == 0) {
            if ((opt & 1u) && strcmp(abs, "/") != 0) r = make_parents(abs);
            else if (!(opt & 1u)) r = nxsys_mkdir(abs, 0755);
        }
        if (r < 0) status = failed("mkdir", argv[i], r, NULL);
    }
    return status;
}

int nxf_rmdir(int argc, char **argv) {
    unsigned opt;
    char abs[NXF_PATH_MAX];
    int i = options(argc, argv, "rmdir", "", &opt), status = 0;
    if (i < 0 || i >= argc) return usage("usage: rmdir folder...   (empty folders only)\n");
    for (; i < argc; i++) {
        long r = nxf_abs(argv[i], abs);
        if (r == 0) r = nxf_holds_cwd(abs) ? -NXF_E_INUSE_CWD : nxsys_rmdir(abs);
        if (r < 0) status = failed("rmdir", argv[i], r, NULL);
    }
    return status;
}
