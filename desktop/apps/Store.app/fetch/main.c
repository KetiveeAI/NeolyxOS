/*
 * store-fetch - downloads one file for the Store (/bin/store-fetch)
 *
 *   store-fetch keys
 *   store-fetch catalogue
 *   store-fetch icons   <sha256> <size>
 *   store-fetch package <sha256> <size> <file name>
 *
 * The Store starts one per transfer, because a request blocks until it ends;
 * ending the program cancels the download, and the next run goes on from
 * there. The server's address comes from the image
 * (/System/Library/Store/source), never from the caller. Files go to
 * NXF_DOWNLOADS; the rules are in nxfetch.h.
 *
 * It writes one line per event to its standard output, for the Store:
 *   progress <bytes> <total>    total 0: not known
 *   retry <seconds>             the connection failed; it waits, then goes on
 *   done <path>
 *   failed <word>               nxf_word()
 * and exits with 0 or 1. When nobody reads any more, it stops.
 *
 * The serial log gets the kind and the result, never the app's name.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <nx/sys.h>

#include "nxcatalogue.h"
#include "nxfetch.h"
#include "nxhttp/neolyx.h"

#define SOURCE_PATH    "/System/Library/Store/source"
#define NXF_DOWNLOADS  "/Users/Shared/Downloads"
#define SMALL_MS       60000u           /* key list */
#define MEDIUM_MS      300000u          /* catalogue, icons */

static nxh_client g_client;
static nxf_work_t g_work;
static uint8_t g_roots_file[NXH_ROOTS_FILE_MAX];
static nxt_x509_cert g_roots[NXH_ROOTS_MAX];

/* ============ Files ============ */

static int64_t fs_size(void *ctx, const char *path) {
    nxsys_stat_t st;
    (void)ctx;
    long rc = nxsys_stat(path, &st);
    if (rc < 0) return nxsys_file_errno(rc, NXSYS_STAT) == ENOENT ? -1 : -2;
    return (st.st_mode & NXSYS_S_IFMT) == NXSYS_S_IFREG ? (int64_t)st.st_size : -2;
}

static int fs_open(void *ctx, const char *path, int mode) {
    (void)ctx;
    uint32_t flags = mode == NXF_READ ? NXSYS_O_RDONLY
                   : mode == NXF_APPEND ? NXSYS_O_WRONLY | NXSYS_O_APPEND
                   : NXSYS_O_WRONLY | NXSYS_O_CREATE | NXSYS_O_TRUNC;
    return (int)nxsys_open(path, flags, 0644);
}

static int fs_write(void *ctx, int h, const uint8_t *d, size_t n) {
    (void)ctx;
    while (n) {
        long r = nxsys_write(h, d, n);
        if (r <= 0) return r < 0 && nxsys_file_errno(r, NXSYS_WRITE) != ENOSPC ? NXF_WRITE_FAILED : NXF_WRITE_FULL;
        if ((size_t)r > n) return NXF_WRITE_FAILED;
        d += r;
        n -= (size_t)r;
    }
    return 0;
}

static long fs_read(void *ctx, int h, uint8_t *buf, size_t n) { (void)ctx; return nxsys_read(h, buf, n); }
static int fs_flush(void *ctx, int h) { (void)ctx; return (int)nxsys_fsync(h); }
static int fs_close(void *ctx, int h) { (void)ctx; return (int)nxsys_close(h); }

static int fs_remove(void *ctx, const char *path) {
    (void)ctx;
    long rc = nxsys_unlink(path);
    return rc >= 0 || nxsys_file_errno(rc, NXSYS_UNLINK) == ENOENT ? 0 : -1;
}

static int fs_rename(void *ctx, const char *from, const char *to) { (void)ctx; return (int)nxsys_rename(from, to); }

