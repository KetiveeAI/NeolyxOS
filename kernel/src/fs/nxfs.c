/*
 * NeolyxOS NXFS Implementation
 * 
 * Native filesystem. Order of writes: whatever a directory entry or an inode
 * refers to is on the media before the reference is, and is freed only after
 * the reference is gone from the media. A power cut can lose space or the
 * change in progress, not another file. The one change that needs two writes,
 * a name that moves to another directory block, is noted in the superblock
 * first (version 2) and finished by the next mount.
 *
 * Encrypted volumes are refused: there is no way to give the driver a key.
 * 
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "fs/nxfs.h"
#include "mm/kheap.h"
#include "core/panic.h"

/* ============ External Dependencies ============ */

extern void serial_puts(const char *s);
extern void serial_putc(char c);

/* ============ Block Device Operations ============ */

static nxfs_block_ops_t *block_ops = NULL;

void nxfs_set_block_ops(nxfs_block_ops_t *ops) {
    block_ops = ops;
}

/* ============ String Helpers ============ */

static void *nxfs_memset(void *s, int c, size_t n) {
    uint8_t *p = (uint8_t *)s;
    while (n--) *p++ = (uint8_t)c;
    return s;
}

static void *nxfs_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
    return dst;
}

static int nxfs_strlen(const char *s) {
    int len = 0;
    while (s[len]) len++;
    return len;
}

static void nxfs_strcpy(char *dst, const char *src, int max) {
    int i = 0;
    while (src[i] && i < max - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

/* ============ Block I/O ============ */

static int nxfs_read_block(void *device, uint64_t block, void *buffer) {
    if (!block_ops || !block_ops->read_block) {
        serial_puts("[NXFS] ERROR: No block device\n");
        return -1;
    }
    return block_ops->read_block(device, block, buffer);
}

static int nxfs_write_block(void *device, uint64_t block, const void *buffer) {
    if (!block_ops || !block_ops->write_block) {
        return -1;
    }
    return block_ops->write_block(device, block, buffer);
}

/* ============ Checksum ============ */

static uint32_t nxfs_checksum(const void *data, size_t size) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0;
    for (size_t i = 0; i < size; i++) {
        crc = crc ^ p[i];
        for (int j = 0; j < 8; j++) {
            if (crc & 1)
                crc = (crc >> 1) ^ 0xEDB88320;
            else
                crc >>= 1;
        }
    }
    return ~crc;
}

/* ============ AES-256 Encryption ============ */

/* AES S-box lookup table */
static const uint8_t aes_sbox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16
};

/* AES inverse S-box for decryption */
static const uint8_t aes_inv_sbox[256] = {
    0x52, 0x09, 0x6a, 0xd5, 0x30, 0x36, 0xa5, 0x38, 0xbf, 0x40, 0xa3, 0x9e, 0x81, 0xf3, 0xd7, 0xfb,
    0x7c, 0xe3, 0x39, 0x82, 0x9b, 0x2f, 0xff, 0x87, 0x34, 0x8e, 0x43, 0x44, 0xc4, 0xde, 0xe9, 0xcb,
    0x54, 0x7b, 0x94, 0x32, 0xa6, 0xc2, 0x23, 0x3d, 0xee, 0x4c, 0x95, 0x0b, 0x42, 0xfa, 0xc3, 0x4e,
    0x08, 0x2e, 0xa1, 0x66, 0x28, 0xd9, 0x24, 0xb2, 0x76, 0x5b, 0xa2, 0x49, 0x6d, 0x8b, 0xd1, 0x25,
    0x72, 0xf8, 0xf6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xd4, 0xa4, 0x5c, 0xcc, 0x5d, 0x65, 0xb6, 0x92,
    0x6c, 0x70, 0x48, 0x50, 0xfd, 0xed, 0xb9, 0xda, 0x5e, 0x15, 0x46, 0x57, 0xa7, 0x8d, 0x9d, 0x84,
    0x90, 0xd8, 0xab, 0x00, 0x8c, 0xbc, 0xd3, 0x0a, 0xf7, 0xe4, 0x58, 0x05, 0xb8, 0xb3, 0x45, 0x06,
    0xd0, 0x2c, 0x1e, 0x8f, 0xca, 0x3f, 0x0f, 0x02, 0xc1, 0xaf, 0xbd, 0x03, 0x01, 0x13, 0x8a, 0x6b,
    0x3a, 0x91, 0x11, 0x41, 0x4f, 0x67, 0xdc, 0xea, 0x97, 0xf2, 0xcf, 0xce, 0xf0, 0xb4, 0xe6, 0x73,
    0x96, 0xac, 0x74, 0x22, 0xe7, 0xad, 0x35, 0x85, 0xe2, 0xf9, 0x37, 0xe8, 0x1c, 0x75, 0xdf, 0x6e,
    0x47, 0xf1, 0x1a, 0x71, 0x1d, 0x29, 0xc5, 0x89, 0x6f, 0xb7, 0x62, 0x0e, 0xaa, 0x18, 0xbe, 0x1b,
    0xfc, 0x56, 0x3e, 0x4b, 0xc6, 0xd2, 0x79, 0x20, 0x9a, 0xdb, 0xc0, 0xfe, 0x78, 0xcd, 0x5a, 0xf4,
    0x1f, 0xdd, 0xa8, 0x33, 0x88, 0x07, 0xc7, 0x31, 0xb1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xec, 0x5f,
    0x60, 0x51, 0x7f, 0xa9, 0x19, 0xb5, 0x4a, 0x0d, 0x2d, 0xe5, 0x7a, 0x9f, 0x93, 0xc9, 0x9c, 0xef,
    0xa0, 0xe0, 0x3b, 0x4d, 0xae, 0x2a, 0xf5, 0xb0, 0xc8, 0xeb, 0xbb, 0x3c, 0x83, 0x53, 0x99, 0x61,
    0x17, 0x2b, 0x04, 0x7e, 0xba, 0x77, 0xd6, 0x26, 0xe1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0c, 0x7d
};

/* AES round constants */
static const uint8_t aes_rcon[11] = {0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36};

/* GF(2^8) multiplication */
static uint8_t aes_gmul(uint8_t a, uint8_t b) {
    uint8_t p = 0;
    for (int i = 0; i < 8; i++) {
        if (b & 1) p ^= a;
        uint8_t hi = a & 0x80;
        a <<= 1;
        if (hi) a ^= 0x1b;
        b >>= 1;
    }
    return p;
}

/* Expand 256-bit key to 240 bytes (15 round keys) */
static void aes256_key_expand(const uint8_t *key, uint8_t *round_keys) {
    nxfs_memcpy(round_keys, key, 32);
    
    uint8_t temp[4];
    int i = 8;  /* 8 words in 256-bit key */
    
    while (i < 60) {
        nxfs_memcpy(temp, &round_keys[(i-1)*4], 4);
        
        if (i % 8 == 0) {
            uint8_t t = temp[0];
            temp[0] = aes_sbox[temp[1]] ^ aes_rcon[i/8];
            temp[1] = aes_sbox[temp[2]];
            temp[2] = aes_sbox[temp[3]];
            temp[3] = aes_sbox[t];
        } else if (i % 8 == 4) {
            for (int j = 0; j < 4; j++) temp[j] = aes_sbox[temp[j]];
        }
        
        for (int j = 0; j < 4; j++) {
            round_keys[i*4 + j] = round_keys[(i-8)*4 + j] ^ temp[j];
        }
        i++;
    }
}

/* AES-256 encrypt single 16-byte block */
static void aes256_encrypt_block(const uint8_t *round_keys, uint8_t *block) {
    uint8_t state[16];
    nxfs_memcpy(state, block, 16);
    
    /* Initial round key addition */
    for (int i = 0; i < 16; i++) state[i] ^= round_keys[i];
    
    for (int round = 1; round <= 14; round++) {
        /* SubBytes */
        for (int i = 0; i < 16; i++) state[i] = aes_sbox[state[i]];
        
        /* ShiftRows */
        uint8_t t;
        t = state[1]; state[1] = state[5]; state[5] = state[9]; state[9] = state[13]; state[13] = t;
        t = state[2]; state[2] = state[10]; state[10] = t; t = state[6]; state[6] = state[14]; state[14] = t;
        t = state[15]; state[15] = state[11]; state[11] = state[7]; state[7] = state[3]; state[3] = t;
        
        /* MixColumns (skip on final round) */
        if (round < 14) {
            for (int c = 0; c < 4; c++) {
                uint8_t a[4];
                for (int i = 0; i < 4; i++) a[i] = state[c*4 + i];
                state[c*4 + 0] = aes_gmul(a[0],2) ^ aes_gmul(a[1],3) ^ a[2] ^ a[3];
                state[c*4 + 1] = a[0] ^ aes_gmul(a[1],2) ^ aes_gmul(a[2],3) ^ a[3];
                state[c*4 + 2] = a[0] ^ a[1] ^ aes_gmul(a[2],2) ^ aes_gmul(a[3],3);
                state[c*4 + 3] = aes_gmul(a[0],3) ^ a[1] ^ a[2] ^ aes_gmul(a[3],2);
            }
        }
        
        /* AddRoundKey */
        for (int i = 0; i < 16; i++) state[i] ^= round_keys[round*16 + i];
    }
    
    nxfs_memcpy(block, state, 16);
}

/* AES-256 decrypt single 16-byte block */
static void aes256_decrypt_block(const uint8_t *round_keys, uint8_t *block) {
    uint8_t state[16];
    nxfs_memcpy(state, block, 16);
    
    /* Initial round key addition (round 14) */
    for (int i = 0; i < 16; i++) state[i] ^= round_keys[14*16 + i];
    
    for (int round = 13; round >= 0; round--) {
        /* InvShiftRows */
        uint8_t t;
        t = state[13]; state[13] = state[9]; state[9] = state[5]; state[5] = state[1]; state[1] = t;
        t = state[2]; state[2] = state[10]; state[10] = t; t = state[6]; state[6] = state[14]; state[14] = t;
        t = state[3]; state[3] = state[7]; state[7] = state[11]; state[11] = state[15]; state[15] = t;
        
        /* InvSubBytes */
        for (int i = 0; i < 16; i++) state[i] = aes_inv_sbox[state[i]];
        
        /* AddRoundKey */
        for (int i = 0; i < 16; i++) state[i] ^= round_keys[round*16 + i];
        
        /* InvMixColumns (skip on final round) */
        if (round > 0) {
            for (int c = 0; c < 4; c++) {
                uint8_t a[4];
                for (int i = 0; i < 4; i++) a[i] = state[c*4 + i];
                state[c*4 + 0] = aes_gmul(a[0],14) ^ aes_gmul(a[1],11) ^ aes_gmul(a[2],13) ^ aes_gmul(a[3],9);
                state[c*4 + 1] = aes_gmul(a[0],9) ^ aes_gmul(a[1],14) ^ aes_gmul(a[2],11) ^ aes_gmul(a[3],13);
                state[c*4 + 2] = aes_gmul(a[0],13) ^ aes_gmul(a[1],9) ^ aes_gmul(a[2],14) ^ aes_gmul(a[3],11);
                state[c*4 + 3] = aes_gmul(a[0],11) ^ aes_gmul(a[1],13) ^ aes_gmul(a[2],9) ^ aes_gmul(a[3],14);
            }
        }
    }
    
    nxfs_memcpy(block, state, 16);
}

/**
 * nxfs_encrypt_block - AES-256-CBC encrypt a data block
 */
static void nxfs_encrypt_block(const uint8_t *key, const uint8_t *iv, 
                               void *data, size_t size) {
    if (!key || !iv || !data || size == 0) return;
    
    uint8_t round_keys[240];
    aes256_key_expand(key, round_keys);
    
    uint8_t prev[16];
    nxfs_memcpy(prev, iv, 16);
    
    uint8_t *ptr = (uint8_t *)data;
    size_t blocks = size / 16;
    
    for (size_t b = 0; b < blocks; b++) {
        /* XOR with previous ciphertext (CBC) */
        for (int i = 0; i < 16; i++) ptr[i] ^= prev[i];
        
        aes256_encrypt_block(round_keys, ptr);
        
        nxfs_memcpy(prev, ptr, 16);
        ptr += 16;
    }
}

/**
 * nxfs_decrypt_block - AES-256-CBC decrypt a data block
 */
static void nxfs_decrypt_block(const uint8_t *key, const uint8_t *iv,
                               void *data, size_t size) {
    if (!key || !iv || !data || size == 0) return;
    
    uint8_t round_keys[240];
    aes256_key_expand(key, round_keys);
    
    uint8_t prev[16], curr[16];
    nxfs_memcpy(prev, iv, 16);
    
    uint8_t *ptr = (uint8_t *)data;
    size_t blocks = size / 16;
    
    for (size_t b = 0; b < blocks; b++) {
        nxfs_memcpy(curr, ptr, 16);
        
        aes256_decrypt_block(round_keys, ptr);
        
        /* XOR with previous ciphertext (CBC) */
        for (int i = 0; i < 16; i++) ptr[i] ^= prev[i];
        
        nxfs_memcpy(prev, curr, 16);
        ptr += 16;
    }
}

static vfs_operations_t nxfs_ops;

/* ============ Volume helpers ============ */

#define NXFS_EXTENTS        12
#define NXFS_DIRENT_HEAD    12u     /* bytes of a directory entry before its name */
#define NXFS_BITS           (NXFS_BLOCK_SIZE * 8ULL)    /* bits in a bitmap block */
#define NXFS_MAX_BLOCKS     0x100000000ULL              /* extents have 32-bit logical numbers */
#define NXFS_INODES_PER_BLOCK   (NXFS_BLOCK_SIZE / sizeof(nxfs_inode_t))

/* Blocks are buffered on the heap: a kernel stack is 16 KB, and a file system
 * call has several buffers alive at a time. */
static uint8_t *nxfs_buffer(void) {
    uint8_t *b = (uint8_t *)kmalloc(NXFS_BLOCK_SIZE);
    if (!b) serial_puts("[NXFS] ERROR: no memory for a block buffer\n");
    return b;
}

/* Everything written before is on the media before anything written later.
 * A device without a flush writes through. */
static int nxfs_barrier(nxfs_mount_t *nxfs) {
    if (!block_ops || !block_ops->flush) return VFS_OK;
    if (block_ops->flush(nxfs->device) != 0) {
        serial_puts("[NXFS] ERROR: disk cache flush failed\n");
        return VFS_ERR_IO;
    }
    return VFS_OK;
}

