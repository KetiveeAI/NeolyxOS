/*
 * NeolyxOS SDK - application package checks shared by every reader
 *
 * nxpkg.h checks the container and nxmanifest.h the manifest. This file
 * adds the rules that tie them together into an installable application,
 * so the host tool (sdk/tools/nxpkg) and the installer on NeolyxOS refuse
 * exactly the same packages:
 *
 *   - the package opens, every file passes its CRC-32, and the file is
 *     exactly the package (plus the signature block when signed);
 *   - the manifest section is a valid manifest.npa and equals the
 *     manifest.npa file entry;
 *   - the program named by "binary" is present, marked executable and is
 *     a NeolyxOS program (see nxapp_program_check);
 *   - the icon named by "icon", when given, is present and is not marked
 *     executable.
 *
 * Freestanding like nxpkg.c: no libc, no allocation, no I/O.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_SDK_NXAPP_H
#define NEOLYX_SDK_NXAPP_H

#include <stdint.h>
#include <stddef.h>
#include "nxpkg.h"
#include "nxmanifest.h"

#define NXAPP_ERROR_MAX 192

typedef enum {
    NXAPP_OK = 0,
    NXAPP_ERR_ARG,        /* NULL pointer or empty input */
    NXAPP_ERR_PACKAGE,    /* container damaged or malformed (nxpkg_open/verify) */
    NXAPP_ERR_MANIFEST,   /* manifest invalid or differs from manifest.npa */
    NXAPP_ERR_PROGRAM,    /* program missing, not executable or not a NeolyxOS program */
    NXAPP_ERR_ICON        /* icon missing or marked executable */
} nxapp_status_t;

/**
 * nxapp_program_check - Is this file a program NeolyxOS can run?
 * @data, @len: the whole file
 *
 * Mirrors the kernel loader (kernel/src/core/elf.c, elf_load_user): an
 * ELF64 little-endian x86-64 ET_EXEC file with 56-byte program headers
 * inside the file, at least one PT_LOAD segment whose file range is inside
 * the file, and no PT_INTERP or PT_DYNAMIC segment (no dynamic linking, so
 * programs built for another system's C library are refused).
 * Returns NXAPP_OK or NXAPP_ERR_PROGRAM (NXAPP_ERR_ARG for NULL).
 */
nxapp_status_t nxapp_program_check(const uint8_t *data, size_t len);

/**
 * nxapp_check_package - Fully check a package held in memory.
 * @buf, @len: the whole .nxpkg file
 * @pkg:       filled on success (views into @buf)
 * @m:         filled on success with the manifest's fields
 * @error:     optional, at least NXAPP_ERROR_MAX bytes; on failure one
 *             English sentence naming the problem
 *
 * Everything listed at the top of this file. The signature is checked
 * separately (nxsign_verify), so this stays usable without trusted keys;
 * the installer requires both.
 */
nxapp_status_t nxapp_check_package(const uint8_t *buf, size_t len, nxpkg_t *pkg,
                                   nxmanifest_t *m, char *error);

/** nxapp_strerror - Fixed English text for a status. Never NULL. */
const char *nxapp_strerror(nxapp_status_t status);

#endif /* NEOLYX_SDK_NXAPP_H */
