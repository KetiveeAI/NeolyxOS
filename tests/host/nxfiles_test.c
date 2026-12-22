/*
 * Host test: file commands ls cat cp mv rm mkdir rmdir (tests/userland/nxfiles)
 *
 * The commands run over a simulated file system with the kernel's rules:
 * rename never replaces (-EEXIST) and never crosses a volume (-EINVAL),
 * unlink and rename refuse open files (-EBUSY), readdir has no position and
 * lists "." and "..", names ignore case. The test can shorten writes, limit
 * the disk's space and make any single call fail.
 *
 * gcc -std=c11 -O1 -Wall -Wextra -fsanitize=address,undefined -Itests/userland/nxfiles \
 *     -idirafter sdk/libc/include tests/host/nxfiles_test.c \
 *     tests/userland/nxfiles/nxf_ops.c tests/userland/nxfiles/nxf_cmds.c -o nxfiles_test
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "nxf.h"

static int g_checks, g_failed;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_failed++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ============ The simulated disk ============ */

#define NODES 6000
#define FDS   16
typedef struct { int used, dir; char path[256]; char *data; size_t size; int open; } node_t;
typedef struct { int used; node_t *n; size_t pos; int wr; } fd_t;

static node_t N[NODES];
static fd_t   F[FDS];
static char   g_cwd[256] = "/u";
static size_t g_space = 1u << 20, g_chunk = 1u << 20;
static char   g_out_text[400000]; static size_t g_out_len, g_out_cap = sizeof(g_out_text) - 1;
static char   g_err_text[8192]; static size_t g_err_len;
static const char *g_in = ""; static size_t g_in_pos;
static node_t *g_out_file;              /* fd 1 is this file, for "cat x >> x" */
static int    g_calls, g_fail_at;       /* the g_fail_at-th changing call fails */
static long   g_fail_with;
static int    g_shrink_reads;           /* reads end early */

static int inject(void) { return ++g_calls == g_fail_at; }

static node_t *find(const char *p) {
    for (int i = 0; i < NODES; i++) if (N[i].used && !strcasecmp(N[i].path, p)) return &N[i];
    return NULL;
}
static const char *full(const char *p) {
    static char b[4][256]; static int k;
    char *o = b[k = (k + 1) % 4];
    if (nxf_abs(p, o) < 0) return "/bad";
    return o;
}
static int volume(const char *p) { return !strncasecmp(p, "/usb/", 5) || !strcasecmp(p, "/usb"); }
static node_t *parent(const char *p) {
    char d[256];
    strcpy(d, p);
    char *s = strrchr(d, '/');
    if (s == d) d[1] = '\0'; else *s = '\0';
    return find(d);
}
static size_t used_space(int vol) {
    size_t t = 0;
    for (int i = 0; i < NODES; i++) if (N[i].used && volume(N[i].path) == vol) t += N[i].size;
    return t;
}
static node_t *make(const char *p, int dir, const char *data, size_t n) {
    for (int i = 0; i < NODES; i++) if (!N[i].used) {
        N[i] = (node_t){ .used = 1, .dir = dir, .size = n };
        snprintf(N[i].path, sizeof(N[i].path), "%s", p);
        N[i].data = malloc(n + 1);
        if (n) memcpy(N[i].data, data, n);
        return &N[i];
    }
    abort();
}
static node_t *file(const char *p, const char *text) { return make(p, 0, text, strlen(text)); }
static void folder(const char *p) { make(p, 1, "", 0); }

static void reset(void) {
    for (int i = 0; i < NODES; i++) if (N[i].used) { free(N[i].data); N[i].used = 0; }
    memset(F, 0, sizeof(F));
    strcpy(g_cwd, "/u");
    g_space = 1u << 20; g_chunk = 1u << 20;
    g_calls = g_fail_at = g_shrink_reads = 0;
    g_out_cap = sizeof(g_out_text) - 1;
    g_out_file = NULL; g_in = ""; g_in_pos = 0;
    folder("/"); folder("/u"); folder("/u/d"); folder("/usb");
}
static int has(const char *p, const char *text) {
    node_t *n = find(p);
    return n && !n->dir && n->size == strlen(text) && !memcmp(n->data, text, n->size);
}
static int count_like(const char *part) {
    int c = 0;
    for (int i = 0; i < NODES; i++) c += N[i].used && strstr(N[i].path, part) != NULL;
    return c;
}