/* Data, directory and inode table blocks */
static int nxfs_load(nxfs_mount_t *nxfs, uint64_t block, uint8_t *buf) {
    if (nxfs_read_block(nxfs->device, block, buf) != 0) return VFS_ERR_IO;
    if (nxfs->encrypted) {
        nxfs_decrypt_block(nxfs->encryption_key, nxfs->superblock.encryption_iv, buf, NXFS_BLOCK_SIZE);
    }
    return VFS_OK;
}

/* Leaves @buf encrypted on an encrypted volume */
static int nxfs_store(nxfs_mount_t *nxfs, uint64_t block, uint8_t *buf) {
    if (nxfs->encrypted) {
        nxfs_encrypt_block(nxfs->encryption_key, nxfs->superblock.encryption_iv, buf, NXFS_BLOCK_SIZE);
    }
    return nxfs_write_block(nxfs->device, block, buf) == 0 ? VFS_OK : VFS_ERR_IO;
}

/* ============ Block Allocation ============ */

/* Mark @block used. 1 = done, 0 = it was in use already, < 0 = VFS_ERR_* */
static int nxfs_take_block(nxfs_mount_t *nxfs, uint64_t block, uint8_t *buf) {
    uint64_t at = nxfs->superblock.block_bitmap_block + block / NXFS_BITS;
    uint32_t bit = (uint32_t)(block % NXFS_BITS);
    
    if (nxfs_read_block(nxfs->device, at, buf) != 0) return VFS_ERR_IO;
    if (buf[bit / 8] & (1u << (bit % 8))) return 0;
    buf[bit / 8] |= (uint8_t)(1u << (bit % 8));
    if (nxfs_write_block(nxfs->device, at, buf) != 0) return VFS_ERR_IO;
    if (nxfs->superblock.free_blocks > 0) nxfs->superblock.free_blocks--;
    return 1;
}

/*
 * Find free blocks at or after @from: a single one (@chunk 1), or @chunk of
 * them starting at a multiple of @chunk (16 to NXFS_BITS, a power of 2).
 * 1 = found, 0 = none, < 0 = VFS_ERR_*
 */
static int nxfs_find_free(nxfs_mount_t *nxfs, uint64_t from, uint32_t chunk, uint8_t *buf, uint64_t *found) {
    uint64_t total = nxfs->superblock.total_blocks;
    
    for (uint64_t base = from - from % NXFS_BITS; base < total; base += NXFS_BITS) {
        if (nxfs_read_block(nxfs->device, nxfs->superblock.block_bitmap_block + base / NXFS_BITS, buf) != 0) {
            return VFS_ERR_IO;
        }
        for (uint32_t bit = 0; bit < NXFS_BITS && base + bit < total; ) {
            if (chunk > 1) {
                uint32_t i = 0;
                while (i < chunk / 8 && buf[bit / 8 + i] == 0) i++;
                if (i == chunk / 8 && base + bit >= from && base + bit + chunk <= total) {
                    *found = base + bit;
                    return 1;
                }
                bit += chunk;
            } else if (bit % 8 == 0 && buf[bit / 8] == 0xFF) {
                bit += 8;
            } else {
                if (base + bit >= from && !(buf[bit / 8] & (1u << (bit % 8)))) {
                    *found = base + bit;
                    return 1;
                }
                bit++;
            }
        }
    }
    return 0;
}

/*
 * Allocate one block: @goal when it is free, so that a file stays in one
 * piece; else the start of free space @chunk blocks long, or shorter, so that
 * the next blocks fit behind it; else any free block.
 */
static int nxfs_alloc_block(nxfs_mount_t *nxfs, uint64_t goal, uint32_t chunk, uint64_t *out) {
    uint8_t *buf = nxfs_buffer();
    if (!buf) return VFS_ERR_NO_MEM;
    
    int rc = 0;
    uint64_t block = goal;
    if (goal >= nxfs->data_start && goal < nxfs->superblock.total_blocks) {
        rc = nxfs_take_block(nxfs, goal, buf);
    }
    for (uint32_t c = chunk; rc == 0 && c >= 16; c /= 4) {
        rc = nxfs_find_free(nxfs, nxfs->data_start, c, buf, &block);
        if (rc == 1) rc = nxfs_take_block(nxfs, block, buf);
    }
    if (rc == 0) {
        rc = nxfs_find_free(nxfs, nxfs->first_free, 1, buf, &block);
        if (rc == 1) rc = nxfs_take_block(nxfs, block, buf);
        if (rc == 1) nxfs->first_free = block + 1;
    }
    kfree(buf);
    
    if (rc < 0) {
        serial_puts("[NXFS] ERROR: cannot read or write the block bitmap\n");
        return rc;
    }
    if (rc == 0) return VFS_ERR_NO_SPACE;
    *out = block;
    return VFS_OK;
}

/*
 * Free @count blocks from @start. Nothing on the disk may refer to them any
 * more. A failure loses the space, not data: it is logged, and VFS_ERR_IO.
 */
static int nxfs_free_blocks(nxfs_mount_t *nxfs, uint64_t start, uint64_t count) {
    uint8_t *buf = nxfs_buffer();
    int failed = !buf;
    
    while (!failed && count > 0) {
        uint64_t at = nxfs->superblock.block_bitmap_block + start / NXFS_BITS;
        uint32_t bit = (uint32_t)(start % NXFS_BITS);
        uint64_t n = NXFS_BITS - bit;
        if (n > count) n = count;
        if (nxfs_read_block(nxfs->device, at, buf) != 0) { failed = 1; break; }
        uint64_t freed = 0;
        for (uint64_t i = bit; i < bit + n; i++) {
            if (buf[i / 8] & (1u << (i % 8))) freed++;
            buf[i / 8] &= (uint8_t)~(1u << (i % 8));
        }
        if (nxfs_write_block(nxfs->device, at, buf) != 0) { failed = 1; break; }
        nxfs->superblock.free_blocks += freed;
        if (start < nxfs->first_free) nxfs->first_free = start;
        start += n;
        count -= n;
    }
    kfree(buf);
    if (failed) serial_puts("[NXFS] ERROR: cannot free blocks; the space is lost\n");
    return failed ? VFS_ERR_IO : VFS_OK;
}

/* ============ Inodes ============ */

/* Whether inode @n lies in one 512-byte sector: 8 of the 15 in a block do. A
 * power cut leaves such an inode old or new, on every drive. The others can be
 * left half written by a drive that does not write 4 KB whole: the root folder
 * (inode 1) is one of them. */
static int nxfs_inode_whole(uint64_t n) {
    uint32_t at = (uint32_t)(n % NXFS_INODES_PER_BLOCK * sizeof(nxfs_inode_t));
    return at / 512 == (at + sizeof(nxfs_inode_t) - 1) / 512;
}

/* Take a free inode that lies in one sector (@whole), or any */
static int nxfs_take_inode(nxfs_mount_t *nxfs, int whole, uint64_t *out) {
    uint8_t *buf = nxfs_buffer();
    if (!buf) return VFS_ERR_NO_MEM;
    
    int rc = VFS_ERR_NO_SPACE;
    uint64_t total = nxfs->superblock.total_inodes;
    uint64_t *hint = whole ? &nxfs->first_whole_inode : &nxfs->first_free_inode;
    uint64_t first = *hint;
    for (uint64_t n = first; n < total; n++) {
        uint32_t bit = (uint32_t)(n % NXFS_BITS);
        uint64_t at = nxfs->superblock.inode_bitmap_block + n / NXFS_BITS;
        if ((bit == 0 || n == first) && nxfs_read_block(nxfs->device, at, buf) != 0) { rc = VFS_ERR_IO; break; }
        if (bit % 8 == 0 && buf[bit / 8] == 0xFF) { n += 7; continue; }
        if (n == 0 || (buf[bit / 8] & (1u << (bit % 8)))) continue;     /* inode 0 is reserved */
        if (whole && !nxfs_inode_whole(n)) continue;
        buf[bit / 8] |= (uint8_t)(1u << (bit % 8));
        if (nxfs_write_block(nxfs->device, at, buf) != 0) { rc = VFS_ERR_IO; break; }
        if (nxfs->superblock.free_inodes > 0) nxfs->superblock.free_inodes--;
        *hint = n + 1;
        *out = n;
        rc = VFS_OK;
        break;
    }
    if (rc == VFS_ERR_NO_SPACE) *hint = total;      /* until one is freed */
    kfree(buf);
    if (rc == VFS_ERR_IO) serial_puts("[NXFS] ERROR: cannot read or write the inode bitmap\n");
    return rc;
}

/* The others are used only when no inode in one sector is left */
static int nxfs_alloc_inode(nxfs_mount_t *nxfs, uint64_t *out) {
    int rc = nxfs_take_inode(nxfs, 1, out);
    return rc == VFS_ERR_NO_SPACE ? nxfs_take_inode(nxfs, 0, out) : rc;
}

/* As nxfs_free_blocks: no name may refer to the inode any more */
static int nxfs_free_inode(nxfs_mount_t *nxfs, uint64_t n) {
    uint8_t *buf = nxfs_buffer();
    uint64_t at = nxfs->superblock.inode_bitmap_block + n / NXFS_BITS;
    uint32_t bit = (uint32_t)(n % NXFS_BITS);
    int ok = buf && nxfs_read_block(nxfs->device, at, buf) == 0;
    
    if (ok) {
        buf[bit / 8] &= (uint8_t)~(1u << (bit % 8));
        ok = nxfs_write_block(nxfs->device, at, buf) == 0;
    }
    if (ok) {
        nxfs->superblock.free_inodes++;
        if (n < nxfs->first_free_inode) nxfs->first_free_inode = n;
        if (nxfs_inode_whole(n) && n < nxfs->first_whole_inode) nxfs->first_whole_inode = n;
    } else serial_puts("[NXFS] ERROR: cannot free an inode; it is lost\n");
    kfree(buf);
    return ok ? VFS_OK : VFS_ERR_IO;
}

static int nxfs_write_inode(nxfs_mount_t *nxfs, uint64_t n, const nxfs_inode_t *inode) {
    uint8_t *buf = nxfs_buffer();
    if (!buf) return VFS_ERR_NO_MEM;
    uint64_t block = nxfs->superblock.inode_table_block + n / NXFS_INODES_PER_BLOCK;
    
    int rc = nxfs_load(nxfs, block, buf);
    if (rc == VFS_OK) {
        nxfs_memcpy(buf + n % NXFS_INODES_PER_BLOCK * sizeof(nxfs_inode_t), inode, sizeof(nxfs_inode_t));
        rc = nxfs_store(nxfs, block, buf);
    }
    kfree(buf);
    if (rc != VFS_OK) serial_puts("[NXFS] ERROR: cannot write an inode\n");
    return rc;
}

/* Extents must not lead outside the data area */
static int nxfs_extents_ok(const nxfs_mount_t *nxfs, const nxfs_extent_t *e, int n) {
    for (int i = 0; i < n; i++) {
        uint64_t start = e[i].start_block;
        if (e[i].block_count == 0 || start < nxfs->data_start || start >= nxfs->superblock.total_blocks ||
            e[i].block_count > nxfs->superblock.total_blocks - start) return 0;
    }
    return 1;
}

static int nxfs_extent_count(const nxfs_inode_t *inode) {
    int n = 0;
    while (n < NXFS_EXTENTS && inode->extents[n].block_count) n++;
    return n;
}

/* Read inode @n and check it. Its chain blocks are left to nxfs_open_file. */
static int nxfs_read_inode(nxfs_mount_t *nxfs, uint64_t n, nxfs_inode_t *out) {
    if (n == 0 || n >= nxfs->superblock.total_inodes) {
        serial_puts("[NXFS] ERROR: a name refers to an inode that does not exist\n");
        return VFS_ERR_IO;
    }
    uint8_t *buf = nxfs_buffer();
    if (!buf) return VFS_ERR_NO_MEM;
    int rc = nxfs_load(nxfs, nxfs->superblock.inode_table_block + n / NXFS_INODES_PER_BLOCK, buf);
    if (rc == VFS_OK) {
        nxfs_memcpy(out, buf + n % NXFS_INODES_PER_BLOCK * sizeof(nxfs_inode_t), sizeof(nxfs_inode_t));
    }
    kfree(buf);
    if (rc != VFS_OK) return rc;
    
    int bad = !(out->flags & (NXFS_INODE_FILE | NXFS_INODE_DIR)) || out->size > NXFS_MAX_BLOCKS * NXFS_BLOCK_SIZE;
    if (!nxfs_extents_ok(nxfs, out->extents, nxfs_extent_count(out))) bad = 1;
    if (bad) {
        serial_puts("[NXFS] ERROR: damaged inode\n");
        return VFS_ERR_IO;
    }
    return VFS_OK;
}

static int nxfs_update_superblock(nxfs_mount_t *nxfs) {
    if (nxfs->superblock.version >= 2) nxfs->superblock.move = nxfs->move;
    nxfs->superblock.checksum = nxfs_checksum(&nxfs->superblock, NXFS_SUPERBLOCK_SUMMED);
    if (nxfs_write_block(nxfs->device, 0, &nxfs->superblock) != 0) {
        serial_puts("[NXFS] ERROR: cannot write the superblock\n");
        return VFS_ERR_IO;
    }
    return VFS_OK;
}

/* ============ Extents ============ */

/*
 * The inode holds the newest extents of a file. When it is full they move to a
 * chain block (version 2), which makes room for 12 more. So a file that grows
 * changes its inode, and a chain block only every 12 pieces.
 *
 * Chain blocks are never overwritten while the inode on the disk leads to
 * them: a changed one goes to a new block, the inode switches over in one
 * write, and the old block is freed after that.
 */

/* Longest chain: about 32,000 pieces, 512 KB of memory for an open file */
#define NXFS_MAX_CHAIN  128

static void nxfs_chain_put(nxfs_chain_t *c) {
    while (c && --c->refs == 0) {
        nxfs_chain_t *next = c->next;
        kfree(c);
        c = next;
    }
}

static nxfs_chain_t *nxfs_chain_get(nxfs_chain_t *c) {
    if (c) c->refs++;
    return c;
}

static uint32_t nxfs_chain_len(const nxfs_file_t *file) {
    uint32_t n = 0;
    for (const nxfs_chain_t *c = file->more; c; c = c->next) n++;
    return n;
}

/* @to becomes a copy of @from. It holds nothing before, or itself no chain. */
static void nxfs_file_copy(nxfs_file_t *to, const nxfs_file_t *from) {
    nxfs_memcpy(&to->inode, &from->inode, sizeof(to->inode));
    to->more = nxfs_chain_get(from->more);
}

/* @file changed as @with says; @with is used up */
static void nxfs_file_take(nxfs_file_t *file, nxfs_file_t *with) {
    nxfs_chain_put(file->more);
    *file = *with;
    with->more = NULL;
}

