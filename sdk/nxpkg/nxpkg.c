/*
 * NeolyxOS SDK - .nxpkg application package format, version 2
 *
 * See nxpkg.h. Freestanding: no libc calls, no allocation, no I/O.
 *
 * Header (48 bytes, little-endian):
 *    0  magic[4]       "NXPK"
 *    4  u16 version    2
 *    6  u16 flags      0 (no flag is defined in this version)
 *    8  u32 header_size   48
 *   12  u32 total_size
 *   16  u32 manifest_off  20  u32 manifest_size
 *   24  u32 table_off     28  u32 file_count
 *   32  u32 data_off      36  u32 data_size
 *   40  u32 meta_crc      CRC-32 of the manifest followed by the table
 *   44  u32 header_crc    CRC-32 of header bytes 0..43
 *
 * File entry (272 bytes):
 *    0  char path[256]  NUL-terminated, zero padded
 *  256  u32 offset      from data_off
 *  260  u32 size
 *  264  u32 crc32       of the file contents
 *  268  u16 mode        NXPKG_MODE_*
 *  270  u16 reserved    0
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxpkg.h"

/* ============ Little-endian access ============ */

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)(v >> 8);
}

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)(v >> 24);
}

/* ============ Small string helpers (no libc) ============ */

static size_t path_len(const char *s, size_t max) {
    size_t n = 0;
    while (n < max && s[n] != '\0') n++;
    return n;
}

/* Byte-wise comparison of two NUL-terminated strings */
static int path_cmp(const char *a, const char *b) {
    const unsigned char *x = (const unsigned char *)a;
    const unsigned char *y = (const unsigned char *)b;
    while (*x != '\0' && *x == *y) { x++; y++; }
    return (int)*x - (int)*y;
}

/* ============ CRC-32 ============ */

uint32_t nxpkg_crc32(uint32_t crc, const uint8_t *data, size_t len) {
    if (!data) return crc;
    crc = ~crc;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc >> 1) ^ (0xEDB88320U & (uint32_t)-(int32_t)(crc & 1U));
        }
    }
    return ~crc;
}

/* ============ Paths ============ */

int nxpkg_path_is_safe(const char *path) {
    if (!path) return 0;
    size_t len = path_len(path, NXPKG_PATH_MAX);
    if (len == 0 || len >= NXPKG_PATH_MAX) return 0;

    size_t comp_start = 0;
    for (size_t i = 0; i <= len; i++) {
        unsigned char c = (unsigned char)path[i];
        if (i < len && c != '/') {
            if (c < 0x20 || c == 0x7F || c == '\\' || c == ':') return 0;
            continue;
        }
        /* end of a component: [comp_start, i) */
        size_t n = i - comp_start;
        if (n == 0) return 0;                       /* leading, trailing or double '/' */
        if (n == 1 && path[comp_start] == '.') return 0;
        if (n == 2 && path[comp_start] == '.' && path[comp_start + 1] == '.') return 0;
        comp_start = i + 1;
    }
    return 1;
}

/* ============ Reading ============ */

/* Whether [off, off + size) lies inside [0, total) without overflow */
static int range_ok(uint32_t off, uint32_t size, uint32_t total) {
    return off <= total && size <= total - off;
}