/* ---- System calls ---- */
long nxsys_getpid(void) { return 42; }
long nxsys_yield(void) { return 0; }
long nxsys_getcwd(char *b, size_t n) { if (strlen(g_cwd) + 1 > n) return -40; strcpy(b, g_cwd); return (long)strlen(b); }
static void fill(const node_t *n, nxsys_stat_t *st) {
    memset(st, 0, sizeof(*st));
    st->st_ino = (uint64_t)(n - N) + 1;
    st->st_mode = n->dir ? NXSYS_S_IFDIR | 0755 : NXSYS_S_IFREG | 0644;
    st->st_size = n->size;
}
long nxsys_stat(const char *p, nxsys_stat_t *st) {
    node_t *n = find(full(p));
    if (!n) return -2;
    fill(n, st);
    return 0;
}
long nxsys_open(const char *p, uint32_t fl, uint32_t mode) {
    (void)mode;
    const char *a = full(p);
    node_t *n = find(a);
    if ((fl & NXSYS_O_WRONLY) && inject()) return g_fail_with;
    if (n && (fl & NXSYS_O_CREATE) && (fl & 0x800)) return -17;
    if (!n) {
        if (!(fl & NXSYS_O_CREATE)) return -2;
        if (!parent(a)) return -2;
        n = make(a, 0, "", 0);
    }
    if (n->dir && (fl & NXSYS_O_WRONLY)) return -21;
    for (int i = 3; i < FDS; i++) if (!F[i].used) { F[i] = (fd_t){ 1, n, 0, (fl & NXSYS_O_WRONLY) != 0 }; n->open++; return i; }
    return -24;
}
long nxsys_close(int fd) {
    if (fd < 3 || fd >= FDS || !F[fd].used) return -9;
    int wr = F[fd].wr;
    F[fd].used = 0;
    F[fd].n->open--;
    return wr && inject() ? g_fail_with : 0;
}
long nxsys_read(int fd, void *b, size_t n) {
    if (fd == 0) { size_t l = strlen(g_in) - g_in_pos; if (n > l) n = l; memcpy(b, g_in + g_in_pos, n); g_in_pos += n; return (long)n; }
    if (fd < 3 || !F[fd].used) return -9;
    if (F[fd].n->dir) return -21;
    size_t l = F[fd].n->size - F[fd].pos;
    if (g_shrink_reads && F[fd].pos) l = 0;
    if (n > l) n = l;
    if (n > 5000) n = 5000;
    memcpy(b, F[fd].n->data + F[fd].pos, n);
    F[fd].pos += n;
    return (long)n;
}
static long sink(char *t, size_t cap, size_t *len, const void *b, size_t n) {
    if (*len >= cap) return -32;
    if (n > cap - *len) n = cap - *len;
    memcpy(t + *len, b, n);
    *len += n;
    t[*len] = '\0';
    return (long)n;
}
long nxsys_write(int fd, const void *b, size_t n) {
    static int again;
    if (fd == 1) return ++again % 5 == 0 ? -11 : sink(g_out_text, g_out_cap, &g_out_len, b, n > 700 ? 700 : n);
    if (fd == 2) return sink(g_err_text, sizeof(g_err_text) - 1, &g_err_len, b, n);
    if (fd < 3 || !F[fd].used || !F[fd].wr) return -9;
    if (inject()) return g_fail_with;
    size_t room = g_space - used_space(volume(F[fd].n->path));
    if (n > g_chunk) n = g_chunk;
    if (n > room) n = room;                 /* a short write, then -ENOSPC, as FAT does */
    if (n == 0) return -28;
    node_t *f = F[fd].n;
    f->data = realloc(f->data, f->size + n + 1);
    memcpy(f->data + f->size, b, n);
    f->size += n;
    return (long)n;
}
long nxsys_fsync(int fd) { return !F[fd].used ? -9 : F[fd].wr && inject() ? g_fail_with : 0; }
static int empty_dir(const node_t *d) {
    size_t l = strlen(d->path);
    for (int i = 0; i < NODES; i++) if (N[i].used && !strncasecmp(N[i].path, d->path, l) && N[i].path[l] == '/') return 0;
    return 1;
}
static long drop(node_t *n) { free(n->data); n->used = 0; return 0; }
long nxsys_rmdir(const char *p) {
    node_t *n = find(full(p));
    if (!n) return -2;
    if (!n->dir) return -20;
    if (inject()) return g_fail_with;
    return empty_dir(n) ? drop(n) : -39;
}
long nxsys_mkdir(const char *p, uint32_t m) {
    (void)m;
    const char *a = full(p);
    if (find(a)) return -17;
    if (!parent(a)) return -2;
    if (inject()) return g_fail_with;
    folder(a);
    return 0;
}
long nxsys_rename(const char *a, const char *b) {
    const char *x = full(a), *y = full(b);
    node_t *n = find(x), *t = find(y);
    if (!n) return -2;
    if (n->open) return -16;
    if (inject()) return g_fail_with;
    if (!parent(y)) return -2;
    if (volume(x) != volume(y)) return -22;
    if (t && t != n) return -17;
    size_t l = strlen(x);
    if (n->dir && !strncasecmp(y, x, l) && y[l] == '/') return -22;
    char old[256], new[256];
    strcpy(old, n->path); strcpy(new, y);
    for (int i = 0; i < NODES; i++) if (N[i].used && !strncasecmp(N[i].path, old, l) && (N[i].path[l] == '/' || !N[i].path[l])) {
        char r[600];
        snprintf(r, sizeof(r), "%s%s", new, N[i].path + l);
        snprintf(N[i].path, sizeof(N[i].path), "%.255s", r);
    }
    return 0;
}
long nxsys_readdir(const char *p, nxsys_dirent_t *e, uint32_t cap, uint32_t *got) {
    const node_t *d = find(full(p));
    *got = 0;
    if (cap == 0 || cap > 4096) return -22;
    if (!d) return -2;
    if (!d->dir) return -20;
    size_t l = strlen(d->path) == 1 ? 0 : strlen(d->path);
    for (int i = -2; i < NODES && *got < cap; i++) {
        const char *name = i == -2 ? "." : "..";
        if (i >= 0) {
            if (!N[i].used || strncasecmp(N[i].path, d->path, l) || N[i].path[l] != '/' || !N[i].path[l + 1]) continue;
            name = N[i].path + l + 1;
            if (strchr(name, '/')) {
                if (strncmp(name, "EVIL", 4)) continue;     /* a damaged name with "/" in it */
            }
        }
        nxsys_dirent_t *o = &e[(*got)++];
        memset(o, 0, sizeof(*o));
        snprintf(o->name, sizeof(o->name), "%s", name);
        o->type = i < 0 || N[i].dir ? NXSYS_DT_DIR : NXSYS_DT_FILE;
        o->size = i < 0 ? 0 : N[i].size;
    }
    return 0;
}
long nxsys_call(long num, long a, long b, long c, long d, long e) {
    (void)c; (void)d; (void)e;
    if (num == NXSYS_UNLINK) {
        node_t *n = find(full((const char *)a));
        if (!n) return -2;
        if (n->dir) return -21;
        if (n->open) return -16;
        if (inject()) return g_fail_with;
        return drop(n);
    }
    if (num == NXSYS_FSTAT) {
        const node_t *n = a == 1 ? g_out_file : a >= 3 && F[a].used ? F[a].n : NULL;
        if (n) fill(n, (nxsys_stat_t *)b); else memset((void *)b, 0, sizeof(nxsys_stat_t));
        return 0;
    }
    return -38;
}