/* Read inode @n and all its extents. After an error there is nothing to put. */
static int nxfs_open_file(nxfs_mount_t *nxfs, uint64_t n, nxfs_file_t *out) {
    out->more = NULL;
    int rc = nxfs_read_inode(nxfs, n, &out->inode);
    if (rc != VFS_OK || nxfs->superblock.version < 2) return rc;
    
    nxfs_chain_t **link = &out->more;
    uint64_t at = out->inode.extent_tree;
    for (uint32_t len = 0; rc == VFS_OK && at != 0; len++) {
        const char *why = NULL;
        nxfs_chain_t *c = NULL;
        if (len == NXFS_MAX_CHAIN || at < nxfs->data_start || at >= nxfs->superblock.total_blocks) {
            why = "[NXFS] ERROR: damaged list of extents\n";     /* a loop, or nonsense */
        } else if (!(c = (nxfs_chain_t *)kzalloc(sizeof(nxfs_chain_t)))) {
            rc = VFS_ERR_NO_MEM;
            break;
        } else if (nxfs_load(nxfs, at, (uint8_t *)&c->disk) != VFS_OK) {
            why = "[NXFS] ERROR: cannot read a list of extents\n";
        } else if (c->disk.magic != NXFS_CHAIN_MAGIC || c->disk.count == 0 || c->disk.count > NXFS_CHAIN_EXTENTS ||
                   c->disk.checksum != nxfs_checksum((uint8_t *)&c->disk + 4, NXFS_BLOCK_SIZE - 4) ||
                   !nxfs_extents_ok(nxfs, c->disk.extents, c->disk.count)) {
            why = "[NXFS] ERROR: damaged list of extents\n";
        }
        if (why) {
            serial_puts(why);
            kfree(c);
            rc = VFS_ERR_IO;
            break;
        }
        c->at = at;
        c->refs = 1;
        *link = c;
        link = &c->next;
        at = c->disk.next;
    }
    if (rc != VFS_OK) {
        nxfs_chain_put(out->more);
        out->more = NULL;
    }
    return rc;
}

static uint64_t nxfs_find_extent(const nxfs_extent_t *e, int n, uint64_t lb) {
    for (int i = 0; i < n; i++) {
        uint64_t first = e[i].logical_start;
        if (lb >= first && lb - first < e[i].block_count) return e[i].start_block + (lb - first);
    }
    return 0;
}

/* The block that holds logical block @lb, or 0 for a hole */
static uint64_t nxfs_map(const nxfs_file_t *file, uint64_t lb) {
    uint64_t block = nxfs_find_extent(file->inode.extents, nxfs_extent_count(&file->inode), lb);
    for (const nxfs_chain_t *c = file->more; c && block == 0; c = c->next) {
        block = nxfs_find_extent(c->disk.extents, c->disk.count, lb);
    }
    return block;
}

static void nxfs_drop_extent(nxfs_inode_t *inode, int at) {
    for (int i = at; i < NXFS_EXTENTS - 1; i++) inode->extents[i] = inode->extents[i + 1];
    nxfs_memset(&inode->extents[NXFS_EXTENTS - 1], 0, sizeof(inode->extents[0]));
}

/* Put @n extents in a new chain block before @file's others. The block on the
 * disk is reserved now, so that saving cannot run out of space. */
static int nxfs_chain_add(nxfs_mount_t *nxfs, nxfs_file_t *file, const nxfs_extent_t *e, int n) {
    if (nxfs_chain_len(file) >= NXFS_MAX_CHAIN) return VFS_ERR_FBIG;
    nxfs_chain_t *c = (nxfs_chain_t *)kzalloc(sizeof(nxfs_chain_t));
    if (!c) return VFS_ERR_NO_MEM;
    int rc = nxfs_alloc_block(nxfs, 0, 1, &c->at);
    if (rc != VFS_OK) {
        kfree(c);
        return rc;
    }
    nxfs_memcpy(c->disk.extents, e, (size_t)n * sizeof(*e));
    c->disk.magic = NXFS_CHAIN_MAGIC;
    c->disk.count = (uint16_t)n;
    c->unsaved = 1;
    c->refs = 1;
    c->next = file->more;           /* takes over the file's reference */
    file->more = c;
    file->inode.extent_tree = c->at;
    return VFS_OK;
}

/* Move the inode's extents to the chain */
static int nxfs_spill(nxfs_mount_t *nxfs, nxfs_file_t *file) {
    nxfs_chain_t *head = file->more;
    if (head && head->disk.count + NXFS_EXTENTS <= NXFS_CHAIN_EXTENTS) {
        if (!head->unsaved) {
            /* Continue in a copy of the first chain block, in its place */
            file->more = nxfs_chain_get(head->next);
            int rc = nxfs_chain_add(nxfs, file, head->disk.extents, head->disk.count);
            if (rc != VFS_OK) {
                nxfs_chain_put(file->more);
                file->more = head;
                return rc;
            }
            nxfs_chain_put(head);
            head = file->more;
        }
        nxfs_memcpy(&head->disk.extents[head->disk.count], file->inode.extents, sizeof(file->inode.extents));
        head->disk.count += NXFS_EXTENTS;
    } else {
        int rc = nxfs_chain_add(nxfs, file, file->inode.extents, NXFS_EXTENTS);
        if (rc != VFS_OK) return rc;
    }
    nxfs_memset(file->inode.extents, 0, sizeof(file->inode.extents));
    return VFS_OK;
}

/* Record that @lb is in @block, joining it to a neighbour when possible.
 * @file is a copy that nxfs_save writes. VFS_ERR_FBIG: too many pieces. */
static int nxfs_add_extent(nxfs_mount_t *nxfs, nxfs_file_t *file, uint64_t lb, uint64_t block) {
    nxfs_inode_t *inode = &file->inode;
    int n = nxfs_extent_count(inode);
    if (lb >= NXFS_MAX_BLOCKS) return VFS_ERR_FBIG;
    
    int before = -1, after = -1;
    for (int i = 0; i < n; i++) {
        uint64_t count = inode->extents[i].block_count;
        if (inode->extents[i].logical_start + count == lb && inode->extents[i].start_block + count == block &&
            count < 0xFFFFFFFFULL) before = i;
        if (inode->extents[i].logical_start == lb + 1 && inode->extents[i].start_block == block + 1 &&
            count < 0xFFFFFFFFULL) after = i;
    }
    if (before >= 0) {
        inode->extents[before].block_count++;
        if (after >= 0 && (uint64_t)inode->extents[before].block_count + inode->extents[after].block_count <= 0xFFFFFFFFULL) {
            inode->extents[before].block_count += inode->extents[after].block_count;
            nxfs_drop_extent(inode, after);
        }
    } else if (after >= 0) {
        inode->extents[after].start_block--;
        inode->extents[after].logical_start--;
        inode->extents[after].block_count++;
    } else {
        if (n == NXFS_EXTENTS) {
            int rc = nxfs->superblock.version >= 2 ? nxfs_spill(nxfs, file) : VFS_ERR_FBIG;
            if (rc != VFS_OK) return rc;
            n = 0;
        }
        inode->extents[n].start_block = block;
        inode->extents[n].block_count = 1;
        inode->extents[n].logical_start = (uint32_t)lb;
    }
    inode->blocks++;
    return VFS_OK;
}

/* Cut @n extents at logical block @keep; returns how many are left */
static int nxfs_cut_extents(nxfs_extent_t *e, int n, uint64_t keep, uint64_t *gone) {
    int left = 0;
    for (int i = 0; i < n; i++) {
        uint64_t first = e[i].logical_start, count = e[i].block_count;
        uint64_t stays = first >= keep ? 0 : keep - first < count ? keep - first : count;
        *gone += count - stays;
        if (stays == 0) continue;
        e[left] = e[i];
        e[left++].block_count = (uint32_t)stays;
    }
    nxfs_memset(e + left, 0, (size_t)(n - left) * sizeof(*e));
    return left;
}

/* Cut @file, a copy, at logical block @keep. Nothing is freed yet. */
static int nxfs_cut_file(nxfs_mount_t *nxfs, nxfs_file_t *file, uint64_t keep) {
    uint64_t gone = 0;
    int inside = nxfs_cut_extents(file->inode.extents, nxfs_extent_count(&file->inode), keep, &gone);
    
    /* Chain blocks after the last one that changes stay as they are */
    int changed = 0, i = 0;
    for (const nxfs_chain_t *c = file->more; c; c = c->next) {
        i++;
        for (int k = 0; k < c->disk.count; k++) {
            if ((uint64_t)c->disk.extents[k].logical_start + c->disk.extents[k].block_count > keep) changed = i;
        }
    }
    int rc = VFS_OK;
    if (changed) {
        nxfs_chain_t *old = file->more, *c = old;
        nxfs_extent_t *e = (nxfs_extent_t *)nxfs_buffer();
        if (!e) return VFS_ERR_NO_MEM;
        for (i = 0; i < changed; i++) c = c->next;
        file->more = nxfs_chain_get(c);
        file->inode.extent_tree = c ? c->at : 0;
        for (; rc == VFS_OK && changed > 0; changed--) {
            c = old;
            for (i = 1; i < changed; i++) c = c->next;
            nxfs_memcpy(e, c->disk.extents, sizeof(c->disk.extents));
            int n = nxfs_cut_extents(e, c->disk.count, keep, &gone);
            if (n <= NXFS_EXTENTS - inside) {
                /* Back into the inode: a short file needs no chain block */
                nxfs_memcpy(&file->inode.extents[inside], e, (size_t)n * sizeof(*e));
                inside += n;
            } else {
                rc = nxfs_chain_add(nxfs, file, e, n);
            }
        }
        kfree(e);
        nxfs_chain_put(old);
    }
    file->inode.blocks -= file->inode.blocks < gone ? file->inode.blocks : gone;
    return rc;
}

/* Give back the chain blocks of a changed copy that is not going to be saved */
static void nxfs_drop_file(nxfs_mount_t *nxfs, nxfs_file_t *file) {
    for (nxfs_chain_t *c = file->more; c && c->unsaved; c = c->next) nxfs_free_blocks(nxfs, c->at, 1);
    nxfs_chain_put(file->more);
    file->more = NULL;
}

/*
 * Write @file as inode @n, after its chain blocks and, with @new_data, after
 * its data. After an error the inode may be on the disk all the same, so what
 * was allocated for it stays marked as used.
 */
static int nxfs_save(nxfs_mount_t *nxfs, uint64_t n, nxfs_file_t *file, int new_data) {
    int rc = VFS_OK;
    for (nxfs_chain_t *c = file->more; rc == VFS_OK && c && c->unsaved; c = c->next) {
        c->disk.next = c->next ? c->next->at : 0;
        c->disk.checksum = nxfs_checksum((uint8_t *)&c->disk + 4, NXFS_BLOCK_SIZE - 4);
        rc = nxfs_store(nxfs, c->at, (uint8_t *)&c->disk);
        if (rc != VFS_OK) serial_puts("[NXFS] ERROR: cannot write a list of extents\n");
        new_data = 1;
    }
    if (rc == VFS_OK && new_data) rc = nxfs_barrier(nxfs);
    if (rc == VFS_OK) rc = nxfs_write_inode(nxfs, n, &file->inode);
    if (rc != VFS_OK) nxfs->save_failed = 1;
    for (nxfs_chain_t *c = file->more; rc == VFS_OK && c && c->unsaved; c = c->next) c->unsaved = 0;
    return rc;
}

/* Did saving @file replace chain blocks of @old, its state before? */
static int nxfs_replaced(const nxfs_file_t *old, const nxfs_file_t *file) {
    if (!old->more) return 0;
    for (const nxfs_chain_t *c = file->more; c; c = c->next) if (c == old->more) return 0;
    return 1;
}

/* Free the chain blocks of @old that @file does not use. The inode that
 * leads to @file's is on the media. */
static int nxfs_free_replaced(nxfs_mount_t *nxfs, const nxfs_file_t *old, const nxfs_file_t *file) {
    int rc = VFS_OK;
    for (const nxfs_chain_t *c = old->more; c; c = c->next) {
        for (const nxfs_chain_t *used = file->more; used; used = used->next) if (used == c) return rc;
        if (nxfs_free_blocks(nxfs, c->at, 1) != VFS_OK) rc = VFS_ERR_IO;
    }
    return rc;
}

static int nxfs_free_extents(nxfs_mount_t *nxfs, const nxfs_extent_t *e, int n, uint64_t keep) {
    int rc = VFS_OK;
    for (int i = 0; i < n; i++) {
        uint64_t first = e[i].logical_start, count = e[i].block_count;
        uint64_t stays = first >= keep ? 0 : keep - first;
        if (stays < count && nxfs_free_blocks(nxfs, e[i].start_block + stays, count - stays) != VFS_OK) rc = VFS_ERR_IO;
    }
    return rc;
}

/* Free the blocks of @old from logical block @keep on. Goes on after an error
 * and returns it: the file is shorter already. */
static int nxfs_free_from(nxfs_mount_t *nxfs, const nxfs_file_t *old, uint64_t keep) {
    int rc = nxfs_free_extents(nxfs, old->inode.extents, nxfs_extent_count(&old->inode), keep);
    for (const nxfs_chain_t *c = old->more; c; c = c->next) {
        if (nxfs_free_extents(nxfs, c->disk.extents, c->disk.count, keep) != VFS_OK) rc = VFS_ERR_IO;
    }
    return rc;
}

/* Space to look for when a file cannot go on where it is. It doubles with
 * every piece, so files that grow side by side do not use up their extents. */
static uint32_t nxfs_chunk(const nxfs_file_t *file) {
    int n = nxfs_extent_count(&file->inode);
    if (file->more || n >= 12) return (uint32_t)NXFS_BITS;
    return n == 0 ? 1 : 8u << n;
}

/* ============ VFS Operations for NXFS ============ */

static int nxfs_vfs_open(vfs_node_t *node, uint32_t mode) {
    (void)node;
    (void)mode;
    return VFS_OK;
}

static int nxfs_vfs_close(vfs_node_t *node) {
    (void)node;
    return VFS_OK;
}

/* The volume of a node, or NULL */
static nxfs_mount_t *nxfs_of(const vfs_node_t *node) {
    if (!node || !node->private_data || !node->mount) return NULL;
    return (nxfs_mount_t *)node->mount->private_data;
}

