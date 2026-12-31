/*
 * NeolyxOS NXFS - Native Filesystem
 * 
 * Custom filesystem for NeolyxOS.
 * 
 * Features:
 *   - 64-bit addressing (supports huge files)
 *   - Extent-based allocation (less fragmentation)
 *   - Superblock checksum
 * 
 * Two modes:
 *   - NXFS (standard, unencrypted)
 *   - NXFS-E (encrypted): planned; such volumes are refused
 * 
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_NXFS_H
#define NEOLYX_NXFS_H

#include <stdint.h>
#include <stddef.h>
#include "fs/vfs.h"

/* ============ NXFS Constants ============ */

#define NXFS_MAGIC              0x4E584653      /* "NXFS" */
#define NXFS_VERSION        2       /* New volumes. 2 added the move note and chain blocks */
#define NXFS_VERSION_OLDEST 1       /* Still read and written, as version 1 */
#define NXFS_BLOCK_SIZE         4096
#define NXFS_NAME_MAX           255

/* Superblock location */
#define NXFS_SUPERBLOCK_OFFSET  0

/* Encryption modes */
#define NXFS_ENCRYPT_NONE       0
#define NXFS_ENCRYPT_AES256     1

/* Inode flags */
#define NXFS_INODE_FILE         0x0001
#define NXFS_INODE_DIR          0x0002
#define NXFS_INODE_SYMLINK      0x0004
#define NXFS_INODE_ENCRYPTED    0x0100
#define NXFS_INODE_IMMUTABLE    0x0200
#define NXFS_INODE_SYSTEM       0x0400  /* Cannot be deleted by user */

/* Mount flags */
#define NXFS_MOUNT_RDONLY       0x0001
#define NXFS_MOUNT_ENCRYPTED    0x0002

/* ============ On-Disk Structures ============ */

/* Version 2: written before a name moves to another directory block and
 * cleared after it, so that mount can finish a move that was cut off */
typedef struct {
    uint64_t inode;                 /* What moves; 0: nothing does */
    uint64_t from;                  /* Inode of the directory it leaves */
    uint64_t to;                    /* Inode of the directory it goes to */
    uint32_t checksum;              /* Of the fields before it */
    uint32_t zero;
} __attribute__((packed)) nxfs_move_t;

/* Superblock - block 0 */
typedef struct {
    uint32_t magic;                 /* NXFS_MAGIC */
    uint32_t version;               /* Filesystem version */
    uint32_t block_size;            /* Block size (4096) */
    uint32_t flags;                 /* Filesystem flags */
    
    uint64_t total_blocks;          /* Total blocks in filesystem */
    uint64_t free_blocks;           /* Free blocks */
    uint64_t total_inodes;          /* Total inodes */
    uint64_t free_inodes;           /* Free inodes */
    
    uint64_t inode_table_block;     /* Block number of inode table */
    uint64_t block_bitmap_block;    /* Block number of block bitmap */
    uint64_t inode_bitmap_block;    /* Block number of inode bitmap */
    uint64_t root_inode;            /* Inode number of root directory */
    
    uint32_t encryption_mode;       /* NXFS_ENCRYPT_* */
    uint8_t  encryption_key_hash[32]; /* SHA-256 of encryption key */
    uint8_t  encryption_iv[16];     /* Initialization vector */
    
    uint64_t created;               /* Creation timestamp */
    uint64_t mounted;               /* Last mount timestamp */
    uint32_t mount_count;           /* Number of times mounted */
    uint32_t max_mount_count;       /* Max mounts before fsck */
    
    char     volume_name[64];       /* Volume label */
    char     uuid[16];              /* Volume UUID */
    
    uint32_t checksum;              /* Superblock checksum */
    nxfs_move_t move;               /* Version 2: the move going on, or zeros */
    uint8_t  reserved[3824];        /* Pad to 4096 bytes */
} __attribute__((packed)) nxfs_superblock_t;

/* The checksum covers everything before it; the move note has its own */
#define NXFS_SUPERBLOCK_SUMMED  __builtin_offsetof(nxfs_superblock_t, checksum)
_Static_assert(sizeof(nxfs_superblock_t) == NXFS_BLOCK_SIZE, "the superblock is one block");
/* A disk writes whole sectors: a power cut cannot leave half of these fields */
_Static_assert(__builtin_offsetof(nxfs_superblock_t, reserved) <= 512, "the superblock's fields fit one sector");

/* A piece of a file: blocks that follow each other on the disk */
typedef struct {
    uint64_t start_block;           /* Starting block */
    uint32_t block_count;           /* Number of blocks */
    uint32_t logical_start;         /* Logical block offset */
} __attribute__((packed)) nxfs_extent_t;

/* Version 2: a block with extents that do not fit the inode. It is never
 * changed once an inode leads to it; a change is written to another block. */