nxpkg_status_t nxpkg_open(const uint8_t *buf, size_t len, nxpkg_t *pkg) {
    if (!buf || !pkg) return NXPKG_ERR_ARG;
    if (len < NXPKG_HEADER_SIZE) return NXPKG_ERR_TRUNCATED;

    if (buf[0] != 'N' || buf[1] != 'X' || buf[2] != 'P' || buf[3] != 'K') {
        return NXPKG_ERR_MAGIC;
    }
    if (rd16(buf + 4) != NXPKG_VERSION) return NXPKG_ERR_VERSION;
    if (nxpkg_crc32(0, buf, 44) != rd32(buf + 44)) return NXPKG_ERR_HEADER_CRC;

    uint16_t flags        = rd16(buf + 6);
    uint32_t header_size  = rd32(buf + 8);
    uint32_t total_size   = rd32(buf + 12);
    uint32_t manifest_off = rd32(buf + 16);
    uint32_t manifest_len = rd32(buf + 20);
    uint32_t table_off    = rd32(buf + 24);
    uint32_t file_count   = rd32(buf + 28);
    uint32_t data_off     = rd32(buf + 32);
    uint32_t data_size    = rd32(buf + 36);

    if ((flags & ~NXPKG_FLAG_SIGNED) != 0 || header_size != NXPKG_HEADER_SIZE) return NXPKG_ERR_HEADER;
    if ((size_t)total_size > len) return NXPKG_ERR_TRUNCATED;
    if ((flags & NXPKG_FLAG_SIGNED) && len - (size_t)total_size < NXPKG_SIGNATURE_SIZE) {
        return NXPKG_ERR_TRUNCATED;
    }
    if (file_count > NXPKG_MAX_FILES || manifest_len > NXPKG_MAX_MANIFEST) {
        return NXPKG_ERR_TOO_LARGE;
    }
    if (manifest_len == 0) return NXPKG_ERR_HEADER;

    /* The sections follow each other with no gap and no overlap */
    uint32_t table_size = file_count * (uint32_t)NXPKG_ENTRY_SIZE;
    if (manifest_off != NXPKG_HEADER_SIZE ||
        !range_ok(manifest_off, manifest_len, total_size) ||
        table_off != manifest_off + manifest_len ||
        !range_ok(table_off, table_size, total_size) ||
        data_off != table_off + table_size ||
        !range_ok(data_off, data_size, total_size) ||
        data_off + data_size != total_size) {
        return NXPKG_ERR_HEADER;
    }

    uint32_t meta = nxpkg_crc32(0, buf + manifest_off, manifest_len);
    meta = nxpkg_crc32(meta, buf + table_off, table_size);
    if (meta != rd32(buf + 40)) return NXPKG_ERR_META_CRC;

    /* Entries: safe, strictly ascending paths; data contiguous in order */
    uint32_t expected_off = 0;
    const char *prev = NULL;
    for (uint32_t i = 0; i < file_count; i++) {
        const uint8_t *e = buf + table_off + (size_t)i * NXPKG_ENTRY_SIZE;
        const char *path = (const char *)e;
        size_t plen = path_len(path, NXPKG_PATH_MAX);
        if (plen >= NXPKG_PATH_MAX) return NXPKG_ERR_PATH;   /* no terminator */
        for (size_t k = plen; k < NXPKG_PATH_MAX; k++) {
            if (path[k] != '\0') return NXPKG_ERR_PATH;       /* padding not zero */
        }
        if (!nxpkg_path_is_safe(path)) return NXPKG_ERR_PATH;
        if (prev && path_cmp(prev, path) >= 0) return NXPKG_ERR_PATH;
        prev = path;

        uint32_t off  = rd32(e + 256);
        uint32_t size = rd32(e + 260);
        uint16_t mode = rd16(e + 268);
        if (off != expected_off || !range_ok(off, size, data_size)) return NXPKG_ERR_ENTRY;
        if (mode != NXPKG_MODE_FILE && mode != NXPKG_MODE_EXEC) return NXPKG_ERR_ENTRY;
        if (rd16(e + 270) != 0) return NXPKG_ERR_ENTRY;
        expected_off = off + size;
    }
    if (expected_off != data_size) return NXPKG_ERR_ENTRY;

    pkg->base = buf;
    pkg->total_size = total_size;
    pkg->manifest = buf + manifest_off;
    pkg->manifest_size = manifest_len;
    pkg->table = buf + table_off;
    pkg->file_count = file_count;
    pkg->data = buf + data_off;
    pkg->data_size = data_size;
    pkg->flags = flags;
    pkg->signature = (flags & NXPKG_FLAG_SIGNED) ? buf + total_size : NULL;
    return NXPKG_OK;
}

