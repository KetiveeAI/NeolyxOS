/*
 * NeolyxOS SDK - application package checks (see nxapp.h)
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxapp.h"

/* ELF constants used here (System V ABI, x86-64 supplement) */
#define ELF_EHDR_SIZE   64u
#define ELF_PHDR_SIZE   56u
#define ELFCLASS64      2u
#define ELFDATA2LSB     1u
#define ET_EXEC         2u
#define EM_X86_64       62u
#define PT_LOAD         1u
#define PT_DYNAMIC      2u
#define PT_INTERP       3u
#define ELF_MAX_PHDRS   64u      /* far above any program we build */

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

/* Copy up to two strings into @error (NXAPP_ERROR_MAX bytes) */
static void set_error(char *error, const char *a, const char *b) {
    if (!error) return;
    size_t n = 0;
    for (size_t i = 0; a && a[i] != '\0' && n < NXAPP_ERROR_MAX - 1; i++) error[n++] = a[i];
    for (size_t i = 0; b && b[i] != '\0' && n < NXAPP_ERROR_MAX - 1; i++) error[n++] = b[i];
    error[n] = '\0';
}

static int bytes_eq(const uint8_t *a, const uint8_t *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
}

nxapp_status_t nxapp_program_check(const uint8_t *data, size_t len) {
    if (!data) return NXAPP_ERR_ARG;
    if (len < ELF_EHDR_SIZE) return NXAPP_ERR_PROGRAM;
    if (data[0] != 0x7F || data[1] != 'E' || data[2] != 'L' || data[3] != 'F') return NXAPP_ERR_PROGRAM;
    if (data[4] != ELFCLASS64 || data[5] != ELFDATA2LSB) return NXAPP_ERR_PROGRAM;
    if (rd16(data + 16) != ET_EXEC) return NXAPP_ERR_PROGRAM;
    if (rd16(data + 18) != EM_X86_64) return NXAPP_ERR_PROGRAM;

    uint64_t phoff = rd64(data + 32);
    uint16_t phentsize = rd16(data + 54);
    uint16_t phnum = rd16(data + 56);
    if (phentsize != ELF_PHDR_SIZE || phnum == 0 || phnum > ELF_MAX_PHDRS) return NXAPP_ERR_PROGRAM;
    if (phoff > len || (uint64_t)phnum * ELF_PHDR_SIZE > len - phoff) return NXAPP_ERR_PROGRAM;

    int loads = 0;
    for (uint16_t i = 0; i < phnum; i++) {
        const uint8_t *ph = data + phoff + (uint64_t)i * ELF_PHDR_SIZE;
        uint32_t type = rd32(ph);
        if (type == PT_INTERP || type == PT_DYNAMIC) return NXAPP_ERR_PROGRAM;
        if (type != PT_LOAD) continue;
        uint64_t off = rd64(ph + 8);
        uint64_t filesz = rd64(ph + 32);
        uint64_t memsz = rd64(ph + 40);
        if (filesz > memsz || off > len || filesz > len - off) return NXAPP_ERR_PROGRAM;
        if (memsz != 0) loads++;
    }
    return loads > 0 ? NXAPP_OK : NXAPP_ERR_PROGRAM;
}

nxapp_status_t nxapp_check_package(const uint8_t *buf, size_t len, nxpkg_t *pkg,
                                   nxmanifest_t *m, char *error) {
    if (error) error[0] = '\0';
    if (!buf || !pkg || !m || len == 0) {
        set_error(error, "no package given", 0);
        return NXAPP_ERR_ARG;
    }

    nxpkg_status_t st = nxpkg_open(buf, len, pkg);
    if (st == NXPKG_OK) st = nxpkg_verify(pkg);
    if (st != NXPKG_OK) {
        set_error(error, "package: ", nxpkg_strerror(st));
        return NXAPP_ERR_PACKAGE;
    }
    {
        /* The whole file and nothing else: no bytes hidden after the end */
        size_t want = (size_t)pkg->total_size + ((pkg->flags & NXPKG_FLAG_SIGNED) ? NXPKG_SIGNATURE_SIZE : 0);
        if (len != want) {
            set_error(error, "package: the file has bytes after the end of the package", 0);
            return NXAPP_ERR_PACKAGE;
        }
    }

    char merr[NXMANIFEST_ERROR_MAX];
    if (nxmanifest_parse((const char *)pkg->manifest, pkg->manifest_size, m, merr) != NXMANIFEST_OK) {
        set_error(error, "manifest: ", merr);
        return NXAPP_ERR_MANIFEST;
    }

    nxpkg_entry_t entry;
    if (nxpkg_find(pkg, NXPKG_MANIFEST_NAME, &entry) != NXPKG_OK ||
        entry.size != pkg->manifest_size ||
        !bytes_eq(entry.data, pkg->manifest, entry.size)) {
        set_error(error, "the manifest.npa file does not match the package manifest", 0);
        return NXAPP_ERR_MANIFEST;
    }

    if (nxpkg_find(pkg, m->binary, &entry) != NXPKG_OK || entry.mode != NXPKG_MODE_EXEC) {
        set_error(error, "the program is missing or not marked executable: ", m->binary);
        return NXAPP_ERR_PROGRAM;
    }
    if (nxapp_program_check(entry.data, entry.size) != NXAPP_OK) {
        set_error(error, "the program is not a NeolyxOS program (static x86-64 ELF): ", m->binary);
        return NXAPP_ERR_PROGRAM;
    }

    if (m->icon[0] != '\0') {
        if (nxpkg_find(pkg, m->icon, &entry) != NXPKG_OK) {
            set_error(error, "the icon is missing: ", m->icon);
            return NXAPP_ERR_ICON;
        }
        if (entry.mode != NXPKG_MODE_FILE) {
            set_error(error, "the icon is marked executable: ", m->icon);
            return NXAPP_ERR_ICON;
        }
    }
    return NXAPP_OK;
}

const char *nxapp_strerror(nxapp_status_t status) {
    switch (status) {
    case NXAPP_OK:           return "ok";
    case NXAPP_ERR_ARG:      return "invalid argument";
    case NXAPP_ERR_PACKAGE:  return "the package is damaged or malformed";
    case NXAPP_ERR_MANIFEST: return "the manifest is not valid";
    case NXAPP_ERR_PROGRAM:  return "the program is missing or cannot run on NeolyxOS";
    case NXAPP_ERR_ICON:     return "the icon is missing or invalid";
    }
    return "unknown error";
}
