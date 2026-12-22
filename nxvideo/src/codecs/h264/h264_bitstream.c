/*
 * NXH264 - NAL unit payload extraction and Exp-Golomb codes
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "h264_internal.h"

int h264_clz32(uint32_t v) {
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_clz(v);
#else
    int n = 0;
    if (!(v & 0xFFFF0000u)) { n += 16; v <<= 16; }
    if (!(v & 0xFF000000u)) { n += 8; v <<= 8; }
    if (!(v & 0xF0000000u)) { n += 4; v <<= 4; }
    if (!(v & 0xC0000000u)) { n += 2; v <<= 2; }
    if (!(v & 0x80000000u)) n += 1;
    return n;
#endif
}

/* 9.1: leadingZeroBits zeros, a one, then leadingZeroBits more bits.
 * More than 31 leading zeros cannot be a valid code: the reader is put
 * into its error state. */
uint32_t h264_ue(h264_br_t *b) {
    uint32_t v = h264_br_peek32(b);
    int lz;
    if (!v) {
        b->err = 1;
        b->pos = b->end;
        return 0;
    }
    lz = h264_clz32(v);
    h264_br_skip(b, (unsigned)lz + 1);
    if (!lz) return 0;
    return ((1u << lz) - 1) + h264_br_read(b, (unsigned)lz);
}

/* 9.1.1: codeNum k maps to (-1)^(k+1) * ceil(k / 2) */
int32_t h264_se(h264_br_t *b) {
    uint32_t k = h264_ue(b);
    if (k & 1) return (int32_t)(k / 2 + 1);
    return -(int32_t)(k / 2);
}

/* 7.4.1: inside a NAL unit the byte 0x03 after two zero bytes is an
 * emulation prevention byte and is not part of the RBSP. */
size_t h264_unescape(uint8_t *dst, const uint8_t *src, size_t size) {
    size_t n = 0, zeros = 0;
    for (size_t i = 0; i < size; i++) {
        uint8_t c = src[i];
        if (zeros >= 2 && c == 3) {
            zeros = 0;
            continue;
        }
        zeros = c ? 0 : zeros + 1;
        dst[n++] = c;
    }
    memset(dst + n, 0, H264_RBSP_PAD);
    return n;
}

/* 7.3.2.11: the RBSP ends with a one bit followed by zero bits (and
 * possibly cabac_zero_words). Everything before that one bit is data. */
size_t h264_rbsp_data_bits(const uint8_t *rbsp, size_t size) {
    while (size > 0 && rbsp[size - 1] == 0) size--;
    if (size == 0) return 0;
    {
        uint8_t last = rbsp[size - 1];
        size_t bits = size * 8;
        while (!(last & 1)) {
            last >>= 1;
            bits--;
        }
        return bits - 1;
    }
}
