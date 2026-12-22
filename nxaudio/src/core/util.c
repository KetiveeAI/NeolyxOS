/*
 * NXAudio - allocation wrappers with counters, MD5, version and error text
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxa_internal.h"

/* ============ Allocation ============
 * A header in front of each block keeps its size so nxa_free can count. */
typedef union {
    size_t size;
    max_align_t align;
} nxa_block_hdr_t;

static nxa_alloc_stats_t g_stats;

size_t nxa_mul_size(size_t count, size_t size, int *ok) {
    if (size != 0 && count > SIZE_MAX / size) { if (ok) *ok = 0; return 0; }
    if (ok) *ok = 1;
    return count * size;
}

void *nxa_alloc(size_t size) {
    nxa_block_hdr_t *h;
    if (size == 0 || size > SIZE_MAX - sizeof *h) return NULL;
    h = (nxa_block_hdr_t *)malloc(sizeof *h + size);
    if (!h) return NULL;
    h->size = size;
    g_stats.live_bytes += size;
    g_stats.live_blocks++;
    g_stats.total_allocs++;
    if (g_stats.live_bytes > g_stats.peak_bytes) g_stats.peak_bytes = g_stats.live_bytes;
    return h + 1;
}

void *nxa_calloc(size_t count, size_t size) {
    int ok;
    size_t total = nxa_mul_size(count, size, &ok);
    void *p;
    if (!ok) return NULL;
    p = nxa_alloc(total);
    if (p) memset(p, 0, total);
    return p;
}

void nxa_free(void *ptr) {
    nxa_block_hdr_t *h;
    if (!ptr) return;
    h = (nxa_block_hdr_t *)ptr - 1;
    g_stats.live_bytes -= h->size;
    g_stats.live_blocks--;
    free(h);
}

void nxa_alloc_get_stats(nxa_alloc_stats_t *stats) {
    if (stats) *stats = g_stats;
}

void nxa_alloc_reset_peak(void) {
    g_stats.peak_bytes = g_stats.live_bytes;
}

/* ============ MD5 (RFC 1321) ============ */
static const uint8_t md5_shift[64] = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
};

/* floor(2^32 * abs(sin(i + 1))), i = 0 .. 63 */
static const uint32_t md5_k[64] = {
    0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
    0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu, 0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
    0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau, 0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
    0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
    0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu, 0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
    0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
    0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
    0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u, 0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u,
};

static void md5_block(uint32_t st[4], const uint8_t *p) {
    uint32_t m[16], a = st[0], b = st[1], c = st[2], d = st[3];
    for (int i = 0; i < 16; i++) m[i] = nxa_rd32le(p + 4 * i);
    for (int i = 0; i < 64; i++) {
        uint32_t f, t;
        int g;
        if (i < 16)      { f = (b & c) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) & 15; }
        else if (i < 48) { f = b ^ c ^ d;          g = (3 * i + 5) & 15; }
        else             { f = c ^ (b | ~d);       g = (7 * i) & 15; }
        t = a + f + md5_k[i] + m[g];
        a = d; d = c; c = b;
        b = b + ((t << md5_shift[i]) | (t >> (32 - md5_shift[i])));
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
}

void nxa_md5_init(nxa_md5_t *m) {
    m->state[0] = 0x67452301u; m->state[1] = 0xefcdab89u;
    m->state[2] = 0x98badcfeu; m->state[3] = 0x10325476u;
    m->bytes = 0;
}

void nxa_md5_update(nxa_md5_t *m, const void *data, size_t size) {
    const uint8_t *p = (const uint8_t *)data;
    size_t have = (size_t)(m->bytes & 63);
    m->bytes += size;
    if (have) {
        size_t take = 64 - have;
        if (take > size) take = size;
        memcpy(m->block + have, p, take);
        p += take; size -= take; have += take;
        if (have < 64) return;
        md5_block(m->state, m->block);
    }
    while (size >= 64) { md5_block(m->state, p); p += 64; size -= 64; }
    if (size) memcpy(m->block, p, size);
}

void nxa_md5_final(nxa_md5_t *m, uint8_t digest[16]) {
    uint64_t bits = m->bytes * 8;
    size_t have = (size_t)(m->bytes & 63);
    m->block[have++] = 0x80;
    if (have > 56) {
        memset(m->block + have, 0, 64 - have);
        md5_block(m->state, m->block);
        have = 0;
    }
    memset(m->block + have, 0, 56 - have);
    for (int i = 0; i < 8; i++) m->block[56 + i] = (uint8_t)(bits >> (8 * i));
    md5_block(m->state, m->block);
    for (int i = 0; i < 4; i++) {
        digest[4 * i]     = (uint8_t)(m->state[i]);
        digest[4 * i + 1] = (uint8_t)(m->state[i] >> 8);
        digest[4 * i + 2] = (uint8_t)(m->state[i] >> 16);
        digest[4 * i + 3] = (uint8_t)(m->state[i] >> 24);
    }
}

/* ============ Version and error text ============ */
const char *nxaudio_version(void) {
    return NXAUDIO_VERSION_STRING;
}

const char *nxaudio_error_string(nxaudio_error_t error) {
    switch (error) {
    case NXAUDIO_SUCCESS:             return "success";
    case NXAUDIO_ERROR_INIT:          return "NXAudio is not initialised";
    case NXAUDIO_ERROR_INVALID:       return "invalid argument or handle";
    case NXAUDIO_ERROR_NO_MEMORY:     return "out of memory";
    case NXAUDIO_ERROR_NO_DEVICE:     return "no such audio device";
    case NXAUDIO_ERROR_IO:            return "read or write failed";
    case NXAUDIO_ERROR_FORMAT:        return "not a known audio format";
    case NXAUDIO_ERROR_TIMEOUT:       return "timed out";
    case NXAUDIO_ERROR_BUSY:          return "queue full or no free slot";
    case NXAUDIO_ERROR_UNSUPPORTED:   return "format or feature not supported";
    case NXAUDIO_ERROR_NOT_AVAILABLE: return "not available on this system yet";
    case NXAUDIO_ERROR_CORRUPT:       return "damaged audio data";
    case NXAUDIO_ERROR_LIMIT:         return "audio data exceeds a size limit";
    case NXAUDIO_ERROR_STATE:         return "call not allowed in this state";
    }
    return "unknown error";
}