/* ============ Running a command ============ */

typedef int (*cmd_fn)(int, char **);
static int run(cmd_fn fn, const char *line) {
    static char b[2048];
    char *v[32];
    int n = 0;
    snprintf(b, sizeof(b), "%s", line);
    for (char *p = strtok(b, " "); p && n < 31; p = strtok(NULL, " ")) v[n++] = p;
    v[n] = NULL;
    g_out_len = g_err_len = 0;
    g_out_text[0] = g_err_text[0] = '\0';
    g_calls = 0;
    int st = fn(n, v);
    for (int i = 3; i < FDS; i++) if (F[i].used) { CHECK(0, "%s: left fd %d open", line, i); F[i].used = 0; }
    return st;
}
#define RUN(fn, line, want) do { int st_ = run(fn, line); CHECK(st_ == (want), "%s: status %d, \"%s\"", line, st_, g_err_text); } while (0)
#define SAYS(t) CHECK(strstr(g_err_text, t) != NULL, "message \"%s\" lacks \"%s\"", g_err_text, t)

static void test_paths(void) {
    static const struct { const char *in, *out; } t[] = {
        { "a", "/u/a" }, { "./a//b/", "/u/a/b" }, { "../a", "/a" }, { "../../..", "/" }, { "/", "/" },
        { "/a/../../b/.", "/b" }, { "..a/...", "/u/..a/..." }, { ".", "/u" } };
    char o[256];
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        CHECK(nxf_abs(t[i].in, o) == 0 && !strcmp(o, t[i].out), "abs %s -> %s", t[i].in, o);
    CHECK(nxf_abs("", o) == -2, "empty path");
    char big[300];
    memset(big, 'x', 299); big[299] = '\0';
    CHECK(nxf_abs(big, o) == -36, "long path");
    big[253] = '\0'; big[0] = '/';
    CHECK(nxf_abs(big, o) == 0, "253 bytes");
    CHECK(nxf_join("/u", big + 1, o) == 0 && nxf_join("/u/dd", big + 1, o) == -36, "join limit");
    CHECK(nxf_holds_cwd("/u") && nxf_holds_cwd("/U") && nxf_holds_cwd("/") && !nxf_holds_cwd("/u/d") && !nxf_holds_cwd("/ux"), "cwd test");
    strcpy(g_cwd, "/");
    CHECK(nxf_abs("a", o) == 0 && !strcmp(o, "/a"), "from the root");
    strcpy(g_cwd, "/u");
}