nxpkg_status_t nxpkg_entry(const nxpkg_t *pkg, uint32_t index, nxpkg_entry_t *out) {
    if (!pkg || !out || !pkg->table || !pkg->data) return NXPKG_ERR_ARG;
    if (index >= pkg->file_count) return NXPKG_ERR_ARG;

    const uint8_t *e = pkg->table + (size_t)index * NXPKG_ENTRY_SIZE;
    uint32_t off  = rd32(e + 256);
    uint32_t size = rd32(e + 260);
    /* nxpkg_open() checked this; checked again so a caller-built nxpkg_t
     * can never make this function read outside the data section. */
    if (!range_ok(off, size, pkg->data_size)) return NXPKG_ERR_ENTRY;

    out->path  = (const char *)e;
    out->data  = pkg->data + off;
    out->size  = size;
    out->crc32 = rd32(e + 264);
    out->mode  = rd16(e + 268);
    return NXPKG_OK;
}

nxpkg_status_t nxpkg_entry_verify(const nxpkg_entry_t *entry) {
    if (!entry || !entry->data) return NXPKG_ERR_ARG;
    return nxpkg_crc32(0, entry->data, entry->size) == entry->crc32
        ? NXPKG_OK : NXPKG_ERR_DATA_CRC;
}

nxpkg_status_t nxpkg_verify(const nxpkg_t *pkg) {
    if (!pkg) return NXPKG_ERR_ARG;
    for (uint32_t i = 0; i < pkg->file_count; i++) {
        nxpkg_entry_t entry;
        nxpkg_status_t st = nxpkg_entry(pkg, i, &entry);
        if (st != NXPKG_OK) return st;
        st = nxpkg_entry_verify(&entry);
        if (st != NXPKG_OK) return st;
    }
    return NXPKG_OK;
}

nxpkg_status_t nxpkg_find(const nxpkg_t *pkg, const char *path, nxpkg_entry_t *out) {
    if (!pkg || !path || !out || !pkg->table) return NXPKG_ERR_ARG;
    uint32_t lo = 0, hi = pkg->file_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        const char *candidate = (const char *)(pkg->table + (size_t)mid * NXPKG_ENTRY_SIZE);
        int c = path_cmp(candidate, path);
        if (c == 0) return nxpkg_entry(pkg, mid, out);
        if (c < 0) lo = mid + 1; else hi = mid;
    }
    return NXPKG_ERR_ENTRY;
}

/* ============ Writing ============ */

size_t nxpkg_write_size(uint32_t manifest_size, const nxpkg_input_t *files,
                        uint32_t file_count) {
    if (manifest_size == 0 || manifest_size > NXPKG_MAX_MANIFEST) return 0;
    if (file_count > NXPKG_MAX_FILES || (file_count > 0 && !files)) return 0;

    uint64_t total = (uint64_t)NXPKG_HEADER_SIZE + manifest_size +
                     (uint64_t)file_count * NXPKG_ENTRY_SIZE;
    for (uint32_t i = 0; i < file_count; i++) total += files[i].size;
    if (total > 0xFFFFFFFFULL) return 0;
    return (size_t)total;
}