static int64_t nxfs_vfs_read(vfs_node_t *node, void *buffer, uint64_t offset, uint64_t size) {
    nxfs_mount_t *nxfs = nxfs_of(node);
    if (!nxfs || !buffer) return VFS_ERR_INVALID;
    nxfs_file_t *file = (nxfs_file_t *)node->private_data;
    uint64_t length = file->inode.size;
    
    if (offset >= length) return 0;
    if (size > length - offset) size = length - offset;
    
    uint8_t *buf = nxfs_buffer();
    if (!buf) return VFS_ERR_NO_MEM;
    
    uint64_t done = 0;
    while (done < size) {
        uint64_t block = nxfs_map(file, (offset + done) / NXFS_BLOCK_SIZE);
        uint32_t at = (uint32_t)((offset + done) % NXFS_BLOCK_SIZE);
        uint64_t n = NXFS_BLOCK_SIZE - at;
        if (n > size - done) n = size - done;
        
        if (block == 0) {
            nxfs_memset((uint8_t *)buffer + done, 0, n);    /* never written: zeros */
        } else if (nxfs_load(nxfs, block, buf) != VFS_OK) {
            /* Never hand back the unfilled buffer; a failed read is not EOF */
            serial_puts("[NXFS] ERROR: read failed (disk I/O error)\n");
            kfree(buf);
            return done > 0 ? (int64_t)done : VFS_ERR_IO;
        } else {
            nxfs_memcpy((uint8_t *)buffer + done, buf + at, n);
        }
        done += n;
    }
    kfree(buf);
    return (int64_t)done;
}

/*
 * Clear the last block behind the end of the file. Needed before a file grows
 * without new data there: shortening leaves the old bytes, because clearing
 * them first would damage the file if the shorter length never reached the
 * disk. Nothing before the end changes, so this is safe at any time.
 */
static int nxfs_clear_tail(nxfs_mount_t *nxfs, const nxfs_file_t *file) {
    uint32_t keep = (uint32_t)(file->inode.size % NXFS_BLOCK_SIZE);
    uint64_t block = keep ? nxfs_map(file, file->inode.size / NXFS_BLOCK_SIZE) : 0;
    if (block == 0) return VFS_OK;
    
    uint8_t *buf = nxfs_buffer();
    if (!buf) return VFS_ERR_NO_MEM;
    int rc = nxfs_load(nxfs, block, buf);
    if (rc == VFS_OK) {
        nxfs_memset(buf + keep, 0, NXFS_BLOCK_SIZE - keep);
        rc = nxfs_store(nxfs, block, buf);
    }
    if (rc == VFS_OK) rc = nxfs_barrier(nxfs);
    kfree(buf);
    if (rc != VFS_OK) serial_puts("[NXFS] ERROR: cannot clear the end of a file\n");
    return rc;
}

/*
 * Returns the bytes stored, which can be fewer than asked for, or the reason
 * why none were. New data is on the media before the inode refers to it.
 */
static int64_t nxfs_vfs_write(vfs_node_t *node, const void *buffer, uint64_t offset, uint64_t size) {
    nxfs_mount_t *nxfs = nxfs_of(node);
    if (!nxfs || (!buffer && size)) return VFS_ERR_INVALID;
    if (node->type == VFS_DIRECTORY) return VFS_ERR_IS_DIR;
    if (nxfs->flags & NXFS_MOUNT_RDONLY) return VFS_ERR_READ_ONLY;
    if (size == 0) return 0;
    if (offset >= NXFS_MAX_BLOCKS * NXFS_BLOCK_SIZE) return VFS_ERR_FBIG;
    if (size > NXFS_MAX_BLOCKS * NXFS_BLOCK_SIZE - offset) size = NXFS_MAX_BLOCKS * NXFS_BLOCK_SIZE - offset;
    
    /* Work on a copy: the open file changes only when the disk did */
    nxfs_file_t *now = (nxfs_file_t *)node->private_data;
    nxfs_file_t file;
    uint8_t *buf = nxfs_buffer();
    if (!buf) return VFS_ERR_NO_MEM;
    nxfs_file_copy(&file, now);
    
    int rc = offset > file.inode.size ? nxfs_clear_tail(nxfs, &file) : VFS_OK;
    int added = 0;
    uint64_t done = 0;
    while (rc == VFS_OK && done < size) {
        uint64_t lb = (offset + done) / NXFS_BLOCK_SIZE;
        uint32_t at = (uint32_t)((offset + done) % NXFS_BLOCK_SIZE);
        uint64_t n = NXFS_BLOCK_SIZE - at;
        if (n > size - done) n = size - done;
        
        uint64_t block = nxfs_map(&file, lb);
        int fresh = block == 0;
        if (fresh) {
            uint64_t before = lb ? nxfs_map(&file, lb - 1) : 0;
            rc = nxfs_alloc_block(nxfs, before ? before + 1 : 0, nxfs_chunk(&file), &block);
            if (rc != VFS_OK) break;
            nxfs_memset(buf, 0, NXFS_BLOCK_SIZE);
        } else if (n < NXFS_BLOCK_SIZE) {
            rc = nxfs_load(nxfs, block, buf);
            if (rc != VFS_OK) break;
        }
        nxfs_memcpy(buf + at, (const uint8_t *)buffer + done, n);
        rc = nxfs_store(nxfs, block, buf);
        if (rc == VFS_OK && fresh) rc = nxfs_add_extent(nxfs, &file, lb, block);
        if (rc != VFS_OK) {
            if (fresh) nxfs_free_blocks(nxfs, block, 1);    /* nothing refers to it */
            break;
        }
        added |= fresh;
        done += n;
    }
    kfree(buf);
    
    if (rc == VFS_ERR_FBIG) serial_puts("[NXFS] ERROR: write: the file is in too many pieces to grow\n");
    else if (rc == VFS_ERR_IO) serial_puts("[NXFS] ERROR: write failed (disk I/O error)\n");
    
    int grown = done > 0 && offset + done > file.inode.size;
    if (grown) file.inode.size = offset + done;
    if (added || grown) {
        int saved = nxfs_save(nxfs, node->inode, &file, added);
        if (saved != VFS_OK) {
            /* The new blocks stay marked as used: the inode that refers
             * to them may have reached the disk. */
            nxfs_chain_put(file.more);
            return saved;
        }
        /* A chain block that was replaced is lost space if this fails */
        if (nxfs_replaced(now, &file) && nxfs_barrier(nxfs) == VFS_OK) nxfs_free_replaced(nxfs, now, &file);
        nxfs_file_take(now, &file);
        node->size = now->inode.size;
    }
    nxfs_chain_put(file.more);
    return done > 0 ? (int64_t)done : rc;
}

/* Set the length; blocks past it are freed once the inode is on the media
 * without them. A file in very many pieces can need a free block to shorten. */
static int nxfs_vfs_truncate(vfs_node_t *node, uint64_t new_size) {
    nxfs_mount_t *nxfs = nxfs_of(node);
    if (!nxfs) return VFS_ERR_INVALID;
    if (node->type == VFS_DIRECTORY) return VFS_ERR_IS_DIR;
    if (nxfs->flags & NXFS_MOUNT_RDONLY) return VFS_ERR_READ_ONLY;
    if (new_size > NXFS_MAX_BLOCKS * NXFS_BLOCK_SIZE) return VFS_ERR_FBIG;
    
    nxfs_file_t *now = (nxfs_file_t *)node->private_data;
    if (new_size == now->inode.size) return VFS_OK;
    int shrunk = new_size < now->inode.size;
    
    /* Growing leaves a hole, which reads as zeros */
    if (!shrunk) {
        int rc = nxfs_clear_tail(nxfs, now);
        if (rc != VFS_OK) return rc;
    }
    
    nxfs_file_t file;
    nxfs_file_copy(&file, now);
    uint64_t keep = (new_size + NXFS_BLOCK_SIZE - 1) / NXFS_BLOCK_SIZE;
    int rc = nxfs_cut_file(nxfs, &file, keep);
    if (rc != VFS_OK) {
        nxfs_drop_file(nxfs, &file);
        return rc;
    }
    file.inode.size = new_size;
    rc = nxfs_save(nxfs, node->inode, &file, 0);
    if (rc == VFS_OK) {
        nxfs_file_t old;
        nxfs_file_copy(&old, now);
        nxfs_file_take(now, &file);
        node->size = new_size;
        /* Before blocks are freed, or the end is cleared by a later change */
        if (shrunk) rc = nxfs_barrier(nxfs);
        if (rc == VFS_OK) {
            rc = nxfs_free_from(nxfs, &old, keep);
            if (nxfs_free_replaced(nxfs, &old, now) != VFS_OK) rc = VFS_ERR_IO;
        }
        nxfs_chain_put(old.more);
    }
    nxfs_chain_put(file.more);
    return rc;
}

/* A lookup node is going away: free its inode copy (not the mount root's). */
static void nxfs_vfs_release(vfs_node_t *node) {
    if (!node || !(node->flags & VFS_NODE_TRANSIENT)) return;
    if (node->private_data) nxfs_chain_put(((nxfs_file_t *)node->private_data)->more);
    kfree(node->private_data);
    node->private_data = NULL;
}

/* Another open node of the same file was written or resized. */
static void nxfs_vfs_refresh(vfs_node_t *dst, const vfs_node_t *src) {
    if (!dst->private_data || !src->private_data || dst->private_data == src->private_data) return;
    nxfs_file_t copy;
    nxfs_file_copy(&copy, (const nxfs_file_t *)src->private_data);
    nxfs_file_take((nxfs_file_t *)dst->private_data, &copy);
    dst->size = src->size;
}

/* ============ Directory Blocks ============ */

/*
 * A directory block is a row of records that covers it. A record holds
 * record_len bytes: 12 bytes of header, the name, and free space that a new
 * record can be split off from. Inode 0 marks a record that is all free.
 */

static uint32_t nxfs_align4(uint32_t n) { return (n + 3) & ~3u; }

/* Length of the record at @pos, or 0 when no valid record is there */
static uint32_t nxfs_record(const uint8_t *buf, uint32_t pos) {
    if (pos + NXFS_DIRENT_HEAD > NXFS_BLOCK_SIZE) return 0;
    uint32_t len = ((const nxfs_dirent_t *)(buf + pos))->record_len;
    return len < NXFS_DIRENT_HEAD || len > NXFS_BLOCK_SIZE - pos ? 0 : len;
}

/* Length of the record's name; never more than fits in the record */
static uint32_t nxfs_record_name(const nxfs_dirent_t *de) {
    uint32_t room = de->record_len - NXFS_DIRENT_HEAD;
    return de->name_len < room ? de->name_len : room;
}

/* Letter case of A to Z, the same rule as FAT and System Integrity Protection.
 * All other bytes of a name are compared as they are. */
static char nxfs_lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c; }

/* Position of @name, or -1; @prev is the record before it, or -1. With
 * @any_case also a name that differs in letter case only. */
static int nxfs_buf_find(const uint8_t *buf, const char *name, uint32_t name_len, int any_case, int *prev) {
    int before = -1;
    uint32_t len;
    for (uint32_t pos = 0; (len = nxfs_record(buf, pos)) != 0; pos += len) {
        const nxfs_dirent_t *de = (const nxfs_dirent_t *)(buf + pos);
        if (de->inode != 0 && nxfs_record_name(de) == name_len) {
            const char *n = (const char *)buf + pos + NXFS_DIRENT_HEAD;
            uint32_t i = 0;
            while (i < name_len && (n[i] == name[i] || (any_case && nxfs_lower(n[i]) == nxfs_lower(name[i])))) i++;
            if (i == name_len) {
                if (prev) *prev = before;
                return (int)pos;
            }
        }
        before = (int)pos;
    }
    return -1;
}

static void nxfs_buf_set(uint8_t *buf, uint32_t pos, uint32_t record_len, uint64_t inode, int dir,
                         const char *name, uint32_t name_len) {
    nxfs_dirent_t *de = (nxfs_dirent_t *)(buf + pos);
    nxfs_memset(de, 0, NXFS_DIRENT_HEAD + nxfs_align4(name_len));
    de->inode = inode;
    de->record_len = (uint16_t)record_len;
    de->name_len = (uint8_t)name_len;
    de->file_type = dir ? 2 : 1;
    nxfs_memcpy(buf + pos + NXFS_DIRENT_HEAD, name, name_len);
}

/* Add a record; 0 when the block has no room */
static int nxfs_buf_insert(uint8_t *buf, uint64_t inode, int dir, const char *name, uint32_t name_len) {
    uint32_t need = NXFS_DIRENT_HEAD + nxfs_align4(name_len);
    uint32_t len;
    for (uint32_t pos = 0; (len = nxfs_record(buf, pos)) != 0; pos += len) {
        nxfs_dirent_t *de = (nxfs_dirent_t *)(buf + pos);
        uint32_t used = de->inode == 0 ? 0 : NXFS_DIRENT_HEAD + nxfs_align4(nxfs_record_name(de));
        if (len < used + need) continue;
        if (used) de->record_len = (uint16_t)used;
        nxfs_buf_set(buf, pos + used, len - used, inode, dir, name, name_len);
        return 1;
    }
    return 0;
}

static void nxfs_buf_remove(uint8_t *buf, int pos, int prev) {
    nxfs_dirent_t *de = (nxfs_dirent_t *)(buf + pos);
    if (prev >= 0) ((nxfs_dirent_t *)(buf + prev))->record_len += de->record_len;
    else de->inode = 0;
}

/* ============ Directories ============ */

/* Block @n of a directory, or 0 after the last one. Goes by the blocks it has,
 * not its size, so a damaged size cannot cost time. */
static uint64_t nxfs_dir_block(const nxfs_file_t *dir, uint64_t n) { return nxfs_map(dir, n); }

/* Bring a directory node up to date with the disk: it may have grown through
 * another node of the same directory */
static int nxfs_dir_refresh(vfs_node_t *dir) {
    nxfs_mount_t *nxfs = nxfs_of(dir);
    if (!nxfs) return VFS_ERR_INVALID;
    if (dir->type != VFS_DIRECTORY) return VFS_ERR_NOT_DIR;
    nxfs_file_t fresh;
    int rc = nxfs_open_file(nxfs, dir->inode, &fresh);
    if (rc != VFS_OK) return rc;
    if (!(fresh.inode.flags & NXFS_INODE_DIR)) {
        nxfs_chain_put(fresh.more);
        return VFS_ERR_NOT_DIR;
    }
    nxfs_file_take((nxfs_file_t *)dir->private_data, &fresh);
    dir->size = ((nxfs_file_t *)dir->private_data)->inode.size;
    return VFS_OK;
}

/*
 * Find @name: the block (left in @buf), and the position of its record and of
 * the one before it. VFS_ERR_NOT_FOUND when there is none.
 *
 * Letter case does not matter, but the exact spelling comes first: a volume
 * from before 2026-12-25 can hold two names that differ in case only, and both
 * files must stay reachable. Otherwise the first name in the directory counts.
 */
