/*
 * Host test: Erase and Start Over (desktop/shell/erase.c) on a simulated
 * file system. After every single change the test asks what somebody would
 * find if the power failed there: a computer that is still locked, or one
 * without anything personal on it, never both open and full.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "erase.h"

static int checks, failed;
#define CHECK(c) do { checks++; if (!(c)) { if (failed++ < 20) printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

#define MAX_NODES 6000
#define DISK (40ull << 20)
typedef struct { char path[ERASE_PATH_MAX]; int used, dir; uint64_t size, zeros; char tag; } node_t;   /* tag: P, A, M, S, 0 */
static node_t n_[MAX_NODES];
static int    changes, stop_after = -1, fail_at = -1, fill_error, flushes;
static uint64_t dirty_free;     /* freed bytes of personal files, not overwritten yet */
static uint64_t written;
static uint64_t lost, reclaimed;  /* in use without a file, in 3 parts of the disk; 1: a part cannot be read */
static int reclaim_error;

static node_t *find(const char *p) {
    for (int i = 0; i < MAX_NODES; i++) if (n_[i].used && !strcasecmp(n_[i].path, p)) return &n_[i];
    return 0;
}
static node_t *add(const char *p, int dir, uint64_t size, char tag) {
    for (int i = 0; i < MAX_NODES; i++) if (!n_[i].used) {
        n_[i] = (node_t){ .used = 1, .dir = dir, .size = size, .tag = tag };
        snprintf(n_[i].path, sizeof(n_[i].path), "%s", p);
        return &n_[i];
    }
    printf("no nodes\n"); exit(1);
}
static int parent_is(const char *p, const char *dir) {
    const char *s = strrchr(p, '/');
    size_t l = strlen(dir);
    return s && (size_t)(s - p) == l && !strncasecmp(p, dir, l);
}
static int personal(void) {
    int c = 0;
    for (int i = 0; i < MAX_NODES; i++) c += n_[i].used && (n_[i].tag == 'P' || n_[i].tag == 'p');
    return c;
}
static int intact_accounts(void) {
    int c = 0;
    for (int i = 0; i < MAX_NODES; i++) c += n_[i].used && n_[i].tag == 'A';
    return c;
}

/* What a power cut here would leave. lock-screen.md, "At boot". */
static void look(void) {
    int store = find("/System/Security/accounts.nlc") || find("/System/Security/accounts-backup.nlc");
    int locked = store || find(ERASE_MARKER);       /* sign-in, or Blocked */
    if (!locked) CHECK(personal() == 0);
    if (personal()) CHECK(intact_accounts() == 2 && find(ERASE_MARKER));
    if (!locked && fail_at < 0) CHECK(dirty_free == 0);
    CHECK(find("/EFI/BOOT/kernel.bin") && find("/System/Fonts/NXSans-Text.ttf") && find("/apps/Notes"));
}
static int change(void) {
    if (fail_at >= 0 && changes == fail_at) return -1;
    changes++;
    return 0;
}

