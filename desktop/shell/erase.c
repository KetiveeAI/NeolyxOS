/*
 * NeolyxOS - Erase and Start Over. See erase.h.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include "../include/erase.h"

typedef enum {
    P_EMPTY,        /* delete what is in a folder, zeros over each file first */
    P_MKDIR,
    P_FLUSH,
    P_RECLAIM,      /* lost space becomes free space */
    P_FILL,         /* zeros over the free space */
    P_UNFILL,
    P_REMOVE
} kind_t;

/*
 * The order matters, and so does each flush: a drive may store writes in any
 * order between two of them. Files go first, while the account files still
 * lock the computer. The marker goes last: without accounts but with the
 * marker the lock screen stays shut, without both Setup runs
 * (docs/desktop/lock-screen.md). The marker is deleted and not zeroed,
 * because an empty marker means a test image and opens the desktop.
 * Lost space may hold parts of files that were deleted when the power failed,
 * also long ago. It has to be free before the free space is overwritten.
 */
static const struct { kind_t kind; const char *path; const char *what; } PLAN[] = {
    { P_EMPTY,      "/Users",            "Deleting personal files..." },
    { P_EMPTY,      "/home",             "Deleting personal files..." },
    { P_EMPTY,      "/tmp",              "Deleting temporary files..." },
    { P_EMPTY,      "/var/tmp",          "Deleting temporary files..." },
    { P_EMPTY,      "/Applications",     "Deleting installed apps..." },
    { P_EMPTY,      "/Library",          "Deleting installed apps..." },
    { P_EMPTY,      "/System/Config",    "Deleting settings..." },      /* but ERASE_MARKER */
    { P_FLUSH,      0,                   "Deleting settings..." },
    { P_RECLAIM,    0,                   "Looking for lost space..." },
    { P_FILL,       0,                   "Overwriting free space..." },
    { P_UNFILL,     0,                   "Overwriting free space..." },
    { P_MKDIR,      "/Users/Shared",     "Finishing..." },
    { P_MKDIR,      "/Library/Logs",     "Finishing..." },
    { P_FLUSH,      0,                   "Finishing..." },
    { P_EMPTY,      "/System/Security",  "Deleting accounts..." },
    { P_FLUSH,      0,                   "Deleting accounts..." },
    { P_REMOVE,     ERASE_MARKER,        "Finishing..." },
    { P_FLUSH,      0,                   "Finishing..." },
};
#define PHASES ((int)(sizeof(PLAN) / sizeof(PLAN[0])))

/* ============ Paths ============ */

static int length(const char *s) {
    int n = 0;
    while (s[n]) n++;
    return n;
}

/* The disk does not tell capitals from small letters */
static int same(const char *a, const char *b) {
    for (;; a++, b++) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return 0;
        if (!x) return 1;
    }
}

/* dir + "/" + name. 0, or -1 when it does not fit. */
static int join(char *out, const char *dir, const char *name) {
    int n = length(dir), m = length(name);
    if (n + 1 + m >= ERASE_PATH_MAX) return -1;
    for (int i = 0; i < n; i++) out[i] = dir[i];
    out[n] = '/';
    for (int i = 0; i <= m; i++) out[n + 1 + i] = name[i];
    return 0;
}

static void fill_name(char out[32], uint32_t number) {
    static const char base[] = ERASE_FILL;
    int n = 0;
    while (base[n]) { out[n] = base[n]; n++; }
    char digits[10];
    int d = 0;
    do { digits[d++] = (char)('0' + number % 10); number /= 10; } while (number);
    while (d) out[n++] = digits[--d];
    out[n] = '\0';
}

/* ============ Work ============ */

void erase_init(erase_t *e) {
    if (!e) return;
    e->state = ERASE_WORKING;
    e->phase = e->opened = 0;
    e->path[0] = '\0';
    e->file_at = e->lost_at = e->removed = e->fill_total = e->filled = 0;
    e->fill_file = e->fill_chunk = 0;
    e->fill_incomplete = 0;
}

static void next_phase(erase_t *e) {
    e->opened = 0;
    if (++e->phase >= PHASES) e->state = ERASE_DONE;
}

/*
 * Zeros over a file in place, in the clusters it has, a chunk at most per
 * step, and not only with the free space later: lost space cannot be found on
 * a damaged disk (P_RECLAIM), and this way a power cut leaves none with it. Only the entry's own copy of the
 * content: 1 when finished, 0 when there is more.
 * A place that cannot be written does not stop the erasing (see fill_step).
 */
static int zero_some(erase_t *e, const erase_fs_t *fs, const char *path, uint64_t size) {
    uint64_t left = size - e->file_at;
    uint32_t n = left > ERASE_CHUNK ? ERASE_CHUNK : (uint32_t)left;
    if (n && fs->zero(fs->ctx, path, e->file_at, n, 0) != ERASE_OK) {
        e->fill_incomplete = 1;
        return 1;
    }
    e->file_at += n;
    return e->file_at >= size;
}

/* Files of the folder e->path, then into its first folder; a folder that is
 * empty is removed and its parent is next. 1 when the root is empty. */