static int nxfs_dir_find(vfs_node_t *dir, const char *name, uint8_t *buf, uint64_t *block, int *pos, int *prev) {
    int rc = nxfs_dir_refresh(dir);
    if (rc != VFS_OK) return rc;
    nxfs_mount_t *nxfs = nxfs_of(dir);
    uint32_t name_len = (uint32_t)nxfs_strlen(name);
    if (name_len == 0 || name_len > NXFS_NAME_MAX) return VFS_ERR_NOT_FOUND;
    
    uint64_t other = 0;                     /* block with another spelling */
    int other_pos = -1, other_prev = -1;
    for (uint64_t n = 0; (*block = nxfs_dir_block((nxfs_file_t *)dir->private_data, n)) != 0; n++) {
        if (nxfs_load(nxfs, *block, buf) != VFS_OK) {
            serial_puts("[NXFS] ERROR: cannot read a directory block\n");
            return VFS_ERR_IO;
        }
        *pos = nxfs_buf_find(buf, name, name_len, 0, prev);
        if (*pos >= 0) return VFS_OK;
        if (other) continue;
        other_pos = nxfs_buf_find(buf, name, name_len, 1, &other_prev);
        if (other_pos >= 0) other = *block;
    }
    if (!other) return VFS_ERR_NOT_FOUND;
    if (nxfs_load(nxfs, other, buf) != VFS_OK) {
        serial_puts("[NXFS] ERROR: cannot read a directory block\n");
        return VFS_ERR_IO;
    }
    *block = other;
    *pos = other_pos;
    *prev = other_prev;
    return VFS_OK;
}

/* 1 = has entries besides . and .., 0 = empty, < 0 = VFS_ERR_* */
static int nxfs_dir_in_use(nxfs_mount_t *nxfs, const nxfs_file_t *dir, uint8_t *buf) {
    uint64_t block;
    for (uint64_t n = 0; (block = nxfs_dir_block(dir, n)) != 0; n++) {
        if (nxfs_load(nxfs, block, buf) != VFS_OK) return VFS_ERR_IO;
        uint32_t len;
        for (uint32_t pos = 0; (len = nxfs_record(buf, pos)) != 0; pos += len) {
            const nxfs_dirent_t *de = (const nxfs_dirent_t *)(buf + pos);
            uint32_t l = nxfs_record_name(de);
            const char *c = (const char *)buf + pos + NXFS_DIRENT_HEAD;
            if (de->inode == 0 || (l == 1 && c[0] == '.') || (l == 2 && c[0] == '.' && c[1] == '.')) continue;
            return 1;
        }
    }
    return 0;
}

/*
 * Give inode @n a name in @dir. What the name leads to is on the media first.
 * @uncertain is set when the last write failed: the name may be on the disk
 * all the same, so the caller must not free the inode.
 */
static int nxfs_dir_add(vfs_node_t *dir, const char *name, uint64_t n, int is_dir, int *uncertain) {
    nxfs_mount_t *nxfs = nxfs_of(dir);
    nxfs_file_t *now = (nxfs_file_t *)dir->private_data;
    uint32_t name_len = (uint32_t)nxfs_strlen(name);
    *uncertain = 0;
    
    int rc = nxfs_dir_refresh(dir);
    if (rc == VFS_OK) rc = nxfs_barrier(nxfs);
    if (rc != VFS_OK) return rc;
    uint8_t *buf = nxfs_buffer();
    if (!buf) return VFS_ERR_NO_MEM;
    
    uint64_t block, last = 0, i;
    for (i = 0; (block = nxfs_dir_block(now, i)) != 0; i++) {
        last = block;
        rc = nxfs_load(nxfs, block, buf);
        if (rc != VFS_OK) {
            serial_puts("[NXFS] ERROR: cannot read a directory block\n");
            kfree(buf);
            return rc;
        }
        if (!nxfs_buf_insert(buf, n, is_dir, name, name_len)) continue;
        rc = nxfs_store(nxfs, block, buf);
        kfree(buf);
        if (rc != VFS_OK) {
            serial_puts("[NXFS] ERROR: cannot write a directory block\n");
            *uncertain = 1;
        }
        return rc;
    }
    
    /* Every block is full: add one */
    rc = nxfs_alloc_block(nxfs, last ? last + 1 : 0, nxfs_chunk(now), &block);
    if (rc != VFS_OK) {
        kfree(buf);
        return rc;
    }
    nxfs_file_t grown;
    nxfs_file_copy(&grown, now);
    nxfs_memset(buf, 0, NXFS_BLOCK_SIZE);
    nxfs_buf_set(buf, 0, NXFS_BLOCK_SIZE, n, is_dir, name, name_len);
    rc = nxfs_store(nxfs, block, buf);
    kfree(buf);
    if (rc == VFS_OK) rc = nxfs_add_extent(nxfs, &grown, i, block);
    if (rc != VFS_OK) {
        nxfs_free_blocks(nxfs, block, 1);
        nxfs_drop_file(nxfs, &grown);
        return rc == VFS_ERR_FBIG ? VFS_ERR_NO_SPACE : rc;
    }
    grown.inode.size = (i + 1) * NXFS_BLOCK_SIZE;
    rc = nxfs_save(nxfs, dir->inode, &grown, 1);
    if (rc == VFS_OK) {
        if (nxfs_replaced(now, &grown) && nxfs_barrier(nxfs) == VFS_OK) nxfs_free_replaced(nxfs, now, &grown);
        nxfs_file_take(now, &grown);
        dir->size = now->inode.size;
    } else {
        *uncertain = 1;
    }
    nxfs_chain_put(grown.more);
    return rc;
}

static int nxfs_vfs_readdir(vfs_node_t *dir, vfs_dirent_t *entries,
                            uint32_t count, uint32_t *read) {
    if (!entries || !read) return VFS_ERR_INVALID;
    *read = 0;
    int rc = nxfs_dir_refresh(dir);
    if (rc != VFS_OK) return rc;
    nxfs_mount_t *nxfs = nxfs_of(dir);
    nxfs_inode_t *inode = (nxfs_inode_t *)kmalloc(sizeof(nxfs_inode_t));
    uint8_t *buf = nxfs_buffer();
    if (!buf || !inode) {
        kfree(inode);
        kfree(buf);
        return VFS_ERR_NO_MEM;
    }
    
    uint64_t block;
    for (uint64_t n = 0; *read < count && (block = nxfs_dir_block((nxfs_file_t *)dir->private_data, n)) != 0; n++) {
        rc = nxfs_load(nxfs, block, buf);
        if (rc != VFS_OK) {
            serial_puts("[NXFS] ERROR: readdir: cannot read a directory block\n");
            break;
        }
        uint32_t len;
        for (uint32_t pos = 0; *read < count && (len = nxfs_record(buf, pos)) != 0; pos += len) {
            const nxfs_dirent_t *de = (const nxfs_dirent_t *)(buf + pos);
            uint32_t name_len = nxfs_record_name(de);
            if (de->inode == 0 || name_len == 0) continue;
            vfs_dirent_t *e = &entries[(*read)++];
            nxfs_memcpy(e->name, buf + pos + NXFS_DIRENT_HEAD, name_len);
            e->name[name_len] = '\0';
            e->type = de->file_type == 2 ? VFS_DIRECTORY : VFS_FILE;
            e->inode = de->inode;
            /* A damaged file is listed, with size 0 */
            e->size = nxfs_read_inode(nxfs, de->inode, inode) == VFS_OK ? inode->size : 0;
        }
    }
    kfree(inode);
    kfree(buf);
    return rc;
}

/* Copy what the inode says into the node */
static void nxfs_fill_node(vfs_node_t *node, const nxfs_inode_t *inode) {
    node->size = inode->size;
    node->permissions = inode->permissions;
    node->uid = inode->uid;
    node->gid = inode->gid;
    node->created = inode->created;
    node->modified = inode->modified;
    node->accessed = inode->accessed;
}

static vfs_node_t *nxfs_vfs_finddir(vfs_node_t *dir, const char *name) {
    if (!name || !nxfs_of(dir)) return NULL;
    uint8_t *buf = nxfs_buffer();
    if (!buf) return NULL;
    
    uint64_t block, n = 0;
    int pos, prev;
    if (nxfs_dir_find(dir, name, buf, &block, &pos, &prev) == VFS_OK) n = ((nxfs_dirent_t *)(buf + pos))->inode;
    kfree(buf);
    if (n == 0) return NULL;
    
    nxfs_file_t *file = (nxfs_file_t *)kmalloc(sizeof(nxfs_file_t));
    vfs_node_t *node = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    if (!file || !node || nxfs_open_file(nxfs_of(dir), n, file) != VFS_OK) {
        kfree(file);
        kfree(node);
        return NULL;
    }
    nxfs_strcpy(node->name, name, VFS_NAME_MAX + 1);
    node->type = file->inode.flags & NXFS_INODE_DIR ? VFS_DIRECTORY : VFS_FILE;
    node->inode = n;
    node->mount = dir->mount;
    node->parent = dir;
    node->ops = &nxfs_ops;
    node->flags = VFS_NODE_TRANSIENT;   /* freed by vfs_node_put, the file by release */
    node->private_data = file;
    nxfs_fill_node(node, &file->inode);
    return node;
}

/* ============ Moves ============ */

/* Point the .. of directory @n to its parent */
static int nxfs_set_parent(nxfs_mount_t *nxfs, uint64_t n, uint64_t parent) {
    nxfs_file_t file;
    int rc = nxfs_open_file(nxfs, n, &file);
    if (rc != VFS_OK) return rc;
    uint64_t block = nxfs_dir_block(&file, 0);
    nxfs_chain_put(file.more);
    if (!(file.inode.flags & NXFS_INODE_DIR)) return VFS_ERR_NOT_DIR;
    
    uint8_t *buf = nxfs_buffer();
    if (!buf) return VFS_ERR_NO_MEM;
    rc = block ? nxfs_load(nxfs, block, buf) : VFS_ERR_IO;
    int pos = rc == VFS_OK ? nxfs_buf_find(buf, "..", 2, 0, NULL) : -1;
    if (pos >= 0 && ((nxfs_dirent_t *)(buf + pos))->inode != parent) {
        ((nxfs_dirent_t *)(buf + pos))->inode = parent;
        rc = nxfs_store(nxfs, block, buf);
    }
    kfree(buf);
    return rc;
}

/*
 * Count the names of inode @n in directory @dir, or VFS_ERR_*. The first one
 * that is not @keep (may be NULL) is left in @buf, with the positions of its
 * record and of the one before it.
 */
static int nxfs_dir_names(nxfs_mount_t *nxfs, uint64_t dir, uint64_t n, const char *keep,
                          uint8_t *buf, uint64_t *block, int *pos, int *prev) {
    nxfs_file_t file;
    int rc = nxfs_open_file(nxfs, dir, &file);
    if (rc != VFS_OK) return rc;
    if (!(file.inode.flags & NXFS_INODE_DIR)) rc = VFS_ERR_NOT_DIR;
    uint8_t *look = nxfs_buffer();
    if (rc == VFS_OK && !look) rc = VFS_ERR_NO_MEM;
    
    uint32_t keep_len = keep ? (uint32_t)nxfs_strlen(keep) : 0;
    int count = 0;
    uint64_t at, found = 0;
    for (uint64_t i = 0; rc == VFS_OK && (at = nxfs_dir_block(&file, i)) != 0; i++) {
        rc = nxfs_load(nxfs, at, look);
        int before = -1;
        uint32_t len;
        for (uint32_t p = 0; rc == VFS_OK && (len = nxfs_record(look, p)) != 0; before = (int)p, p += len) {
            const nxfs_dirent_t *de = (const nxfs_dirent_t *)(look + p);
            uint32_t l = nxfs_record_name(de);
            const char *c = (const char *)look + p + NXFS_DIRENT_HEAD;
            if (de->inode != n || (l == 1 && c[0] == '.') || (l == 2 && c[0] == '.' && c[1] == '.')) continue;
            count++;
            uint32_t same = 0;
            while (same < l && same < keep_len && c[same] == keep[same]) same++;
            if (found || (keep && same == l && l == keep_len)) continue;
            found = at;
            nxfs_memcpy(buf, look, NXFS_BLOCK_SIZE);
            *block = at;
            *pos = (int)p;
            *prev = before;
        }
    }
    kfree(look);
    nxfs_chain_put(file.more);
    if (rc != VFS_OK) serial_puts("[NXFS] ERROR: cannot read a directory of an unfinished move\n");
    return rc == VFS_OK ? count : rc;
}

/* Note a move, or that there is none. Version 1 has no place on the disk. */
static int nxfs_note_move(nxfs_mount_t *nxfs, uint64_t n, uint64_t from, uint64_t to) {
    nxfs_memset(&nxfs->move, 0, sizeof(nxfs->move));
    if (n) {
        nxfs->move.inode = n;
        nxfs->move.from = from;
        nxfs->move.to = to;
        nxfs->move.checksum = nxfs_checksum(&nxfs->move, __builtin_offsetof(nxfs_move_t, checksum));
    }
    return nxfs->superblock.version >= 2 ? nxfs_update_superblock(nxfs) : VFS_OK;
}

/*
 * End the noted move, if there is one: with two names, the one in the old
 * directory goes (within one directory, the one that is not @keep). Ends a
 * rename, and at mount one that a power cut stopped. Safe to stop and repeat:
 * the note is cleared last. While it stands no name may be added or removed;
 * two names of one file would let a delete free the file under the other.
 */
static int nxfs_settle(nxfs_mount_t *nxfs, const char *keep) {
    nxfs_move_t m = nxfs->move;
    if (m.inode == 0) return VFS_OK;
    uint8_t *buf = nxfs_buffer();
    if (!buf) return VFS_ERR_NO_MEM;
    
    uint64_t block = 0;
    int pos = 0, prev = -1, rc = VFS_OK;
    int there = m.from == m.to ? 0 : nxfs_dir_names(nxfs, m.to, m.inode, NULL, buf, &block, &pos, &prev);
    int here = there < 0 ? there : nxfs_dir_names(nxfs, m.from, m.inode, keep, buf, &block, &pos, &prev);
    if (here < 0) rc = here;
    
    /* No name at all: it was deleted after the move, before the note was cleared */
    if (rc == VFS_OK && m.from != m.to && here + there > 0 && ((nxfs_dirent_t *)(buf + pos))->file_type == 2) {
        rc = nxfs_set_parent(nxfs, m.inode, there ? m.to : m.from);
    }
    if (rc == VFS_OK && here > 0 && here + there > 1) {
        nxfs_buf_remove(buf, pos, prev);
        rc = nxfs_store(nxfs, block, buf);
    }
    kfree(buf);
    if (rc == VFS_OK) rc = nxfs_barrier(nxfs);
    if (rc == VFS_OK) rc = nxfs_note_move(nxfs, 0, 0, 0);
    if (rc != VFS_OK) {
        nxfs->move = m;
        serial_puts("[NXFS] ERROR: a move is not finished; it is tried again before the next change\n");
    }
    return rc;
}