nxpkg_status_t nxpkg_write(const uint8_t *manifest, uint32_t manifest_size,
                           const nxpkg_input_t *files, uint32_t file_count,
                           uint8_t *out, size_t out_cap, size_t *out_len) {
    if (!manifest || !out || !out_len || (file_count > 0 && !files)) return NXPKG_ERR_ARG;

    size_t total = nxpkg_write_size(manifest_size, files, file_count);
    if (total == 0) return NXPKG_ERR_TOO_LARGE;
    if (total > out_cap) return NXPKG_ERR_TRUNCATED;

    for (uint32_t i = 0; i < file_count; i++) {
        if (!nxpkg_path_is_safe(files[i].path)) return NXPKG_ERR_PATH;
        if (i > 0 && path_cmp(files[i - 1].path, files[i].path) >= 0) return NXPKG_ERR_PATH;
        if (files[i].size > 0 && !files[i].data) return NXPKG_ERR_ARG;
        if (files[i].mode != NXPKG_MODE_FILE && files[i].mode != NXPKG_MODE_EXEC) {
            return NXPKG_ERR_ENTRY;
        }
    }

    uint32_t manifest_off = NXPKG_HEADER_SIZE;
    uint32_t table_off = manifest_off + manifest_size;
    uint32_t table_size = file_count * (uint32_t)NXPKG_ENTRY_SIZE;
    uint32_t data_off = table_off + table_size;
    uint32_t data_size = (uint32_t)total - data_off;

    for (uint32_t i = 0; i < manifest_size; i++) out[manifest_off + i] = manifest[i];

    uint32_t offset = 0;
    for (uint32_t i = 0; i < file_count; i++) {
        uint8_t *e = out + table_off + (size_t)i * NXPKG_ENTRY_SIZE;
        size_t plen = path_len(files[i].path, NXPKG_PATH_MAX);
        for (size_t k = 0; k < NXPKG_PATH_MAX; k++) {
            e[k] = (k < plen) ? (uint8_t)files[i].path[k] : 0;
        }
        uint8_t *dst = out + data_off + offset;
        for (uint32_t k = 0; k < files[i].size; k++) dst[k] = files[i].data[k];

        wr32(e + 256, offset);
        wr32(e + 260, files[i].size);
        wr32(e + 264, nxpkg_crc32(0, dst, files[i].size));
        wr16(e + 268, files[i].mode);
        wr16(e + 270, 0);
        offset += files[i].size;
    }

    out[0] = 'N'; out[1] = 'X'; out[2] = 'P'; out[3] = 'K';
    wr16(out + 4, NXPKG_VERSION);
    wr16(out + 6, 0);
    wr32(out + 8, NXPKG_HEADER_SIZE);
    wr32(out + 12, (uint32_t)total);
    wr32(out + 16, manifest_off);
    wr32(out + 20, manifest_size);
    wr32(out + 24, table_off);
    wr32(out + 28, file_count);
    wr32(out + 32, data_off);
    wr32(out + 36, data_size);
    uint32_t meta = nxpkg_crc32(0, out + manifest_off, manifest_size);
    meta = nxpkg_crc32(meta, out + table_off, table_size);
    wr32(out + 40, meta);
    wr32(out + 44, nxpkg_crc32(0, out, 44));

    *out_len = total;
    return NXPKG_OK;
}

/* ============ Messages ============ */

const char *nxpkg_strerror(nxpkg_status_t status) {
    switch (status) {
        case NXPKG_OK:             return "ok";
        case NXPKG_ERR_ARG:        return "invalid argument";
        case NXPKG_ERR_TRUNCATED:  return "file is shorter than the package says";
        case NXPKG_ERR_MAGIC:      return "not an .nxpkg file";
        case NXPKG_ERR_VERSION:    return "unsupported package format version";
        case NXPKG_ERR_HEADER:     return "inconsistent package header";
        case NXPKG_ERR_HEADER_CRC: return "header checksum mismatch";
        case NXPKG_ERR_META_CRC:   return "manifest or file table checksum mismatch";
        case NXPKG_ERR_ENTRY:      return "malformed or missing file entry";
        case NXPKG_ERR_PATH:       return "unsafe, unsorted or duplicate path";
        case NXPKG_ERR_DATA_CRC:   return "file contents checksum mismatch";
        case NXPKG_ERR_TOO_LARGE:  return "package exceeds the format limits";
    }
    return "unknown error";
}