static void test_ls_cat(void) {
    reset();
    file("/u/b.txt", "12345"); file("/u/a.txt", ""); file("/u/.hid", "x"); file("/u/bad\x1b[2Jname", "");
    RUN(nxf_ls, "ls", 0);
    CHECK(!strcmp(g_out_text, "a.txt\nb.txt\nbad?[2Jname\nd/\n"), "ls: \"%s\"", g_out_text);
    RUN(nxf_ls, "ls -a", 0);
    CHECK(!strcmp(g_out_text, "./\n../\n.hid\na.txt\nb.txt\nbad?[2Jname\nd/\n"), "ls -a: \"%s\"", g_out_text);
    RUN(nxf_ls, "ls -l b.txt", 0);
    CHECK(!strcmp(g_out_text, "file              5  b.txt\n"), "ls -l: \"%s\"", g_out_text);
    RUN(nxf_ls, "ls d nope", 1);
    CHECK(!strcmp(g_out_text, "d:\n"), "two paths: \"%s\"", g_out_text);
    SAYS("ls: nope: no such file or folder");
    RUN(nxf_ls, "ls -z", 2);
    char p[64];
    for (int i = 0; i < 300; i++) { snprintf(p, sizeof(p), "/u/d/f%03d", i); file(p, ""); }
    RUN(nxf_ls, "ls d", 0);
    CHECK(g_out_len == 300 * 5 && !strncmp(g_out_text + 299 * 5, "f299\n", 5), "300 entries");
    for (int i = 0; i < 4200; i++) { snprintf(p, sizeof(p), "/u/d/g%04d", i); file(p, ""); }
    RUN(nxf_ls, "ls d", 1);
    SAYS("the rest is not shown");
    g_out_cap = 1000;
    RUN(nxf_ls, "ls d", 1);
    CHECK(!strstr(g_err_text, "output"), "a closed pipe is quiet");
    reset();

    file("/u/a", "AA\n"); file("/u/b", "BB\n");
    RUN(nxf_cat, "cat a b", 0);
    CHECK(!strcmp(g_out_text, "AA\nBB\n"), "cat: \"%s\"", g_out_text);
    g_in = "typed\n";
    RUN(nxf_cat, "cat", 0);
    CHECK(!strcmp(g_out_text, "typed\n"), "cat stdin");
    g_in_pos = 0;
    RUN(nxf_cat, "cat a - nope d", 1);
    CHECK(!strcmp(g_out_text, "AA\ntyped\n"), "cat -");
    SAYS("nope: no such file"); SAYS("d: is a folder");
    g_out_file = find("/u/a");
    RUN(nxf_cat, "cat a", 1);
    SAYS("is also the output file");
}