/* ============ File Creation/Deletion ============ */

/* Is there a file or directory @name? 1, 0, or VFS_ERR_* */
static int nxfs_exists(vfs_node_t *dir, const char *name) {
    uint8_t *buf = nxfs_buffer();
    if (!buf) return VFS_ERR_NO_MEM;
    uint64_t block;
    int pos, prev;
    int rc = nxfs_dir_find(dir, name, buf, &block, &pos, &prev);
    kfree(buf);
    return rc == VFS_OK ? 1 : rc == VFS_ERR_NOT_FOUND ? 0 : rc;
}

/**
 * nxfs_vfs_create - Create a file or directory
 */
static int nxfs_vfs_create(vfs_node_t *parent, const char *name, vfs_type_t type, uint32_t perms) {
    nxfs_mount_t *nxfs = nxfs_of(parent);
    if (!nxfs || !name) return VFS_ERR_INVALID;
    if (parent->type != VFS_DIRECTORY) return VFS_ERR_NOT_DIR;
    if (nxfs->flags & NXFS_MOUNT_RDONLY) return VFS_ERR_READ_ONLY;
    if (name[0] == '\0' || nxfs_strlen(name) > NXFS_NAME_MAX) return VFS_ERR_INVALID;
    int is_dir = type == VFS_DIRECTORY;
    
    int rc = nxfs_settle(nxfs, NULL);
    if (rc == VFS_OK) rc = nxfs_exists(parent, name);
    if (rc != 0) return rc > 0 ? VFS_ERR_EXIST : rc;
    
    uint64_t n = 0, block = 0;
    rc = nxfs_alloc_inode(nxfs, &n);
    if (rc != VFS_OK) return rc;
    
    nxfs_inode_t *inode = (nxfs_inode_t *)kzalloc(sizeof(nxfs_inode_t));
    int uncertain = 0;
    if (!inode) rc = VFS_ERR_NO_MEM;
    if (rc == VFS_OK) {
        inode->flags = is_dir ? NXFS_INODE_DIR : NXFS_INODE_FILE;
        inode->permissions = perms;
        inode->link_count = is_dir ? 2 : 1;     /* . and .. */
    }
    if (rc == VFS_OK && is_dir) {
        uint8_t *buf = nxfs_buffer();
        rc = buf ? nxfs_alloc_block(nxfs, 0, 1, &block) : VFS_ERR_NO_MEM;
        if (rc == VFS_OK) {
            inode->size = NXFS_BLOCK_SIZE;
            inode->blocks = 1;
            inode->extents[0].start_block = block;
            inode->extents[0].block_count = 1;
            nxfs_memset(buf, 0, NXFS_BLOCK_SIZE);
            nxfs_buf_set(buf, 0, 32, n, 1, ".", 1);
            nxfs_buf_set(buf, 32, NXFS_BLOCK_SIZE - 32, parent->inode, 1, "..", 2);
        }
        if (rc == VFS_OK) rc = nxfs_store(nxfs, block, buf);
        kfree(buf);
    }
    if (rc == VFS_OK) rc = nxfs_write_inode(nxfs, n, inode);
    if (rc == VFS_OK) rc = nxfs_dir_add(parent, name, n, is_dir, &uncertain);
    kfree(inode);
    
    if (rc != VFS_OK) {
        if (rc == VFS_ERR_IO) serial_puts("[NXFS] ERROR: create failed (disk I/O error)\n");
        if (!uncertain) {
            if (block) nxfs_free_blocks(nxfs, block, 1);
            nxfs_free_inode(nxfs, n);
        }
        return rc;
    }
    return nxfs_update_superblock(nxfs);
}

/**
 * nxfs_vfs_unlink - Delete a file or an empty directory
 */
static int nxfs_vfs_unlink(vfs_node_t *parent, const char *name) {
    nxfs_mount_t *nxfs = nxfs_of(parent);
    if (!nxfs || !name) return VFS_ERR_INVALID;
    if (nxfs->flags & NXFS_MOUNT_RDONLY) return VFS_ERR_READ_ONLY;
    
    int rc = nxfs_settle(nxfs, NULL);
    if (rc != VFS_OK) return rc;
    
    nxfs_file_t file;
    file.more = NULL;
    uint8_t *buf = nxfs_buffer();
    uint8_t *content = nxfs_buffer();
    uint64_t block, n = 0;
    int pos, prev;
    rc = buf && content ? nxfs_dir_find(parent, name, buf, &block, &pos, &prev) : VFS_ERR_NO_MEM;
    if (rc == VFS_OK) {
        n = ((nxfs_dirent_t *)(buf + pos))->inode;
        rc = nxfs_open_file(nxfs, n, &file);
    }
    if (rc == VFS_OK && (file.inode.flags & NXFS_INODE_DIR)) {
        int in_use = nxfs_dir_in_use(nxfs, &file, content);
        if (in_use) rc = in_use > 0 ? VFS_ERR_NOT_EMPTY : in_use;
    }
    if (rc == VFS_OK) {
        /* The name goes first, and is gone from the media before what it led
         * to can be used for something else */
        nxfs_buf_remove(buf, pos, prev);
        rc = nxfs_store(nxfs, block, buf);
        if (rc == VFS_OK) rc = nxfs_barrier(nxfs);
        if (rc != VFS_OK) serial_puts("[NXFS] ERROR: unlink: cannot write the parent directory\n");
    }
    if (rc == VFS_OK) {
        /* The file is gone; go on after an error, and report it */
        static const nxfs_file_t nothing;
        rc = nxfs_free_from(nxfs, &file, 0);
        if (nxfs_free_replaced(nxfs, &file, &nothing) != VFS_OK) rc = VFS_ERR_IO;
        if (nxfs_free_inode(nxfs, n) != VFS_OK) rc = VFS_ERR_IO;
        if (nxfs_update_superblock(nxfs) != VFS_OK) rc = VFS_ERR_IO;
    }
    kfree(content);
    kfree(buf);
    nxfs_chain_put(file.more);
    return rc;
}

/**
 * nxfs_vfs_stat - Get file information
 */
static int nxfs_vfs_stat(vfs_node_t *node) {
    if (!node || !node->private_data) return VFS_ERR_INVALID;
    nxfs_fill_node(node, &((nxfs_file_t *)node->private_data)->inode);
    return VFS_OK;
}

/* Is directory @dir the directory @n, or somewhere below it? 1, 0 or
 * VFS_ERR_*. Follows the .. entries on the disk: a node from vfs_resolve does
 * not know its parent. */
static int nxfs_is_within(nxfs_mount_t *nxfs, uint64_t dir, uint64_t n) {
    nxfs_file_t file;
    uint8_t *buf = nxfs_buffer();
    int rc = buf ? 0 : VFS_ERR_NO_MEM;
    
    /* A damaged volume can have a loop; no path is longer than the inodes */
    for (uint64_t steps = 0; rc == 0 && dir != nxfs->superblock.root_inode; steps++) {
        if (dir == n) { rc = 1; break; }
        rc = steps < nxfs->superblock.total_inodes ? nxfs_open_file(nxfs, dir, &file) : VFS_ERR_IO;
        uint64_t block = rc == VFS_OK ? nxfs_dir_block(&file, 0) : 0;
        if (rc == VFS_OK) nxfs_chain_put(file.more);
        if (rc == VFS_OK) rc = block ? nxfs_load(nxfs, block, buf) : VFS_ERR_IO;
        int pos = rc == VFS_OK ? nxfs_buf_find(buf, "..", 2, 0, NULL) : -1;
        if (rc == VFS_OK && pos < 0) rc = VFS_ERR_IO;
        if (rc == VFS_OK) dir = ((nxfs_dirent_t *)(buf + pos))->inode;
        else serial_puts("[NXFS] ERROR: cannot follow a folder's .. entries\n");
    }
    if (rc == 0 && dir == n) rc = 1;
    kfree(buf);
    return rc;
}

/**
 * nxfs_vfs_rename - Move or rename a file/directory
 *
 * One write when both names fit the same directory block, so a power cut
 * leaves one of them. Otherwise the move is noted first, and the new name is
 * on the media before the old one goes; after a power cut in between, the next
 * mount removes the old one. (Version 1 has no note: both names stay.)
 *
 * A name that is there already is refused, unless it is the file's own: that
 * changes the letter case. Both spellings are equally long, so this is always
 * the case of one write.
 */
static int nxfs_vfs_rename(vfs_node_t *old_parent, const char *old_name,
                           vfs_node_t *new_parent, const char *new_name) {
    nxfs_mount_t *nxfs = nxfs_of(old_parent);
    if (!nxfs || !old_name || !new_name || nxfs_of(new_parent) != nxfs) return VFS_ERR_INVALID;
    if (new_parent->type != VFS_DIRECTORY) return VFS_ERR_NOT_DIR;
    if (nxfs->flags & NXFS_MOUNT_RDONLY) return VFS_ERR_READ_ONLY;
    if (new_name[0] == '\0' || nxfs_strlen(new_name) > NXFS_NAME_MAX) return VFS_ERR_INVALID;
    
    uint8_t *buf = nxfs_buffer();
    if (!buf) return VFS_ERR_NO_MEM;
    uint64_t block, taken = 0;
    int pos, prev, uncertain, taken_pos = -1;
    int rc = nxfs_settle(nxfs, NULL);
    if (rc == VFS_OK) {
        rc = nxfs_dir_find(new_parent, new_name, buf, &taken, &taken_pos, &prev);
        if (rc == VFS_ERR_NOT_FOUND) {
            taken = 0;
            rc = VFS_OK;
        }
    }
    if (rc == VFS_OK) rc = nxfs_dir_find(old_parent, old_name, buf, &block, &pos, &prev);
    /* The same record, not only the same inode: a damaged volume can have two */
    if (rc == VFS_OK && taken && (taken != block || taken_pos != pos)) rc = VFS_ERR_EXIST;
    if (rc != VFS_OK) {
        kfree(buf);
        return rc;
    }
    uint64_t n = ((nxfs_dirent_t *)(buf + pos))->inode;
    int is_dir = ((nxfs_dirent_t *)(buf + pos))->file_type == 2;
    
    /* A directory cannot go into itself: nothing would lead to it any more */
    int inside = is_dir ? nxfs_is_within(nxfs, new_parent->inode, n) : 0;
    /* A damaged directory stays where it is: a move of it could not be ended.
     * Its .. is right already, so this only reads. */
    if (is_dir && !inside) inside = nxfs_set_parent(nxfs, n, old_parent->inode);
    if (inside) {
        kfree(buf);
        return inside > 0 ? VFS_ERR_INVALID : inside;
    }
    
    if (old_parent->inode == new_parent->inode) {
        nxfs_buf_remove(buf, pos, prev);
        if (nxfs_buf_insert(buf, n, is_dir, new_name, (uint32_t)nxfs_strlen(new_name))) {
            rc = nxfs_store(nxfs, block, buf);
            if (rc != VFS_OK) serial_puts("[NXFS] ERROR: rename: cannot write the directory\n");
            kfree(buf);
            return rc;
        }
    }
    
    kfree(buf);
    
    /* nxfs_dir_add puts the note on the media before it writes the name */
    const char *keep = old_parent->inode == new_parent->inode ? new_name : NULL;
    rc = nxfs_note_move(nxfs, n, old_parent->inode, new_parent->inode);
    if (rc == VFS_OK) rc = nxfs_dir_add(new_parent, new_name, n, is_dir, &uncertain);
    if (rc == VFS_OK) rc = nxfs_barrier(nxfs);
    if (rc == VFS_OK) rc = nxfs_settle(nxfs, keep);
    if (rc != VFS_OK) {
        /* Try once more: a new name that did reach the disk is the file's
         * name now, and then the move worked. */
        if (nxfs_settle(nxfs, keep) == VFS_OK && nxfs_exists(new_parent, new_name) == 1) rc = VFS_OK;
        else serial_puts("[NXFS] ERROR: rename failed\n");
    }
    return rc;
}

/* Write a changed copy of the node's inode, then take it over */
static int nxfs_set_attributes(vfs_node_t *node, uint32_t permissions, uint32_t uid, uint32_t gid) {
    nxfs_mount_t *nxfs = nxfs_of(node);
    if (nxfs->flags & NXFS_MOUNT_RDONLY) return VFS_ERR_READ_ONLY;
    /* From the disk: the node may be older than the last write to the file */
    nxfs_file_t file;
    int rc = nxfs_open_file(nxfs, node->inode, &file);
    if (rc != VFS_OK) return rc;
    file.inode.permissions = permissions;
    file.inode.uid = uid;
    file.inode.gid = gid;
    rc = nxfs_write_inode(nxfs, node->inode, &file.inode);
    if (rc == VFS_OK) {
        nxfs_fill_node(node, &file.inode);
        nxfs_file_take((nxfs_file_t *)node->private_data, &file);
    }
    nxfs_chain_put(file.more);
    return rc;
}

/**
 * nxfs_vfs_chmod - Change file permissions
 */
static int nxfs_vfs_chmod(vfs_node_t *node, uint32_t mode) {
    if (!nxfs_of(node)) return VFS_ERR_INVALID;
    return nxfs_set_attributes(node, mode & 0777, node->uid, node->gid);
}

/**
 * nxfs_vfs_chown - Change file owner
 */
static int nxfs_vfs_chown(vfs_node_t *node, uint32_t uid, uint32_t gid) {
    if (!nxfs_of(node)) return VFS_ERR_INVALID;
    return nxfs_set_attributes(node, node->permissions, uid, gid);
}

static vfs_operations_t nxfs_ops = {
    .open = nxfs_vfs_open,
    .close = nxfs_vfs_close,
    .read = nxfs_vfs_read,
    .write = nxfs_vfs_write,
    .readdir = nxfs_vfs_readdir,
    .finddir = nxfs_vfs_finddir,
    .create = nxfs_vfs_create,
    .unlink = nxfs_vfs_unlink,
    .rename = nxfs_vfs_rename,
    .truncate = nxfs_vfs_truncate,
    .stat = nxfs_vfs_stat,
    .chmod = nxfs_vfs_chmod,
    .chown = nxfs_vfs_chown,
    .refresh = nxfs_vfs_refresh,
    .release = nxfs_vfs_release,
};

/* ============ NXFS Mount/Unmount ============ */

static uint64_t nxfs_blocks_for(uint64_t items, uint64_t per_block) {
    return items / per_block + (items % per_block != 0);
}