static int fs_free(void *ctx, const char *folder, uint64_t *out) {
    nxsys_statfs_t s;
    (void)ctx;
    memset(&s, 0, sizeof(s));
    s.size = sizeof(s);
    if (nxsys_statfs(folder, &s) < 0 || s.free_blocks == NXSYS_STATFS_FREE_UNKNOWN) return -1;
    *out = s.free_blocks * s.block_size;
    return 0;
}

/* One listing serves a whole pass; it is read again from index 0 */
static int fs_find(void *ctx, const char *folder, uint32_t index, char *name, size_t cap) {
    static nxsys_dirent_t list[512];
    uint32_t n = 0;
    (void)ctx;
    if (nxsys_readdir(folder, list, 512, &n) < 0) return -1;
    if (index >= n || index >= 512) return 0;
    size_t l = strnlen(list[index].name, NXSYS_NAME_MAX + 1);
    if (l >= cap) l = 0;                                  /* too long to be ours: an empty name */
    memcpy(name, list[index].name, l);
    name[l] = '\0';
    return 1;
}

static void env_sleep(void *ctx, uint32_t ms) { (void)ctx; nxsys_sleep(ms); }
static uint64_t env_now(void *ctx) { (void)ctx; return nxsys_rtc_unix(); }

/* ============ Telling the Store ============ */

/* One write per line, so a line is never torn. Non-zero: nobody listens */
static int tell(const char *line) {
    size_t n = strlen(line);
    return nxsys_write(1, line, n) != (long)n;
}

static int env_progress(void *ctx, uint64_t done, uint64_t total) {
    char line[64];
    (void)ctx;
    snprintf(line, sizeof(line), "progress %llu %llu\n", (unsigned long long)done, (unsigned long long)total);
    return tell(line);
}

static int env_retrying(void *ctx, uint32_t seconds) {
    char line[32];
    (void)ctx;
    snprintf(line, sizeof(line), "retry %u\n", (unsigned)seconds);
    return tell(line);
}

static int end(const char *kind, nxf_result_t r) {
    char line[NXF_PATH_MAX + 128];
    snprintf(line, sizeof(line), "[store-fetch] %s: %s (status %d, http: %s, tls: %s)\n", kind, nxf_strerror(r),
             g_work.status, nxh_err_str(g_work.http_rc), nxt_tls_err_str(g_work.resp.tls_rc));
    nxsys_debug_print(line);
    if (r == NXF_OK) snprintf(line, sizeof(line), "done %s\n", g_work.path);
    else snprintf(line, sizeof(line), "failed %s\n", nxf_word(r));
    (void)tell(line);
    return r == NXF_OK ? 0 : 1;
}

/* ============ Arguments ============ */

static int parse_hash(const char *s, uint8_t out[NXF_HASH_LEN]) {
    if (strlen(s) != 2 * NXF_HASH_LEN) return -1;
    for (int i = 0; i < 2 * NXF_HASH_LEN; i++) {
        char c = s[i];
        int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (v < 0) return -1;
        out[i / 2] = (uint8_t)(i & 1 ? out[i / 2] << 4 | v : v);
    }
    return 0;
}

static int parse_size(const char *s, uint64_t *out) {
    uint64_t v = 0;
    size_t n = strlen(s);
    if (n == 0 || n > 10) return -1;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return -1;
        v = v * 10 + (uint64_t)(s[i] - '0');
    }
    *out = v;
    return 0;
}

/* The first line of SOURCE_PATH, without a '/' at the end. 0 or -1 */
static int read_source(char *out, size_t cap) {
    int fd = (int)nxsys_open(SOURCE_PATH, NXSYS_O_RDONLY, 0);
    if (fd < 0) return -1;
    long n = nxsys_read(fd, out, cap - 1);
    nxsys_close(fd);
    if (n <= 0 || (size_t)n >= cap - 1) return -1;
    out[n] = '\0';
    out[strcspn(out, "\r\n")] = '\0';
    size_t l = strlen(out);
    while (l && out[l - 1] == '/') out[--l] = '\0';
    return strncmp(out, "https://", 8) == 0 && l > 8 ? 0 : -1;
}

