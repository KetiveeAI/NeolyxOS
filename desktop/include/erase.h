/*
 * NeolyxOS - Erase and Start Over (docs/kernel/proposals/installer.md, part A)
 *
 * Deletes every account, setting, personal file and installed app, so that
 * first-run Setup opens at the next start. Offered in NeolyxOS Rescue without
 * the password, so the order is what keeps files private: whenever the power
 * fails, either the account files still lock the computer, or nothing
 * personal is left.
 *
 * Pure logic: files are reached through erase_fs_t, and one erase_step() is
 * a short piece of work, so the screen stays alive in between.
 * tests/host/erase_test.c cuts the power after every single change.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#ifndef NEOLYX_ERASE_H
#define NEOLYX_ERASE_H

#include <stdint.h>

#define ERASE_WORD        "ERASE"           /* to be typed first */
#define ERASE_PATH_MAX    1024
#define ERASE_NAME_MAX    256
#define ERASE_BATCH       32                /* entries looked at in one step */
#define ERASE_CHUNK       (1024u * 1024u)   /* zeros written in one step */
#define ERASE_FILL_CHUNKS 1024u             /* per filler file: 1 GiB (FAT ends at 4) */

/* The files that lock the computer; also the Setup marker's place */
#define ERASE_MARKER      "/System/Config/setup_complete.nlc"
#define ERASE_FILL        "/tmp/erase-fill."    /* + number */

typedef struct {
    char     name[ERASE_NAME_MAX];
    int      dir;
    uint64_t size;
} erase_entry_t;

/* Results of the calls below, other than a count */
#define ERASE_OK      0
#define ERASE_FAIL   (-1)
#define ERASE_NONE   (-2)       /* no such file or folder */
#define ERASE_FULL   (-3)       /* write: no space left */

typedef struct {
    void *ctx;
    /* The first entries of a folder, at most @max: their number, NONE, FAIL */
    int (*list)(void *ctx, const char *dir, erase_entry_t *e, int max);
    /* A file, or an empty folder. NONE counts as removed. */
    int (*remove)(void *ctx, const char *path);
    /* OK also when it is there already */
    int (*mkdir)(void *ctx, const char *path);
    /* Zeros at @offset; the file is made when @create. All of it or an error. */
    int (*zero)(void *ctx, const char *path, uint64_t offset, uint32_t size, int create);
    /* Everything so far is on the disk, the drive's cache included */
    int (*flush)(void *ctx);
    /* Space that is in use but belongs to no file, from a power cut or a disk
     * error, becomes free. A part of the disk per call: *at is 0 at first and
     * 0 again when all of it is done. */
    int (*reclaim)(void *ctx, uint64_t *at);
    /* Free bytes, or 0 when unknown (only for the progress) */
    uint64_t (*free_bytes)(void *ctx);
} erase_fs_t;

typedef enum { ERASE_WORKING = 0, ERASE_DONE, ERASE_FAILED } erase_state_t;

typedef struct {
    erase_state_t state;
    int      phase;             /* index into the plan */
    int      opened;            /* the phase has begun */
    char     path[ERASE_PATH_MAX];  /* folder being emptied */
    uint64_t file_at;           /* zeros written over the file at hand */
    uint64_t lost_at;           /* how far the search for lost space is */
    uint64_t removed;           /* files and folders so far */
    uint64_t fill_total, filled;
    uint32_t fill_file, fill_chunk;
    int      fill_incomplete;   /* something could not be overwritten */
} erase_t;

void erase_init(erase_t *e);
/* One piece of work. @scratch: ERASE_BATCH entries. */
erase_state_t erase_step(erase_t *e, const erase_fs_t *fs, erase_entry_t *scratch);
/* What it is doing, for the screen; and 0..1, or below 0 when unknown */
const char *erase_what(const erase_t *e);
float       erase_progress(const erase_t *e);
/* After a power cut while the free space was overwritten: removes the filler
 * files. For a normal start; returns how many there were. */
int erase_tidy(const erase_fs_t *fs);

#endif /* NEOLYX_ERASE_H */