static int f_list(void *c, const char *dir, erase_entry_t *e, int max) {
    (void)c;
    node_t *d = find(dir);
    if (!d) return ERASE_NONE;
    if (!d->dir) return ERASE_FAIL;
    int k = 0;
    if (strcmp(dir, "/Users")) {                    /* a FAT folder lists these two */
        strcpy(e[k].name, "."); e[k++].dir = 1;
        strcpy(e[k].name, ".."); e[k++].dir = 1;
    }
    for (int i = 0; i < MAX_NODES && k < max; i++) if (n_[i].used && parent_is(n_[i].path, dir)) {
        snprintf(e[k].name, ERASE_NAME_MAX, "%s", strrchr(n_[i].path, '/') + 1);
        e[k].dir = n_[i].dir;
        e[k++].size = n_[i].size;
    }
    return k;
}
static int f_remove(void *c, const char *p) {
    (void)c;
    node_t *n = find(p);
    if (!n) return ERASE_NONE;
    if (n->dir) for (int i = 0; i < MAX_NODES; i++) if (n_[i].used && parent_is(n_[i].path, p)) return ERASE_FAIL;
    if (change()) return ERASE_FAIL;
    /* Freed with its content only when that could not be overwritten */
    if ((n->tag == 'P' && !n->dir && n->size) || n->tag == 'A') { CHECK(fail_at >= 0); dirty_free += n->size; }
    n->used = 0;
    look();
    return ERASE_OK;
}
static int f_mkdir(void *c, const char *p) {
    (void)c;
    if (find(p)) return ERASE_OK;
    if (change()) return ERASE_FAIL;
    add(p, 1, 0, 0);
    look();
    return ERASE_OK;
}
static int f_zero(void *c, const char *p, uint64_t off, uint32_t size, int create) {
    (void)c;
    node_t *n = find(p);
    if (create) {
        if (fill_error) return ERASE_FAIL;
        uint64_t used = 0;
        for (int i = 0; i < MAX_NODES; i++) if (n_[i].used) used += n_[i].size;
        if (used + size > DISK) { dirty_free = 0; return ERASE_FULL; }
        if (!n) n = add(p, 0, 0, 0);
        CHECK(n->size == off);
        if (change()) return ERASE_FAIL;
        n->size += size;
        written += size;
    } else {
        CHECK(n && off + size <= n->size);
        if (!n || change()) return ERASE_FAIL;
        n->zeros += size;
        if (n->zeros >= n->size && n->tag == 'P') n->tag = 'p';
        if (n->zeros >= n->size && n->tag == 'A') n->tag = 'Z';
    }
    look();
    return ERASE_OK;
}
static int f_flush(void *c) { (void)c; flushes++; return change() ? ERASE_FAIL : ERASE_OK; }
static int f_reclaim(void *c, uint64_t *at) {
    (void)c;
    if (reclaim_error) return ERASE_FAIL;
    if (*at == reclaimed) {
        if (change()) return ERASE_FAIL;
        CHECK(!find("/tmp/erase-fill.0"));      /* before the free space is overwritten */
        dirty_free += lost / 3;
        lost -= lost / 3 * (reclaimed < 2) + lost * (reclaimed == 2);
        reclaimed = (reclaimed + 1) % 3;
    }
    *at = (*at + 1) % 3;
    return ERASE_OK;
}
static uint64_t f_free(void *c) { (void)c; return DISK; }
static const erase_fs_t FS = { 0, f_list, f_remove, f_mkdir, f_zero, f_flush, f_reclaim, f_free };

static void disk(int wide) {
    memset(n_, 0, sizeof(n_));
    changes = flushes = 0; fail_at = stop_after = -1; fill_error = reclaim_error = 0; dirty_free = written = reclaimed = 0; lost = 9000;
    static const char *dirs[] = { "/EFI", "/EFI/BOOT", "/System", "/System/Fonts", "/System/Config", "/System/Security",
        "/apps", "/Users", "/Users/Shared", "/Users/ana", "/Users/ana/Notes", "/Users/ana/Notes/deep", "/Users/ana/empty",
        "/tmp", "/Applications", "/Applications/Cut.app", "/Applications/Cut.app/bin", "/Library", "/Library/Logs" };
    for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) add(dirs[i], 1, 0, strstr(dirs[i], "ana") ? 'P' : 0);
    add("/EFI/BOOT/kernel.bin", 0, 900000, 0);
    add("/System/Fonts/NXSans-Text.ttf", 0, 300000, 0);
    add("/apps/Notes", 0, 100000, 0);
    add("/Users/Shared/photo.jpg", 0, 5000, 'P');
    add("/Users/ana/Notes/secret.txt", 0, 23, 'P');
    add("/Users/ana/Notes/deep/setup_complete.nlc", 0, 10, 'P');    /* only the real marker stays */
    add("/Applications/Cut.app/bin/cut", 0, 4000, 'P');
    add("/Library/Logs/install.log", 0, 700, 'P');
    add("/System/Config/system.nlc", 0, 200, 'P');
    add("/tmp/x", 0, 1, 'P');
    add("/Users/ana/film.mov", 0, 3500000, 'P');                    /* longer than a chunk */
    add("/Users/ana/zero", 0, 0, 'P');
    add("/System/Config/SETUP_COMPLETE.NLC", 0, 60, 'M');           /* as an old disk may spell it */
    add("/System/Security/accounts.nlc", 0, 400, 'A');
    add("/System/Security/accounts-backup.nlc", 0, 400, 'A');
    for (int i = 0; i < wide; i++) {
        char p[64];
        snprintf(p, sizeof(p), "/Users/ana/Notes/file%04d.txt", i);
        add(p, 0, 100, 'P');
    }
}