int main(int argc, char **argv) {
    static const nxf_env_t env = { NULL, fs_size, fs_open, fs_write, fs_read, fs_flush, fs_close, fs_remove, fs_rename,
                                   fs_free, fs_find, env_sleep, env_now, env_progress, env_retrying };
    const char *kind = argc > 1 ? argv[1] : "";
    char source[256], url[NXF_URL_MAX], name[NXF_PATH_MAX];
    nxf_job_t job;
    memset(&job, 0, sizeof(job));
    job.folder = NXF_DOWNLOADS;
    job.url = url;
    job.name = name;

    int ok = 0;
    if (read_source(source, sizeof(source)) != 0) {
        nxsys_debug_print("[store-fetch] no usable address in " SOURCE_PATH "\n");
        return end("start", NXF_ERR_ARG);
    }
    if (argc == 2 && strcmp(kind, "keys") == 0) {
        job.max_size = NXKEYS_FILE_MAX;
        job.total_ms = SMALL_MS;
        snprintf(name, sizeof(name), ".store-keys.nxk");
        ok = snprintf(url, sizeof(url), "%s/v1/keys.nxk", source) < (int)sizeof(url);
    } else if (argc == 2 && strcmp(kind, "catalogue") == 0) {
        job.max_size = NXCAT_FILE_MAX;
        job.total_ms = MEDIUM_MS;
        snprintf(name, sizeof(name), ".store-catalogue.nxc");
        ok = snprintf(url, sizeof(url), "%s/v1/catalogue.nxc", source) < (int)sizeof(url);
    } else if ((argc == 4 && strcmp(kind, "icons") == 0) || (argc == 5 && strcmp(kind, "package") == 0)) {
        int package = argc == 5;
        job.hashed = 1;
        ok = parse_hash(argv[2], job.sha256) == 0 && parse_size(argv[3], &job.size) == 0;
        job.total_ms = package ? NXH_TOTAL_TIMEOUT_LIMIT : MEDIUM_MS;
        job.extra_space = package ? job.size : 0;         /* the installed copy */
        if (ok) {
            ok = snprintf(url, sizeof(url), package ? "%s/v1/p/%s.nxpkg" : "%s/v1/icons-%s.bin", source, argv[2]) < (int)sizeof(url) &&
                 snprintf(name, sizeof(name), package ? "%s" : ".store-icons-%.16s.bin", package ? argv[4] : argv[2]) < (int)sizeof(name);
        }
    } else {
        nxsys_debug_print("usage: store-fetch keys | catalogue | icons SHA256 SIZE | package SHA256 SIZE NAME\n");
        return end("start", NXF_ERR_ARG);
    }
    if (!ok) return end(kind, NXF_ERR_ARG);

    nxh_platform plat;
    nxh_neolyx sys;
    nxt_trust_store roots;
    memset(&sys, 0, sizeof(sys));
    nxh_platform_neolyx(&plat, &sys);
    if (nxh_client_init(&g_client, &plat) != NXH_OK) return end(kind, NXF_ERR_ARG);
    if (nxh_neolyx_load_roots(&sys, g_roots_file, sizeof(g_roots_file), g_roots, NXH_ROOTS_MAX, &roots, NULL) != NXH_OK)
        return end(kind, NXF_ERR_CERTIFICATE);
    job.roots = &roots;

    (void)nxsys_mkdir("/Users/Shared", 0755);             /* both normally exist */
    (void)nxsys_mkdir(NXF_DOWNLOADS, 0755);
    int gone = nxf_clean(NXF_DOWNLOADS, &env, &g_work);
    if (gone > 0) nxsys_debug_print("[store-fetch] deleted downloads older than 7 days\n");
    return end(kind, nxf_run(&job, &env, &g_client, &g_work));
}
