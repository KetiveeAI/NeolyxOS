/*
 * NeolyxOS SDK - .nxpkg application package format, version 2
 *
 * One file that carries an application bundle (Name.app): its manifest
 * (manifest.npa, JSON) and its files, each with a CRC-32. No compression in
 * this version. The format is specified in System/Library/Specs/nxpkg.md;
 * this header is its reference implementation.
 *
 * Layout (all integers little-endian):
 *
 *   +--------------------+ 0
 *   | header (48 bytes)  |
 *   +--------------------+ manifest_off
 *   | manifest.npa bytes |
 *   +--------------------+ table_off
 *   | file entries       |  file_count * 272 bytes, sorted by path
 *   +--------------------+ data_off
 *   | file data          |  concatenated in table order
 *   +--------------------+ total_size
 *
 * This code is freestanding: it needs <stdint.h> and <stddef.h> only, does
 * not allocate and does no I/O, so the same source reads packages on the
 * build host and on NeolyxOS. Every reader works on a caller-owned buffer
 * and checks every offset and size against its length before use.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_SDK_NXPKG_H
#define NEOLYX_SDK_NXPKG_H

#include <stdint.h>
#include <stddef.h>

#define NXPKG_MAGIC           "NXPK"
#define NXPKG_VERSION         2
#define NXPKG_HEADER_SIZE     48
#define NXPKG_ENTRY_SIZE      272
#define NXPKG_PATH_MAX        256      /* including the terminating NUL */
#define NXPKG_MAX_FILES       4096
#define NXPKG_MAX_MANIFEST    65536    /* bytes */
#define NXPKG_MANIFEST_NAME   "manifest.npa"

/*
 * Header flags. NXPKG_FLAG_SIGNED: a signature block of
 * NXPKG_SIGNATURE_SIZE bytes follows the package at total_size (see
 * nxsign.h, which creates and checks it). No other flag is defined.
 */
#define NXPKG_FLAG_SIGNED     0x0001u
#define NXPKG_SIGNATURE_SIZE  128

/* Entry modes */
#define NXPKG_MODE_FILE       0        /* plain data file */
#define NXPKG_MODE_EXEC       1        /* program: installed executable */

typedef enum {
    NXPKG_OK = 0,
    NXPKG_ERR_ARG,          /* NULL pointer or index out of range */
    NXPKG_ERR_TRUNCATED,    /* buffer shorter than the package says */
    NXPKG_ERR_MAGIC,        /* not an .nxpkg file */
    NXPKG_ERR_VERSION,      /* format version this code cannot read */
    NXPKG_ERR_HEADER,       /* header fields inconsistent */
    NXPKG_ERR_HEADER_CRC,   /* header checksum mismatch */
    NXPKG_ERR_META_CRC,     /* manifest or file table checksum mismatch */
    NXPKG_ERR_ENTRY,        /* file entry out of bounds or malformed */
    NXPKG_ERR_PATH,         /* unsafe, unsorted or duplicate path */
    NXPKG_ERR_DATA_CRC,     /* file contents checksum mismatch */
    NXPKG_ERR_TOO_LARGE     /* too many files or sizes above the limits */
} nxpkg_status_t;

/* An opened package: views into the caller's buffer, never copies. */
typedef struct {
    const uint8_t *base;        /* start of the package */
    uint32_t total_size;
    const uint8_t *manifest;    /* manifest.npa bytes, not NUL-terminated */
    uint32_t manifest_size;
    const uint8_t *table;
    uint32_t file_count;
    const uint8_t *data;
    uint32_t data_size;
    uint16_t flags;             /* NXPKG_FLAG_* */
    const uint8_t *signature;   /* the signature block, or NULL when unsigned */
} nxpkg_t;

typedef struct {
    const char *path;           /* NUL-terminated, relative, '/' separated */
    const uint8_t *data;
    uint32_t size;
    uint32_t crc32;
    uint16_t mode;              /* NXPKG_MODE_* */
} nxpkg_entry_t;

/* One file handed to nxpkg_write(). */
typedef struct {
    const char *path;
    const uint8_t *data;
    uint32_t size;
    uint16_t mode;
} nxpkg_input_t;

/** CRC-32 (IEEE 802.3, reflected, as in zlib). crc starts at 0. */
uint32_t nxpkg_crc32(uint32_t crc, const uint8_t *data, size_t len);

/**
 * nxpkg_path_is_safe - Whether a path may appear in a package.
 * Relative, '/' separated, 1..255 bytes, no empty, "." or ".." component,
 * no backslash, colon or control character. Returns 1 or 0.
 */
int nxpkg_path_is_safe(const char *path);

/**
 * nxpkg_open - Check a package held in memory and describe it.
 * @buf, @len: the whole file
 * @pkg:       filled on success; points into @buf
 *
 * @len may exceed the package (a larger buffer): bytes past total_size are
 * ignored, except the signature block of a signed package, which must be
 * present. nxapp_check_package() requires the exact file length.
 *
 * Verifies the magic, version, header and metadata checksums, every offset
 * and size, every path (safe, strictly ascending, so no duplicates) and
 * that file data is contiguous in table order. File contents are verified
 * by nxpkg_verify() or per file by nxpkg_entry_verify().
 */
nxpkg_status_t nxpkg_open(const uint8_t *buf, size_t len, nxpkg_t *pkg);

/** nxpkg_entry - Describe file number @index (0 .. file_count-1). */
nxpkg_status_t nxpkg_entry(const nxpkg_t *pkg, uint32_t index, nxpkg_entry_t *out);

/** nxpkg_entry_verify - Check one file's contents against its CRC-32. */
nxpkg_status_t nxpkg_entry_verify(const nxpkg_entry_t *entry);

/** nxpkg_verify - Check the contents of every file. */
nxpkg_status_t nxpkg_verify(const nxpkg_t *pkg);

/**
 * nxpkg_find - Look a path up (binary search over the sorted table).
 * Returns NXPKG_OK and fills @out, or NXPKG_ERR_ENTRY when absent.
 */
nxpkg_status_t nxpkg_find(const nxpkg_t *pkg, const char *path, nxpkg_entry_t *out);

/**
 * nxpkg_write_size - Bytes nxpkg_write() needs for these inputs.
 * Returns 0 when the inputs cannot form a package (limits exceeded).
 */
size_t nxpkg_write_size(uint32_t manifest_size, const nxpkg_input_t *files,
                        uint32_t file_count);

/**
 * nxpkg_write - Build a package in @out.
 * @files must already be sorted by path (strict byte order) with safe,
 * unique paths. The output is a pure function of the inputs: no timestamps
 * and no host details, so equal bundles give byte-identical packages.
 * @out_len receives the size written.
 */
nxpkg_status_t nxpkg_write(const uint8_t *manifest, uint32_t manifest_size,
                           const nxpkg_input_t *files, uint32_t file_count,
                           uint8_t *out, size_t out_cap, size_t *out_len);

/** nxpkg_strerror - Fixed English text for a status. Never NULL. */
const char *nxpkg_strerror(nxpkg_status_t status);

#endif /* NEOLYX_SDK_NXPKG_H */