/* NULL when the superblock describes a volume this driver can use, else why not */
static const char *nxfs_check_superblock(const nxfs_superblock_t *sb, uint64_t device_blocks) {
    if (sb->magic != NXFS_MAGIC) return "not an NXFS volume";
    if (sb->checksum != nxfs_checksum(sb, NXFS_SUPERBLOCK_SUMMED)) return "damaged superblock (checksum)";
    if (sb->version < NXFS_VERSION_OLDEST || sb->version > NXFS_VERSION) return "made by another version of NXFS";
    if (sb->block_size != NXFS_BLOCK_SIZE) return "unsupported block size";
    if (sb->encryption_mode != NXFS_ENCRYPT_NONE) return "encrypted volumes are not supported";
    if (device_blocks && sb->total_blocks > device_blocks) return "larger than its disk or partition";
    
    /* Superblock, block bitmap, inode bitmap, inode table and data, in this order */
    uint64_t t = sb->total_blocks;
    if (t == 0 || t >> 52 || sb->total_inodes < 2 || sb->total_inodes >> 32 ||
        sb->block_bitmap_block < 1 || sb->block_bitmap_block >= t ||
        sb->inode_bitmap_block >= t || sb->inode_table_block >= t ||
        sb->block_bitmap_block + nxfs_blocks_for(t, NXFS_BITS) > sb->inode_bitmap_block ||
        sb->inode_bitmap_block + nxfs_blocks_for(sb->total_inodes, NXFS_BITS) > sb->inode_table_block ||
        sb->inode_table_block + nxfs_blocks_for(sb->total_inodes, NXFS_INODES_PER_BLOCK) >= t ||
        sb->root_inode == 0 || sb->root_inode >= sb->total_inodes) return "damaged superblock (layout)";
    
    const nxfs_move_t *m = &sb->move;
    if (sb->version >= 2 && (m->inode | m->from | m->to | m->checksum) != 0 &&
        (m->checksum != nxfs_checksum(m, __builtin_offsetof(nxfs_move_t, checksum)) ||
         m->inode == 0 || m->inode >= sb->total_inodes || m->from == 0 || m->from >= sb->total_inodes ||
         m->to == 0 || m->to >= sb->total_inodes)) return "damaged superblock (move note)";
    return NULL;
}

/* Clear bits among the first @bits of a bitmap; < 0 on a disk error */
static int64_t nxfs_count_free(nxfs_mount_t *nxfs, uint64_t bitmap, uint64_t bits) {
    uint8_t *buf = nxfs_buffer();
    if (!buf) return VFS_ERR_NO_MEM;
    int64_t n = 0;
    for (uint64_t i = 0; i < bits; ) {
        uint32_t bit = (uint32_t)(i % NXFS_BITS);
        if (bit == 0 && nxfs_read_block(nxfs->device, bitmap + i / NXFS_BITS, buf) != 0) {
            n = VFS_ERR_IO;
            break;
        }
        uint8_t byte = buf[bit / 8];
        if (bit % 8 == 0 && bits - i >= 8 && (byte == 0 || byte == 0xFF)) {
            if (byte == 0) n += 8;
            i += 8;
        } else {
            if (!(byte & (1u << (bit % 8)))) n++;
            i++;
        }
    }
    kfree(buf);
    return n;
}

int nxfs_mount(vfs_mount_t *mount) {
    serial_puts("[NXFS] Mounting filesystem...\n");
    
    if (!mount) return VFS_ERR_INVALID;
    if (!block_ops) {
        serial_puts("[NXFS] ERROR: No block device operations\n");
        return VFS_ERR_IO;
    }
    
    nxfs_mount_t *nxfs = (nxfs_mount_t *)kzalloc(sizeof(nxfs_mount_t));
    nxfs_file_t *root_file = (nxfs_file_t *)kzalloc(sizeof(nxfs_file_t));
    vfs_node_t *root = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    int rc = nxfs && root_file && root ? VFS_OK : VFS_ERR_NO_MEM;
    
    if (rc == VFS_OK) {
        nxfs->device = mount->device;
        nxfs->flags = mount->flags & NXFS_MOUNT_RDONLY;
        if (nxfs_read_block(mount->device, 0, &nxfs->superblock) != 0) rc = VFS_ERR_IO;
    }
    if (rc == VFS_OK) {
        uint64_t device_blocks = block_ops->get_block_count ? block_ops->get_block_count(mount->device) : 0;
        const char *why = nxfs_check_superblock(&nxfs->superblock, device_blocks);
        if (why) {
            serial_puts("[NXFS] ERROR: cannot mount: ");
            serial_puts(why);
            serial_puts("\n");
            rc = VFS_ERR_INVALID;
        }
    }
    if (rc == VFS_OK) {
        nxfs_superblock_t *sb = &nxfs->superblock;
        nxfs->data_start = sb->inode_table_block + nxfs_blocks_for(sb->total_inodes, NXFS_INODES_PER_BLOCK);
        nxfs->first_free = nxfs->data_start;
        /* A power cut can leave the counts on the disk behind the bitmaps */
        int64_t blocks = nxfs_count_free(nxfs, sb->block_bitmap_block, sb->total_blocks);
        int64_t inodes = nxfs_count_free(nxfs, sb->inode_bitmap_block, sb->total_inodes);
        if (blocks < 0 || inodes < 0) {
            rc = VFS_ERR_IO;
        } else {
            sb->free_blocks = (uint64_t)blocks;
            sb->free_inodes = (uint64_t)inodes;
        }
    }
    if (rc == VFS_OK) rc = nxfs_open_file(nxfs, nxfs->superblock.root_inode, root_file);
    if (rc == VFS_OK && !(root_file->inode.flags & NXFS_INODE_DIR)) rc = VFS_ERR_NOT_DIR;
    if (rc != VFS_OK) {
        serial_puts("[NXFS] ERROR: mount failed\n");
        kfree(root);
        if (root_file) nxfs_chain_put(root_file->more);
        kfree(root_file);
        kfree(nxfs);
        return rc;
    }
    
    if (nxfs->superblock.version >= 2 && nxfs->superblock.move.inode != 0) {
        nxfs->move = nxfs->superblock.move;
        if (nxfs->flags & NXFS_MOUNT_RDONLY) {
            serial_puts("[NXFS] A move was cut off; not finished on a read-only mount, a file can have two names\n");
        } else if (nxfs_settle(nxfs, NULL) == VFS_OK) {
            serial_puts("[NXFS] Finished a move that was cut off\n");
        }   /* else the volume can be read; names change only once it is settled */
    }
    
    nxfs_strcpy(root->name, "/", VFS_NAME_MAX);
    root->type = VFS_DIRECTORY;
    root->inode = nxfs->superblock.root_inode;
    root->mount = mount;
    root->ops = &nxfs_ops;
    root->private_data = root_file;
    nxfs_fill_node(root, &root_file->inode);
    
    nxfs->root = root;
    mount->root = root;
    mount->private_data = nxfs;
    
    serial_puts("[NXFS] Mounted successfully\n");
    return VFS_OK;
}

int nxfs_unmount(vfs_mount_t *mount) {
    if (!mount) return VFS_ERR_INVALID;
    /* The volume goes away even when this fails; the error is logged and returned */
    int rc = nxfs_sync(mount);
    nxfs_mount_t *nxfs = (nxfs_mount_t *)mount->private_data;
    if (nxfs && nxfs->root && nxfs->root->private_data) {
        nxfs_file_t *root = (nxfs_file_t *)nxfs->root->private_data;
        nxfs_chain_put(root->more);
        root->more = NULL;
    }
    kfree(nxfs);
    /* The root node stays allocated: an open handle may be the root itself.
     * Without private_data every call on such a handle is refused. */
    mount->private_data = NULL;
    mount->root = NULL;
    return rc;
}

/*
 * nxfs_sync - Put everything written to this volume on the media.
 *
 * Bitmaps, inodes, directories and data are written through when they
 * change; only the superblock's free counts live in memory. Write the
 * superblock, then flush the drive's write cache. Both steps run even if
 * the first fails; any failure returns VFS_ERR_IO.
 */
int nxfs_sync(vfs_mount_t *mount) {
    if (!mount || !mount->private_data) {
        serial_puts("[NXFS] sync: volume not mounted\n");
        return VFS_ERR_INVALID;
    }
    nxfs_mount_t *nxfs = (nxfs_mount_t *)mount->private_data;
    int rc = VFS_OK;

    if (nxfs->flags & NXFS_MOUNT_RDONLY) return VFS_OK;

    if (nxfs_update_superblock(nxfs) != 0) {
        serial_puts("[NXFS] sync: superblock write FAILED\n");
        rc = VFS_ERR_IO;
    }
    if (!block_ops || !block_ops->flush) {
        serial_puts("[NXFS] sync: block device has no cache flush; data is written through\n");
    } else if (block_ops->flush(nxfs->device) != 0) {
        serial_puts("[NXFS] sync: disk cache flush FAILED\n");
        rc = VFS_ERR_IO;
    }
    return rc;
}

static int nxfs_statfs(vfs_mount_t *mount, vfs_statfs_t *out) {
    if (!mount || !mount->private_data || !out) return VFS_ERR_INVALID;
    nxfs_mount_t *nxfs = (nxfs_mount_t *)mount->private_data;
    out->block_size = NXFS_BLOCK_SIZE;
    out->total_blocks = nxfs->superblock.total_blocks;
    out->free_blocks = nxfs->superblock.free_blocks;
    out->read_only = (nxfs->flags & NXFS_MOUNT_RDONLY) != 0;
    return VFS_OK;
}

/* ============ Lost Space ============ */

/*
 * A power cut or a disk error can leave blocks and inodes that are marked as
 * used and that no name leads to. They cost space, and what is in them stays
 * on the disk. nxfs_reclaim() frees them, so that Erase and Start Over can
 * write over them.
 *
 * It looks at a window of the volume at a time, so memory does not grow with
 * the disk. Every window first follows all names from the root. What none of
 * them reaches is free, if every directory and inode could be read and makes
 * sense; else nothing in the window is changed. So a window needs nothing from
 * the ones before it, and the volume may change between two of them.
 */
#define NXFS_WINDOW_MAX     (1024u * 1024)              /* bytes, a bit per block: 32 GB */
#define NXFS_WINDOW_MIN     (64u * 1024)                /* multiples of a bitmap block */

typedef struct {
    nxfs_mount_t *nxfs;
    uint64_t from, end;             /* The window, in blocks */
    uint8_t *owned;                 /* A bit per block of the window */
    uint8_t *named;                 /* A bit per inode */
    uint8_t *todo;                  /* Directories that are not read yet */
    uint8_t *buf;
} nxfs_walk_t;

static int nxfs_walk_damaged(const char *what) {
    serial_puts("[NXFS] Lost space is not looked for, the volume is damaged: ");
    serial_puts(what);
    serial_puts("\n");
    return VFS_ERR_IO;
}

/* Set bit @n; 0 when it was set */
static int nxfs_bit_set(uint8_t *bits, uint64_t n) {
    uint8_t mask = (uint8_t)(1u << (n % 8));
    if (bits[n / 8] & mask) return 0;
    bits[n / 8] |= mask;
    return 1;
}

/* The volume holds @count blocks from @start for something */
static int nxfs_walk_own(nxfs_walk_t *w, uint64_t start, uint64_t count) {
    uint64_t end = start + count;
    if (start < w->from) start = w->from;
    if (end > w->end) end = w->end;
    for (uint64_t b = start; b < end; b++) {
        if (!nxfs_bit_set(w->owned, b - w->from)) return nxfs_walk_damaged("a block has two owners");
    }
    return VFS_OK;
}

static int nxfs_walk_extents(nxfs_walk_t *w, const nxfs_extent_t *e, int n, uint64_t *blocks) {
    int rc = VFS_OK;
    for (int i = 0; rc == VFS_OK && i < n; i++) {
        *blocks += e[i].block_count;
        rc = nxfs_walk_own(w, e[i].start_block, e[i].block_count);
    }
    return rc;
}

/* A name leads to inode @n: it and its blocks are in use */
static int nxfs_walk_inode(nxfs_walk_t *w, uint64_t n, int is_dir) {
    if (n == 0 || n >= w->nxfs->superblock.total_inodes) return nxfs_walk_damaged("a name without an inode");
    if (!nxfs_bit_set(w->named, n)) return nxfs_walk_damaged("an inode has two names");
    
    nxfs_file_t file;
    int rc = nxfs_open_file(w->nxfs, n, &file);
    if (rc != VFS_OK) return rc;
    uint64_t blocks = 0;
    rc = nxfs_walk_extents(w, file.inode.extents, nxfs_extent_count(&file.inode), &blocks);
    for (const nxfs_chain_t *c = file.more; rc == VFS_OK && c; c = c->next) {
        rc = nxfs_walk_own(w, c->at, 1);
        if (rc == VFS_OK) rc = nxfs_walk_extents(w, c->disk.extents, c->disk.count, &blocks);
    }
    if (rc == VFS_OK && !(file.inode.flags & NXFS_INODE_DIR) != !is_dir) {
        rc = nxfs_walk_damaged("a name and its inode differ in type");
    }
    nxfs_chain_put(file.more);
    if (rc == VFS_OK && is_dir) nxfs_bit_set(w->todo, n);
    return rc;
}

/* All names in directory @n. Stricter than a lookup: a record that is skipped
 * here would cost the files behind it. */
static int nxfs_walk_dir(nxfs_walk_t *w, uint64_t n) {
    nxfs_file_t dir;
    int rc = nxfs_open_file(w->nxfs, n, &dir);
    if (rc != VFS_OK) return rc;
    uint64_t blocks = 0, seen = 0, block;
    for (int i = 0; i < nxfs_extent_count(&dir.inode); i++) blocks += dir.inode.extents[i].block_count;
    for (const nxfs_chain_t *c = dir.more; c; c = c->next) {
        for (int i = 0; i < c->disk.count; i++) blocks += c->disk.extents[i].block_count;
    }
    
    int self = 0;
    for (; rc == VFS_OK && (block = nxfs_dir_block(&dir, seen)) != 0; seen++) {
        rc = nxfs_load(w->nxfs, block, w->buf);
        if (rc != VFS_OK) serial_puts("[NXFS] ERROR: cannot read a directory block\n");
        uint32_t pos = 0, len;
        while (rc == VFS_OK && (len = nxfs_record(w->buf, pos)) != 0) {
            const nxfs_dirent_t *de = (const nxfs_dirent_t *)(w->buf + pos);
            const char *name = (const char *)w->buf + pos + NXFS_DIRENT_HEAD;
            pos += len;
            if (de->inode == 0) continue;
            if (de->name_len == 0 || de->name_len > len - NXFS_DIRENT_HEAD) {
                rc = nxfs_walk_damaged("a name does not fit its record");
            } else if (de->name_len == 1 && name[0] == '.') {
                if (de->inode != n) rc = nxfs_walk_damaged("a directory is not where its name says");
                self = 1;
            } else if (de->name_len != 2 || name[0] != '.' || name[1] != '.') {
                rc = nxfs_walk_inode(w, de->inode, de->file_type == 2);
            }
        }
        if (rc == VFS_OK && pos != NXFS_BLOCK_SIZE) rc = nxfs_walk_damaged("a directory block is cut short");
    }
    nxfs_chain_put(dir.more);
    if (rc == VFS_OK && (seen != blocks || !self)) rc = nxfs_walk_damaged("a directory is not complete");
    return rc;
}