static void test_cp(void) {
    static char big[40001];
    for (int i = 0; i < 40000; i++) big[i] = (char)('a' + i % 23);
    reset();
    file("/u/a", big); file("/u/old", "OLD");
    g_chunk = 37;                                   /* short writes all the way */
    RUN(nxf_cp, "cp a new", 0);
    CHECK(has("/u/new", big) && has("/u/a", big), "short writes copy everything");
    RUN(nxf_cp, "cp a old", 1);
    SAYS("not replaced (use -f");
    CHECK(has("/u/old", "OLD"), "kept without -f");
    RUN(nxf_cp, "cp -f a old", 0);
    CHECK(has("/u/old", big), "replaced with -f");
    RUN(nxf_cp, "cp a d", 0);
    CHECK(has("/u/d/a", big), "into a folder");
    RUN(nxf_cp, "cp -f a A", 1); SAYS("same file");
    RUN(nxf_cp, "cp a ./d/../a", 1); SAYS("same file");
    CHECK(has("/u/a", big), "the source survives a copy onto itself");
    RUN(nxf_cp, "cp d x", 1); SAYS("cp copies files only");
    RUN(nxf_cp, "cp a nodir/", 1); SAYS("no such folder");
    RUN(nxf_cp, "cp a nodir/x", 1); SAYS("no such file");
    RUN(nxf_cp, "cp a new old", 1); SAYS("must be a folder");
    RUN(nxf_cp, "cp nope b", 1); SAYS("nope: no such");
    RUN(nxf_cp, "cp a", 2);
    RUN(nxf_cp, "cp a new /usb", 0);
    CHECK(has("/usb/a", big) && has("/usb/new", big), "several files to another volume");
    folder("/u/t"); folder("/u/t/a");
    RUN(nxf_cp, "cp -f a t", 1); SAYS("/u/t/a: is a folder");
    file("/u/empty", "");
    RUN(nxf_cp, "cp empty e2", 0);
    CHECK(has("/u/e2", ""), "empty file");
    CHECK(count_like("nxcp-") == 0, "no temporary files");

    /* Leftovers of an interrupted copy do not get in the way */
    file("/u/nxcp-42-0.partial", "junk");
    RUN(nxf_cp, "cp a n2", 0);
    CHECK(has("/u/n2", big) && has("/u/nxcp-42-0.partial", "junk"), "foreign temporary file untouched");

    /* Full disk, at many sizes: the target is never there half-written */
    for (size_t room = 0; room < 40000; room += 1999) {
        reset();
        file("/u/a", big); file("/u/old", "OLD");
        g_space = used_space(0) + room;
        RUN(nxf_cp, "cp a new", 1); SAYS("no space left");
        CHECK(!find("/u/new") && count_like("nxcp-") == 0, "nothing left at %zu", room);
        RUN(nxf_cp, "cp -f a old", 1);
        CHECK(has("/u/old", "OLD"), "old file whole at %zu", room);
    }
    reset();
    file("/u/a", big);
    g_shrink_reads = 1;
    RUN(nxf_cp, "cp a new", 1); SAYS("changed while");
    CHECK(!find("/u/new"), "short source gives no target");
}

