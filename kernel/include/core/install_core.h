/*
 * NeolyxOS Installer - putting the running system on another disk
 *
 * Everything the installer does to a disk, without its screens
 * (kernel/src/core/installer.c). The disk layout and which file goes where is
 * the disk contract in docs/kernel/proposals/installer.md.
 *
 * Functions that can fail return NULL when all is well, otherwise the reason
 * as a sentence for the user; details are in the log.
 * tests/host/install_core_test.c runs this on disks in memory.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#ifndef NEOLYX_INSTALL_CORE_H
#define NEOLYX_INSTALL_CORE_H

#include <stdint.h>

/* A disk sold as "16 GB" */
#define INSTALL_MIN_BYTES   16000000000ull
#define INSTALL_PATH_MAX    160

typedef struct {
    int      port;              /* AHCI port */
    uint64_t sectors;           /* of 512 bytes */
    char     model[41];
    char     serial[21];
} install_disk_t;

typedef struct {
    uint64_t size;
    uint8_t  dir;
    uint8_t  efi;               /* goes to the EFI partition */
    char     path[INSTALL_PATH_MAX];
} install_item_t;

/* What will be copied: made by install_plan_make(), before anything is erased */
typedef struct {
    install_item_t *items;
    uint32_t count;
    uint64_t efi_bytes, system_bytes;   /* space they need, in whole clusters */
} install_plan_t;

/* @what: what is being done now; @percent: 0 to 100, never falls */
typedef void (*install_progress_fn)(void *ctx, const char *what, int percent);

/* Disks that are there. Returns how many were filled in. */
int install_find_disks(install_disk_t *disks, int max);

/* Why NeolyxOS cannot be installed on this disk */
const char *install_refusal(const install_disk_t *disk);

/* List the system files and check that the needed ones are there. Changes
 * nothing. Free the plan with install_plan_free(), also after a failure. */
const char *install_plan_make(install_plan_t *plan);
void install_plan_free(install_plan_t *plan);

/**
 * install_run - Erase @disk and install NeolyxOS on it.
 *
 * All checks are made again first, also that the port still has the same disk.
 * The loader gets its name last, after everything else was read back and
 * compared: before that the disk does not start. NULL only when the whole
 * installation was checked.
 * @erased: set to 1 as soon as anything may have been written, so that the
 *          user can be told whether the disk is as it was.
 */
const char *install_run(const install_disk_t *disk, const install_plan_t *plan,
                        install_progress_fn progress, void *ctx, int *erased);

#endif /* NEOLYX_INSTALL_CORE_H */