/* Everything that is in use: the start of the volume, and what has a name */
static int nxfs_walk_volume(nxfs_walk_t *w) {
    uint64_t total = w->nxfs->superblock.total_inodes;
    w->named[0] |= 1;                       /* inode 0 is reserved */
    int rc = nxfs_walk_own(w, 0, w->nxfs->data_start);
    if (rc == VFS_OK) rc = nxfs_walk_inode(w, w->nxfs->superblock.root_inode, 1);
    for (int more = 1; rc == VFS_OK && more; ) {
        more = 0;
        for (uint64_t n = 0; rc == VFS_OK && n < total; n++) {
            if (n % 8 == 0 && w->todo[n / 8] == 0) { n += 7; continue; }
            if (!(w->todo[n / 8] & (1u << (n % 8)))) continue;
            w->todo[n / 8] &= (uint8_t)~(1u << (n % 8));
            more = 1;
            rc = nxfs_walk_dir(w, n);
        }
    }
    return rc;
}

/*
 * Compare the bitmap at block @at, for @bits things, with those in use. Counts
 * in *lost what only the bitmap has, and with @free clears it there. Something
 * in use that the bitmap has as free is damage.
 */
static int nxfs_sweep(nxfs_walk_t *w, uint64_t at, uint64_t bits, const uint8_t *used, int free, uint64_t *lost) {
    *lost = 0;
    for (uint64_t done = 0; done < bits; done += NXFS_BITS, at++, used += NXFS_BLOCK_SIZE) {
        uint64_t here = bits - done < NXFS_BITS ? bits - done : NXFS_BITS;
        uint64_t found = 0;
        if (nxfs_read_block(w->nxfs->device, at, w->buf) != 0) {
            serial_puts("[NXFS] ERROR: cannot read a bitmap\n");
            return VFS_ERR_IO;
        }
        for (uint64_t i = 0; i < here; i += 8) {
            uint8_t mask = here - i >= 8 ? 0xFF : (uint8_t)((1u << (here - i)) - 1);
            if (used[i / 8] & mask & ~w->buf[i / 8]) return nxfs_walk_damaged("something in use is marked free");
            uint8_t only = (uint8_t)(w->buf[i / 8] & mask & ~used[i / 8]);
            w->buf[i / 8] &= (uint8_t)~only;
            for (; only; only &= (uint8_t)(only - 1)) found++;
        }
        if (found && free && nxfs_write_block(w->nxfs->device, at, w->buf) != 0) {
            serial_puts("[NXFS] ERROR: cannot write a bitmap\n");
            return VFS_ERR_IO;
        }
        *lost += found;
    }
    return VFS_OK;
}

/*
 * nxfs_reclaim - Free what is marked as used from block @from on and has no
 * name, one window of the volume. See vfs_reclaim().
 *
 * Refused after an inode could not be written: an open file may then have
 * blocks in memory that differ from those the disk leads to. A new mount
 * settles that.
 */
static int nxfs_reclaim(vfs_mount_t *mount, uint64_t from, vfs_reclaim_t *out) {
    if (!mount || !mount->private_data || !out) return VFS_ERR_INVALID;
    nxfs_mount_t *nxfs = (nxfs_mount_t *)mount->private_data;
    uint64_t total = nxfs->superblock.total_blocks, inodes = nxfs->superblock.total_inodes;
    if (nxfs->flags & NXFS_MOUNT_RDONLY) return VFS_ERR_READ_ONLY;
    if (from >= total || from % NXFS_BITS != 0) return VFS_ERR_INVALID;
    if (nxfs->save_failed) {
        serial_puts("[NXFS] Lost space is not looked for: a write failed since the start\n");
        return VFS_ERR_IO;
    }
    int rc = nxfs_settle(nxfs, NULL);
    if (rc != VFS_OK) return rc;
    
    nxfs_walk_t w;
    nxfs_memset(&w, 0, sizeof(w));
    w.nxfs = nxfs;
    w.from = from;
    /* Whole bitmap blocks, so that a sweep never reads past the end */
    size_t inode_bytes = (size_t)((inodes + NXFS_BITS - 1) / NXFS_BITS * NXFS_BLOCK_SIZE);
    size_t window = (size_t)((total - from + NXFS_BITS - 1) / NXFS_BITS * NXFS_BLOCK_SIZE);
    if (window > NXFS_WINDOW_MAX) window = NXFS_WINDOW_MAX;
    w.named = (uint8_t *)kzalloc(inode_bytes);
    w.todo = (uint8_t *)kzalloc(inode_bytes);
    w.buf = nxfs_buffer();
    w.owned = (uint8_t *)kzalloc(window);
    while (!w.owned && window > NXFS_WINDOW_MIN) {
        window = NXFS_WINDOW_MIN;               /* little memory: smaller steps */
        w.owned = (uint8_t *)kzalloc(window);
    }
    w.end = from + (uint64_t)window * 8;
    if (w.end > total) w.end = total;
    
    uint64_t blocks = 0, files = 0;
    uint64_t bitmap = nxfs->superblock.block_bitmap_block + from / NXFS_BITS;
    if (!w.named || !w.todo || !w.buf || !w.owned) rc = VFS_ERR_NO_MEM;
    if (rc == VFS_OK) rc = nxfs_walk_volume(&w);
    if (rc == VFS_OK) rc = nxfs_sweep(&w, bitmap, w.end - from, w.owned, 0, &blocks);
    if (rc == VFS_OK) rc = nxfs_sweep(&w, nxfs->superblock.inode_bitmap_block, inodes, w.named, 0, &files);
    if (rc == VFS_OK && blocks + files > 0) {
        /* That nothing leads to them must be on the media before others get them */
        rc = nxfs_barrier(nxfs);
        nxfs->first_free = nxfs->data_start;
        nxfs->first_free_inode = 0;
        nxfs->first_whole_inode = 0;
        if (rc == VFS_OK) {
            rc = nxfs_sweep(&w, nxfs->superblock.inode_bitmap_block, inodes, w.named, 1, &files);
            nxfs->superblock.free_inodes += files;
        }
        if (rc == VFS_OK) {
            rc = nxfs_sweep(&w, bitmap, w.end - from, w.owned, 1, &blocks);
            nxfs->superblock.free_blocks += blocks;
        }
    }
    kfree(w.owned);
    kfree(w.buf);
    kfree(w.todo);
    kfree(w.named);
    if (rc == VFS_OK) {
        out->next = w.end < total ? w.end : 0;
        out->blocks = blocks;
        out->files = files;
    }
    return rc;
}

/* ============ NXFS Filesystem Type ============ */

static vfs_fs_type_t nxfs_fs_type = {
    .name = "nxfs",
    .mount = nxfs_mount,
    .unmount = nxfs_unmount,
    .sync = nxfs_sync,
    .statfs = nxfs_statfs,
    .reclaim = nxfs_reclaim,
};

static vfs_fs_type_t nxfs_enc_fs_type = {
    .name = "nxfs_enc",
    .mount = nxfs_mount,  /* refuses encrypted volumes for now */
    .unmount = nxfs_unmount,
    .sync = nxfs_sync,
    .statfs = nxfs_statfs,
    .reclaim = nxfs_reclaim,
};

void nxfs_init(void) {
    serial_puts("[NXFS] Initializing NXFS filesystem driver...\n");
    vfs_register_fs(&nxfs_fs_type);
    vfs_register_fs(&nxfs_enc_fs_type);
    serial_puts("[NXFS] Ready\n");
}

/* ============ NXFS Format ============ */

/* Files and directories on a volume of 64 GB or more. It cannot be raised
 * later, and the whole table (273 MB for this many) is written by a format. */
#ifndef NXFS_FORMAT_MAX_INODES
#define NXFS_FORMAT_MAX_INODES  (1024ULL * 1024)
#endif

/* Write @count blocks from @start with their first @bits bits set (a bitmap) */
static int nxfs_format_bitmap(void *device, uint8_t *buf, uint64_t start, uint64_t count, uint64_t bits) {
    for (uint64_t b = 0; b < count; b++) {
        nxfs_memset(buf, 0, NXFS_BLOCK_SIZE);
        for (uint64_t i = b * NXFS_BITS; i < bits && i < (b + 1) * NXFS_BITS; i++) {
            buf[i % NXFS_BITS / 8] |= (uint8_t)(1u << (i % 8));
        }
        if (nxfs_write_block(device, start + b, buf) != 0) return -1;
    }
    return 0;
}

/**
 * nxfs_format - Format a partition as NXFS
 * @device: Pointer to block device
 * @total_blocks: Total 4KB blocks in the partition
 * @volume_name: Volume label (max 63 chars)
 * @encrypted: must be 0; encrypted volumes are refused
 * @key: unused
 *
 * Returns 0 on success, negative on error. The superblock is written last:
 * an interrupted format leaves no volume that can be mounted.
 *
 * NXFS Layout:
 *   Block 0: Superblock
 *   Block 1+: Block bitmap
 *   Block N: Inode bitmap  
 *   Block M: Inode table
 *   Block X+: Data area (root dir is first data block)
 */
int nxfs_format(void *device, uint64_t total_blocks, const char *volume_name,
                int encrypted, const uint8_t *key) {
    (void)key;
    serial_puts("[NXFS] Formatting device...\n");
    
    if (!block_ops || !device) {
        serial_puts("[NXFS] ERROR: No block device\n");
        return -1;
    }
    if (encrypted) {
        /* Nothing can give the driver a key at mount, and the format has no
         * safe place for a check of it. No protection beats a false one. */
        serial_puts("[NXFS] ERROR: encrypted volumes are not supported\n");
        return -1;
    }
    if (total_blocks < 128) {
        serial_puts("[NXFS] ERROR: Partition too small (min 512KB)\n");
        return -1;
    }
    
    /* === Geometry === */
    uint64_t inodes = total_blocks / 16;            /* 1 inode per 16 blocks */
    if (inodes < 16) inodes = 16;
    if (inodes > NXFS_FORMAT_MAX_INODES) inodes = NXFS_FORMAT_MAX_INODES;
    uint64_t block_bitmap = 1;
    uint64_t inode_bitmap = block_bitmap + nxfs_blocks_for(total_blocks, NXFS_BITS);
    uint64_t inode_table = inode_bitmap + nxfs_blocks_for(inodes, NXFS_BITS);
    uint64_t data_start = inode_table + nxfs_blocks_for(inodes, NXFS_INODES_PER_BLOCK);
    
    uint8_t *buf = nxfs_buffer();
    if (!buf) return -1;
    int rc = 0;
    
    /* === Step 1: what was here is no volume any more === */
    nxfs_memset(buf, 0, NXFS_BLOCK_SIZE);
    if (nxfs_write_block(device, 0, buf) != 0 ||
        (block_ops->flush && block_ops->flush(device) != 0)) rc = -2;
    
    /* === Step 2: bitmaps. Used: all up to the root directory; inodes 0 (reserved) and 1 (root) === */
    if (rc == 0 && nxfs_format_bitmap(device, buf, block_bitmap, inode_bitmap - block_bitmap, data_start + 1) != 0) rc = -3;
    if (rc == 0 && nxfs_format_bitmap(device, buf, inode_bitmap, inode_table - inode_bitmap, 2) != 0) rc = -4;
    
    /* === Step 3: inode table, with the root directory === */
    for (uint64_t b = inode_table; rc == 0 && b < data_start; b++) {
        nxfs_memset(buf, 0, NXFS_BLOCK_SIZE);
        if (b == inode_table) {
            nxfs_inode_t *root = (nxfs_inode_t *)buf + 1;
            root->flags = NXFS_INODE_DIR;
            root->permissions = 0755;
            root->size = NXFS_BLOCK_SIZE;
            root->blocks = 1;
            root->link_count = 2;                   /* . and .. */
            root->extents[0].start_block = data_start;
            root->extents[0].block_count = 1;
        }
        if (nxfs_write_block(device, b, buf) != 0) rc = -5;
    }
    
    /* === Step 4: root directory; its parent is itself === */
    if (rc == 0) {
        nxfs_memset(buf, 0, NXFS_BLOCK_SIZE);
        nxfs_buf_set(buf, 0, 32, 1, 1, ".", 1);
        nxfs_buf_set(buf, 32, NXFS_BLOCK_SIZE - 32, 1, 1, "..", 2);
        if (nxfs_write_block(device, data_start, buf) != 0 ||
            (block_ops->flush && block_ops->flush(device) != 0)) rc = -6;
    }
    
    /* === Step 5: superblock === */
    if (rc == 0) {
        nxfs_memset(buf, 0, NXFS_BLOCK_SIZE);
        nxfs_superblock_t *sb = (nxfs_superblock_t *)buf;
        sb->magic = NXFS_MAGIC;
        sb->version = NXFS_VERSION;
        sb->block_size = NXFS_BLOCK_SIZE;
        sb->total_blocks = total_blocks;
        sb->free_blocks = total_blocks - data_start - 1;
        sb->total_inodes = inodes;
        sb->free_inodes = inodes - 2;
        sb->block_bitmap_block = block_bitmap;
        sb->inode_bitmap_block = inode_bitmap;
        sb->inode_table_block = inode_table;
        sb->root_inode = 1;
        sb->encryption_mode = NXFS_ENCRYPT_NONE;
        sb->max_mount_count = 50;
        nxfs_strcpy(sb->volume_name, volume_name && volume_name[0] ? volume_name : "NeolyxOS", 64);
        for (int i = 0; i < 16; i++) sb->uuid[i] = (char)(i * 17 + 0x42);   /* Simple pseudo-UUID */
        sb->checksum = nxfs_checksum(sb, NXFS_SUPERBLOCK_SUMMED);
        if (nxfs_write_block(device, 0, buf) != 0 ||
            (block_ops->flush && block_ops->flush(device) != 0)) rc = -2;
    }
    kfree(buf);
    
    if (rc != 0) {
        serial_puts("[NXFS] ERROR: format failed, the disk could not be written\n");
        return rc;
    }
    serial_puts("[NXFS] Format complete\n");
    return 0;
}