static erase_entry_t scratch[ERASE_BATCH];
static erase_state_t go(erase_t *e) {
    erase_init(e);
    long steps = 0;
    while (erase_step(e, &FS, scratch) == ERASE_WORKING && ++steps < 100000) CHECK(erase_what(e)[0]);
    CHECK(steps < 100000);
    return e->state;
}
static void is_new(void) {
    CHECK(personal() == 0 && dirty_free == 0 && lost == 0 && intact_accounts() == 0);
    CHECK(!find(ERASE_MARKER) && !find("/System/Security/accounts.nlc") && !find("/tmp/erase-fill.0"));
    CHECK(find("/Users/Shared") && find("/Library/Logs") && find("/tmp") && find("/Applications"));
    CHECK(find("/System/Security") && find("/System/Config"));
}

int main(void) {
    static erase_t e;

    disk(0);
    CHECK(go(&e) == ERASE_DONE && !e.fill_incomplete);
    is_new();
    CHECK(written >= DISK - (3u << 20) && flushes >= 4);
    CHECK(erase_step(&e, &FS, scratch) == ERASE_DONE);
    int total = changes;

    disk(2500);                             /* many more files than one batch */
    CHECK(go(&e) == ERASE_DONE && e.removed > 2500);
    is_new();

    /* Every change fails once: it stops there, still safe, and a second try,
     * also after a restart, ends with a new computer */
    for (int k = 0; k < total; k++) {
        disk(0);
        fail_at = k;
        erase_state_t s = go(&e);
        CHECK(s == ERASE_FAILED || e.fill_incomplete);
        look();
        fail_at = -1;
        CHECK(go(&e) == ERASE_DONE);
        CHECK(!find(ERASE_MARKER) && personal() == 0 && intact_accounts() == 0);
    }

    /* The free space cannot be written: erased all the same, and it says so */
    disk(0);
    fill_error = 1;
    erase_init(&e);
    while (e.state == ERASE_WORKING && e.phase < 9) erase_step(&e, &FS, scratch);
    CHECK(personal() == 0 && intact_accounts() == 2);
    dirty_free = 0;                         /* known and shown: not judged here */
    while (erase_step(&e, &FS, scratch) == ERASE_WORKING) { }
    CHECK(e.state == ERASE_DONE && e.fill_incomplete);

    /* Lost space cannot be freed: the same */
    disk(0);
    reclaim_error = 1;
    CHECK(go(&e) == ERASE_DONE && e.fill_incomplete && lost == 9000);
    CHECK(personal() == 0 && intact_accounts() == 0 && !find(ERASE_MARKER));

    /* Folders deeper than a path can name stop it before the accounts */
    disk(0);
    char deep[ERASE_PATH_MAX] = "/Users/ana";
    while (strlen(deep) + 201 < ERASE_PATH_MAX) {
        size_t l = strlen(deep);
        deep[l] = '/';
        memset(deep + l + 1, 'd', 199);
        deep[l + 200] = '\0';
        add(deep, 1, 0, 'P');
    }
    CHECK(go(&e) == ERASE_DONE);
    is_new();

    /* Fillers of an interrupted run */
    disk(0);
    add("/tmp/erase-fill.0", 0, 1, 0);
    add("/tmp/erase-fill.1", 0, 1, 0);
    CHECK(erase_tidy(&FS) == 2 && !find("/tmp/erase-fill.1") && find("/tmp/x") && erase_tidy(&FS) == 0);

    /* Folders that are not on this disk, and bad arguments */
    disk(0);
    find("/tmp/x")->used = 0;
    find("/tmp")->used = 0;
    CHECK(go(&e) == ERASE_DONE);
    erase_init(&e);
    CHECK(erase_step(0, &FS, scratch) == ERASE_FAILED && erase_step(&e, 0, scratch) == ERASE_FAILED);
    CHECK(erase_progress(0) < 0 && !erase_what(0)[0] && erase_tidy(0) == -1);

    printf("[erase_test] %d checks, %d failed: %s\n", checks, failed, failed ? "FAIL" : "PASS");
    return failed ? 1 : 0;
}