/*
 * Make every changing call of the command fail in turn. After each run old
 * and new content must each be somewhere, and a file with the target's name
 * must be complete.
 */
static void every_failure(cmd_fn fn, const char *line, const char *src, const char *dst, int had_old, int move) {
    for (int at = 1; at < 60; at++) {
        reset();
        file(src, "NEW CONTENT");
        if (had_old) file(dst, "OLD");
        g_fail_at = at; g_fail_with = -5; g_chunk = 4;
        int st = run(fn, line);
        int hit = g_calls >= at;
        if (!hit) { CHECK(st == 0 && has(dst, "NEW CONTENT") && at > 1, "%s: clean run %d", line, st); return; }
        CHECK(st == 1 && g_err_len > 0, "%s: failure %d is reported (status %d)", line, at, st);
        CHECK(!find(dst) || has(dst, "NEW CONTENT") || (had_old && has(dst, "OLD")), "%s: failure %d left a bad target", line, at);
        CHECK(has(src, "NEW CONTENT") || (move && has(dst, "NEW CONTENT")), "%s: failure %d lost the source", line, at);
        if (had_old && !has(dst, "NEW CONTENT")) CHECK(has(dst, "OLD"), "%s: failure %d lost the old file", line, at);
    }
    CHECK(0, "%s: never finished", line);
}

static void test_mv(void) {
    reset();
    file("/u/a", "A"); file("/u/b", "B");
    RUN(nxf_mv, "mv a c", 0);
    CHECK(has("/u/c", "A") && !find("/u/a"), "rename");
    RUN(nxf_mv, "mv c b", 1); SAYS("not replaced");
    CHECK(has("/u/b", "B") && has("/u/c", "A"), "both kept");
    RUN(nxf_mv, "mv -f c b", 0);
    CHECK(has("/u/b", "A") && !find("/u/c") && count_like("nxcp-") == 0, "replace");
    RUN(nxf_mv, "mv b B", 0);
    CHECK(find("/u/b") && !strcmp(find("/u/b")->path, "/u/B"), "case change");
    RUN(nxf_mv, "mv B B", 1); SAYS("same file");
    RUN(nxf_mv, "mv B d", 0);
    CHECK(has("/u/d/B", "A"), "into a folder");
    RUN(nxf_mv, "mv d d2", 0);
    CHECK(has("/u/d2/B", "A"), "folder");
    folder("/u/e");
    RUN(nxf_mv, "mv d2 d2/x", 1); SAYS("not into itself");
    RUN(nxf_mv, "mv d2 /usb", 1); SAYS("same disk");
    CHECK(has("/u/d2/B", "A"), "folder stays");
    RUN(nxf_mv, "mv . /u2", 1); SAYS("current folder");
    RUN(nxf_mv, "mv / x", 1);
    RUN(nxf_mv, "mv d2/B /usb/z", 0);
    CHECK(has("/usb/z", "A") && !find("/u/d2/B"), "file to another volume");
    file("/u/q", "Q");
    RUN(nxf_mv, "mv q /usb/z", 1); SAYS("not replaced");
    RUN(nxf_mv, "mv -f q /usb/z", 0);
    CHECK(has("/usb/z", "Q") && !find("/u/q") && count_like("nxcp-") == 0, "replace on another volume");
    file("/u/r", "RRRR");
    g_space = 3;
    RUN(nxf_mv, "mv r /usb/r", 1); SAYS("no space");
    CHECK(has("/u/r", "RRRR") && !find("/usb/r"), "full disk: the original stays");

    every_failure(nxf_cp, "cp a t", "/u/a", "/u/t", 0, 0);
    every_failure(nxf_cp, "cp -f a t", "/u/a", "/u/t", 1, 0);
    every_failure(nxf_mv, "mv a t", "/u/a", "/u/t", 0, 1);
    every_failure(nxf_mv, "mv -f a t", "/u/a", "/u/t", 1, 1);
    every_failure(nxf_mv, "mv a /usb/t", "/u/a", "/usb/t", 0, 1);
    every_failure(nxf_mv, "mv -f a /usb/t", "/u/a", "/usb/t", 1, 1);
}