static int empty_step(erase_t *e, const erase_fs_t *fs, erase_entry_t *list, const char *root) {
    char child[ERASE_PATH_MAX];
    int n = fs->list(fs->ctx, e->path, list, ERASE_BATCH);
    if (n == ERASE_NONE && same(e->path, root)) return 1;
    if (n < 0 || n > ERASE_BATCH) return -1;
    int folder = -1, files = 0;
    uint64_t zeroed = 0;
    for (int i = 0; i < n; i++) {
        list[i].name[ERASE_NAME_MAX - 1] = '\0';
        const char *name = list[i].name;
        if (!name[0] || same(name, ".") || same(name, "..")) continue;
        if (join(child, e->path, name) != 0) return -1;
        if (same(child, ERASE_MARKER)) continue;
        if (list[i].dir) {
            if (folder < 0) folder = i;
            continue;
        }
        /* A long file takes several steps. It is the first file listed again
         * next time, so file_at belongs to it. */
        zeroed += list[i].size;
        if (!zero_some(e, fs, child, list[i].size)) return 0;
        e->file_at = 0;
        int rc = fs->remove(fs->ctx, child);
        if (rc != ERASE_OK && rc != ERASE_NONE) return -1;
        e->removed++;
        files++;
        if (zeroed >= ERASE_CHUNK) return 0;
    }
    if (folder >= 0) return join(e->path, e->path, list[folder].name);
    if (files) return 0;                    /* look again: there may be more */
    if (same(e->path, root)) return 1;
    int rc = fs->remove(fs->ctx, e->path);
    if (rc != ERASE_OK && rc != ERASE_NONE) return -1;
    e->removed++;
    int cut = length(e->path);
    while (cut > 0 && e->path[cut] != '/') cut--;
    e->path[cut] = '\0';
    return 0;
}

/* 1 when the disk is full. Trouble here does not stop the erasing: the files
 * are deleted already, and this is the only way back in without a password.
 * The screen says that it is incomplete. */
static int fill_step(erase_t *e, const erase_fs_t *fs) {
    char name[32];
    fill_name(name, e->fill_file);
    int rc = fs->zero(fs->ctx, name, (uint64_t)e->fill_chunk * ERASE_CHUNK, ERASE_CHUNK, 1);
    if (rc == ERASE_FULL) return 1;
    if (rc != ERASE_OK) { e->fill_incomplete = 1; return 1; }
    e->filled += ERASE_CHUNK;
    if (++e->fill_chunk >= ERASE_FILL_CHUNKS) { e->fill_chunk = 0; e->fill_file++; }
    return 0;
}

erase_state_t erase_step(erase_t *e, const erase_fs_t *fs, erase_entry_t *scratch) {
    if (!e) return ERASE_FAILED;
    if (e->state != ERASE_WORKING) return e->state;
    if (!fs || !fs->list || !fs->remove || !fs->mkdir || !fs->zero || !fs->flush || !fs->reclaim || !scratch) {
        return e->state = ERASE_FAILED;
    }
    const char *path = PLAN[e->phase].path;
    int rc = 1;                             /* 1: phase over, 0: goes on, -1: failed */
    switch (PLAN[e->phase].kind) {
        case P_EMPTY:
            if (!e->opened) {
                int i = 0;
                for (; path[i]; i++) e->path[i] = path[i];
                e->path[i] = '\0';
            }
            rc = empty_step(e, fs, scratch, path);
            break;
        case P_MKDIR:
            rc = fs->mkdir(fs->ctx, path) == ERASE_OK ? 1 : -1;
            break;
        case P_FLUSH:
            rc = fs->flush(fs->ctx) == ERASE_OK ? 1 : -1;
            break;
        case P_RECLAIM:
            /* As in fill_step: trouble is shown, and does not stop the erasing */
            if (fs->reclaim(fs->ctx, &e->lost_at) != ERASE_OK) { e->fill_incomplete = 1; break; }
            rc = e->lost_at == 0;
            break;
        case P_FILL:
            if (!e->opened) e->fill_total = fs->free_bytes ? fs->free_bytes(fs->ctx) : 0;
            rc = fill_step(e, fs);
            if (rc == 1 && fs->flush(fs->ctx) != ERASE_OK) e->fill_incomplete = 1;  /* zeros on the disk */
            break;
        case P_UNFILL:
            rc = erase_tidy(fs) >= 0 ? 1 : -1;
            break;
        case P_REMOVE: {
            int r = fs->remove(fs->ctx, path);
            rc = r == ERASE_OK || r == ERASE_NONE ? 1 : -1;
            break;
        }
    }
    e->opened = 1;
    if (rc < 0) e->state = ERASE_FAILED;
    else if (rc > 0) next_phase(e);
    return e->state;
}

int erase_tidy(const erase_fs_t *fs) {
    if (!fs || !fs->remove) return -1;
    for (uint32_t i = 0; ; i++) {
        char name[32];
        fill_name(name, i);
        int rc = fs->remove(fs->ctx, name);
        if (rc == ERASE_NONE) return (int)i;
        if (rc != ERASE_OK) return -1;
    }
}

const char *erase_what(const erase_t *e) {
    if (!e || e->phase < 0 || e->phase >= PHASES) return "";
    return PLAN[e->phase].what;
}

float erase_progress(const erase_t *e) {
    if (!e || e->phase >= PHASES || PLAN[e->phase].kind != P_FILL || !e->fill_total) return -1.0f;
    float f = (float)e->filled / (float)e->fill_total;
    return f > 1.0f ? 1.0f : f;
}