#define NXFS_CHAIN_MAGIC    0x5458  /* "XT" */
#define NXFS_CHAIN_EXTENTS  255
typedef struct {
    uint32_t checksum;              /* Of everything after it */
    uint16_t magic;                 /* NXFS_CHAIN_MAGIC */
    uint16_t count;                 /* Extents used, at least 1 */
    uint64_t next;                  /* Next such block of the file, or 0 */
    nxfs_extent_t extents[NXFS_CHAIN_EXTENTS];
} __attribute__((packed)) nxfs_chain_block_t;

_Static_assert(sizeof(nxfs_chain_block_t) == NXFS_BLOCK_SIZE, "a chain block is one block");

/* Inode - 272 bytes, 15 to a block */
typedef struct {
    uint32_t flags;                 /* Inode flags */
    uint32_t permissions;           /* rwxrwxrwx */
    uint32_t uid;                   /* Owner user ID */
    uint32_t gid;                   /* Owner group ID */
    
    uint64_t size;                  /* File size */
    uint64_t blocks;                /* Number of blocks used */
    
    uint64_t created;               /* Creation time */
    uint64_t modified;              /* Modification time */
    uint64_t accessed;              /* Access time */
    
    uint32_t link_count;            /* Hard link count */
    uint32_t checksum;              /* Data checksum */
    
    /* The newest extents, in no order; the first empty one ends the list */
    nxfs_extent_t extents[12];
    
    uint64_t extent_tree;           /* Version 2: first block with more extents, or 0 */
    
    uint8_t  reserved[8];
} __attribute__((packed)) nxfs_inode_t;

_Static_assert(sizeof(nxfs_inode_t) == 272, "the inode size is part of the disk format");

/* Directory entry - 12 bytes, then the name. record_len covers both and any
 * free space behind them; records fill their block. Inode 0: a free record. */
typedef struct {
    uint64_t inode;                 /* Inode number */
    uint16_t record_len;            /* Total record length */
    uint8_t  name_len;              /* Name length */
    uint8_t  file_type;             /* File type */
    char     name[20];              /* Filename (variable, up to 255, no NUL) */
} __attribute__((packed)) nxfs_dirent_t;

/* ============ In-Memory Structures ============ */

/* A chain block in memory. As on the disk, it does not change once it is
 * saved, so open nodes of a file and changed copies of it share it. */
typedef struct nxfs_chain {
    struct nxfs_chain *next;
    uint64_t at;                    /* Its block on the disk */
    uint32_t refs;                  /* Files and chain blocks that point to it */
    uint32_t unsaved;               /* Not on the disk yet */
    nxfs_chain_block_t disk;
} nxfs_chain_t;

/* A file or directory: private_data of its nodes */
typedef struct {
    nxfs_inode_t inode;
    nxfs_chain_t *more;             /* Extents beyond the inode's own, or NULL */
} nxfs_file_t;

/* NXFS mount info */
typedef struct {
    nxfs_superblock_t superblock;
    void *device;                   /* Block device */
    uint64_t data_start;            /* First block after the inode table */
    uint64_t first_free;            /* No block below this one is free */
    uint64_t first_free_inode;      /* No inode below this one is free */
    uint64_t first_whole_inode;     /* None below this one is free and in one sector */
    vfs_node_t *root;               /* Root directory vnode */
    uint32_t flags;                 /* Mount flags */
    nxfs_move_t move;               /* A move that is not finished, or zeros */
    int save_failed;                /* An open file may differ from the disk (nxfs_reclaim) */
    
    /* Encryption state */
    int encrypted;
    uint8_t encryption_key[32];     /* AES-256 key (in memory only) */
} nxfs_mount_t;

/* ============ NXFS API ============ */

/**
 * Initialize NXFS and register with VFS.
 */
void nxfs_init(void);

/**
 * Format a device with NXFS.
 * 
 * @param device        Block device
 * @param total_blocks  Total blocks
 * @param volume_name   Volume label
 * @param encrypted     Must be 0: encrypted volumes are not supported and refused
 * @param key           Unused
 * @return 0 on success
 */
int nxfs_format(void *device, uint64_t total_blocks, const char *volume_name,
                int encrypted, const uint8_t *key);

/**
 * Mount NXFS.
 * Called by VFS.
 */
int nxfs_mount(vfs_mount_t *mount);

/**
 * Unmount NXFS.
 */
int nxfs_unmount(vfs_mount_t *mount);

/**
 * Sync NXFS to disk.
 */
int nxfs_sync(vfs_mount_t *mount);

/* ============ Block Device Interface ============ */

/* Block device operations (to be provided by disk driver) */
typedef struct {
    int (*read_block)(void *device, uint64_t block, void *buffer);
    int (*write_block)(void *device, uint64_t block, const void *buffer);
    uint64_t (*get_block_count)(void *device);
    uint32_t (*get_block_size)(void *device);
    int (*flush)(void *device);     /* drive write cache to media; 0 = ok. May be NULL */
} nxfs_block_ops_t;

/**
 * Set block device operations.
 */
void nxfs_set_block_ops(nxfs_block_ops_t *ops);

#endif /* NEOLYX_NXFS_H */