static void test_rm(void) {
    reset();
    file("/u/a", "A"); file("/u/-x", "");
    RUN(nxf_rm, "rm a", 0);
    CHECK(!find("/u/a"), "rm");
    RUN(nxf_rm, "rm -- -x", 0);
    RUN(nxf_rm, "rm a", 1); SAYS("no such");
    RUN(nxf_rm, "rm -f a", 0);
    RUN(nxf_rm, "rm d", 1); SAYS("is a folder (rmdir");
    RUN(nxf_rm, "rm -f d", 1);
    CHECK(find("/u/d") != NULL, "folder needs -r");
    RUN(nxf_rm, "rm", 2);
    RUN(nxf_rm, "rm -x a", 2);
    static const char *bad[] = { "rm -rf /", "rm -r .", "rm -r ..", "rm -rf d/..", "rm -r /U" };
    for (size_t i = 0; i < 5; i++) { RUN(nxf_rm, bad[i], 1); SAYS("current folder"); }
    CHECK(find("/u/d") && find("/usb"), "nothing was deleted");

    char p[256];
    for (int i = 0; i < 100; i++) { snprintf(p, sizeof(p), "/u/d/f%d", i); file(p, "x"); }
    strcpy(p, "/u/d");
    while (strlen(p) + 3 < 255) { strcat(p, "/s"); folder(p); }     /* as deep as paths go */
    file("/u/dx", "sibling");
    RUN(nxf_rm, "rm -r d", 0);
    CHECK(!find("/u/d") && count_like("/u/d/") == 0 && find("/u") && find("/u/dx"), "tree is gone, the sibling is not");

    folder("/u/d"); file("/u/d/1", ""); file("/u/d/2", ""); find("/u/d/2")->open = 1;
    RUN(nxf_rm, "rm -r d", 1); SAYS("/u/d/2: it is open"); SAYS("stopped");
    CHECK(find("/u/d/2") && !find("/u/d/1"), "stops at an open file");
    find("/u/d/2")->open = 0;
    file("/u/d/EVIL/../../x", "");                  /* damaged disk: a name with "/" */
    RUN(nxf_rm, "rm -r d", 1); SAYS("damaged");
}

static void test_mkdir(void) {
    reset();
    RUN(nxf_mkdir, "mkdir n", 0);
    RUN(nxf_mkdir, "mkdir n", 1); SAYS("already exists");
    RUN(nxf_mkdir, "mkdir -p n x/y/z", 0);
    CHECK(find("/u/x/y/z") != NULL, "mkdir -p");
    RUN(nxf_mkdir, "mkdir q/r", 1);
    RUN(nxf_mkdir, "mkdir -p /", 0);
    file("/u/f", "");
    RUN(nxf_mkdir, "mkdir -p f/g", 1); SAYS("not a folder");
    RUN(nxf_mkdir, "mkdir", 2);
    RUN(nxf_rmdir, "rmdir x", 1); SAYS("not empty");
    RUN(nxf_rmdir, "rmdir f", 1);
    RUN(nxf_rmdir, "rmdir .", 1); SAYS("current folder");
    RUN(nxf_rmdir, "rmdir x/y/z n", 0);
    CHECK(!find("/u/x/y/z") && !find("/u/n"), "rmdir");
    RUN(nxf_rmdir, "rmdir", 2);
}

int main(void) {
    reset();
    test_paths();
    test_ls_cat();
    test_cp();
    test_mv();
    test_rm();
    test_mkdir();
    reset();
    printf("nxfiles_test: %d checks, %d failed\n", g_checks, g_failed);
    printf("RESULT: %s\n", g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
