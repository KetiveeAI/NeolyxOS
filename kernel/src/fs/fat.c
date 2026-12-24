/*
 * NeolyxOS FAT32 Filesystem Implementation
 * 
 * Full read/write support for FAT32.
 * Universal compatibility with USB drives, SD cards.
 * 
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "fs/fat.h"
#include "fs/fs_log.h"
#include "fs/nxfs.h"  /* For block_ops */
#include "mm/kheap.h"
#include "storage/ahci_block.h"

/* ============ External Dependencies ============ */

extern void serial_puts(const char *s);
extern void serial_putc(char c);

/* ============ Helpers ============ */

static void *fat_memset(void *s, int c, size_t n) {
    uint8_t *p = (uint8_t *)s;
    while (n--) *p++ = (uint8_t)c;
    return s;
}

static void *fat_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
    return dst;
}

static void fat_strcpy(char *dst, const char *src, int max) {
    int i = 0;
    while (src[i] && i < max - 1) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

/* ============ Sector I/O ============ */

/* Use raw AHCI for 512-byte sector access. Reads and writes of a mounted
 * volume go through fat_read_sectors() and fat_write_sectors() only: they keep
 * them inside the volume's partition. */
extern int ahci_read(int port, uint64_t sector, uint32_t count, void *buffer);
extern int ahci_write(int port, uint64_t sector, uint32_t count, const void *buffer);
extern int ahci_flush(int port);

typedef ahci_block_dev_t fat_ahci_dev_t;

static int fat_read_sectors(void *device, uint64_t sector, uint32_t count, void *buffer) {
    fat_ahci_dev_t *dev = (fat_ahci_dev_t *)device;
    uint64_t lba;
    if (ahci_block_locate(dev, sector, count, &lba) != 0) {
        serial_puts("[FAT] ERROR: read outside the volume refused\n");
        return -1;
    }
    int result = ahci_read(dev->port, lba, count, buffer);
    if (result != 0) serial_puts("[FAT] AHCI read failed at sector\n");
    return result;
}

static int fat_write_sectors(void *device, uint64_t sector, uint32_t count, const void *buffer) {
    fat_ahci_dev_t *dev = (fat_ahci_dev_t *)device;
    uint64_t lba;
    if (ahci_block_locate(dev, sector, count, &lba) != 0) {
        serial_puts("[FAT] ERROR: write outside the volume refused\n");
        return -1;
    }
    int result = ahci_write(dev->port, lba, count, buffer);
    if (result != 0) serial_puts("[FAT] AHCI write failed at sector\n");
    return result;
}

static int fat_read_sector(void *device, uint32_t sector, void *buffer) {
    return fat_read_sectors(device, sector, 1, buffer);
}

static int fat_write_sector(void *device, uint32_t sector, const void *buffer) {
    return fat_write_sectors(device, sector, 1, buffer);
}

/* For compatibility - can be used to set block ops if needed */
static nxfs_block_ops_t *fat_block_ops = NULL;

void fat_set_block_ops(nxfs_block_ops_t *ops) {
    fat_block_ops = ops;
}

/*
 * fat_barrier - Everything written so far reaches the media before
 * anything written later.
 *
 * The driver writes each sector through at once, but a drive with a
 * volatile write cache may put the sectors on the media in any order until
 * a FLUSH CACHE. A directory change that depends on an earlier write (an
 * entry on the cluster it points at, erasing a name on the new name being
 * there, freeing clusters on the name being gone) needs one in between, or
 * a power cut can keep the second write and lose the first. The same goes for
 * file data and sizes: see fat_ext_commit() and fat_shrink().
 * Returns VFS_OK or VFS_ERR_IO (logged).
 */
static int fat_barrier(fat_mount_t *fat) {
    if (!fat || !fat->device) return VFS_ERR_INVALID;
    if (ahci_flush(((fat_ahci_dev_t *)fat->device)->port) != 0) {
        serial_puts("[FAT] ERROR: disk cache flush failed between two steps of a change\n");
        return VFS_ERR_IO;
    }
    return VFS_OK;
}

/* ============ FAT Table Operations ============ */

static int fat_set_entry(fat_mount_t *fat, uint32_t cluster, uint32_t value);

/*
 * fat_next_cluster - Follow the cluster chain one step.
 *
 * Sets *next to the cluster after @cluster, or 0 at the end of the chain.
 * Returns VFS_OK, or VFS_ERR_IO when the FAT sector could not be read.
 * Callers must tell the two apart: treating a failed read as the end of
 * the chain would cut a file short on read and, on write, link a new
 * cluster over the rest of the file.
 */
static int fat_next_cluster(fat_mount_t *fat, uint32_t cluster, uint32_t *next) {
    *next = 0;
    if (!fat || cluster < 2) return VFS_OK;
    if (fat->bytes_per_sector == 0 || fat->bytes_per_sector > FAT_SECTOR_SIZE) return VFS_ERR_INVALID;
    
    uint32_t fat_offset = cluster * 4;  /* FAT32 = 4 bytes per entry */
    uint32_t fat_sector = fat->fat_start + (fat_offset / fat->bytes_per_sector);
    uint32_t offset_in_sector = fat_offset % fat->bytes_per_sector;
    
    uint8_t buffer[FAT_SECTOR_SIZE];
    if (fat_read_sector(fat->device, fat_sector, buffer) != 0) {
        serial_puts("[FAT] ERROR: cannot read the FAT to follow a cluster chain\n");
        return VFS_ERR_IO;
    }
    
    uint32_t entry = *(uint32_t *)(buffer + offset_in_sector);
    entry &= 0x0FFFFFFF;  /* Mask reserved bits */
    
    if (entry >= FAT32_EOC) return VFS_OK;  /* End of chain */
    *next = entry;
    return VFS_OK;
}

/*
 * fat_get_next_cluster - Next cluster in the chain, 0 at the end.
 * Also 0 when the FAT cannot be read (logged); code that must tell an
 * I/O error from the end of the chain uses fat_next_cluster().
 */
uint32_t fat_get_next_cluster(fat_mount_t *fat, uint32_t cluster) {
    uint32_t next = 0;
    if (fat_next_cluster(fat, cluster, &next) != VFS_OK) return 0;
    return next;
}

/*
 * Remembered chain places (fat_mount_t.chain_pos). They only save reads: with
 * none, a walk starts at the first cluster.
 */
static void fat_chain_forget(fat_mount_t *fat) {
    fat_memset(fat->chain_pos, 0, sizeof(fat->chain_pos));
}

/* Remember that cluster number @index of the chain from @first is @cluster. */
static void fat_chain_remember(fat_mount_t *fat, uint32_t first, uint32_t index, uint32_t cluster) {
    if (first < 2 || cluster < 2) return;
    fat_chain_pos_t *slot = NULL;
    for (uint32_t i = 0; i < FAT_CHAIN_SLOTS; i++) {
        if (fat->chain_pos[i].first == first) { slot = &fat->chain_pos[i]; break; }
    }
    if (!slot) {
        slot = &fat->chain_pos[fat->chain_next_slot % FAT_CHAIN_SLOTS];
        fat->chain_next_slot = (fat->chain_next_slot + 1) % FAT_CHAIN_SLOTS;
    }
    slot->first = first;
    slot->index = index;
    slot->cluster = cluster;
}

/*
 * Where to start walking to cluster number @index of the chain from @first:
 * the remembered place when it is not past @index, else the first cluster.
 * Sets *cluster and returns its number in the chain.
 */
static uint32_t fat_chain_start(const fat_mount_t *fat, uint32_t first, uint32_t index, uint32_t *cluster) {
    *cluster = first;
    if (first < 2) return 0;
    for (uint32_t i = 0; i < FAT_CHAIN_SLOTS; i++) {
        const fat_chain_pos_t *p = &fat->chain_pos[i];
        if (p->first == first && p->index <= index) {
            *cluster = p->cluster;
            return p->index;
        }
    }
    return 0;
}

/*
 * fat_take_cluster - Take the first free cluster and mark it end-of-chain
 * in every FAT copy. Reads each FAT sector once and starts at free_hint:
 * every cluster below it is in use, so there is nothing to wrap around to.
 * Returns VFS_OK with *out set, VFS_ERR_NO_SPACE when no cluster is free, or
 * VFS_ERR_IO (logged) when a FAT sector cannot be read or written. A sector
 * that cannot be read ends the search: its clusters are neither free nor
 * used as far as anyone knows, and a full disk must not be reported for it.
 */
static int fat_take_cluster(fat_mount_t *fat, uint32_t *out) {
    uint32_t table[FAT_SECTOR_SIZE / 4];
    *out = 0;
    if (!fat || fat->bytes_per_sector < 4 || fat->bytes_per_sector > FAT_SECTOR_SIZE) return VFS_ERR_INVALID;
    
    uint32_t per_sector = fat->bytes_per_sector / 4;
    /* A damaged boot sector may claim more clusters than the FAT has entries */
    uint64_t end = (uint64_t)fat->total_clusters + 2;
    uint64_t entries = (uint64_t)fat->fat_sectors * per_sector;
    if (end > entries) end = entries;
    uint32_t loaded = 0xFFFFFFFFu;
    
    uint32_t cluster = fat->free_hint < 2 ? 2 : fat->free_hint;
    for (; cluster < end; cluster++) {
        uint32_t sector = cluster / per_sector;
        if (sector != loaded) {
            if (fat_read_sector(fat->device, fat->fat_start + sector, table) != 0) {
                serial_puts("[FAT] ERROR: cannot read the FAT to find a free cluster\n");
                return VFS_ERR_IO;
            }
            loaded = sector;
        }
        if ((table[cluster % per_sector] & 0x0FFFFFFF) == FAT32_FREE) {
            if (fat_set_entry(fat, cluster, 0x0FFFFFFF) != 0) {
                serial_puts("[FAT] ERROR: cannot mark a cluster as used\n");
                return VFS_ERR_IO;
            }
            fat->free_hint = cluster + 1;
            *out = cluster;
            return VFS_OK;
        }
    }
    
    fat->free_hint = cluster;   /* full: the next search ends at once */
    return VFS_ERR_NO_SPACE;
}

/*
 * fat_alloc_cluster - Allocate a cluster, 0 on failure.
 * Also 0 when the disk fails (logged); code that must tell an I/O error from
 * a full disk uses fat_take_cluster().
 */
uint32_t fat_alloc_cluster(fat_mount_t *fat) {
    uint32_t cluster = 0;
    if (fat_take_cluster(fat, &cluster) != VFS_OK) return 0;
    return cluster;
}

/* FAT sectors read at once when counting free clusters */
#define FAT_COUNT_SECTORS 64

/*
 * fat_count_free - Number of free clusters. The whole FAT is read once per
 * mount; after that fat_set_entry() keeps the number right.
 */
static int fat_count_free(fat_mount_t *fat, uint32_t *out) {
    if (fat->free_known) { *out = fat->free_count; return VFS_OK; }
    if (fat->bytes_per_sector != FAT_SECTOR_SIZE) return VFS_ERR_INVALID;
    
    uint32_t *buf = (uint32_t *)kmalloc(FAT_COUNT_SECTORS * FAT_SECTOR_SIZE);
    if (!buf) return VFS_ERR_NO_MEM;
    
    const uint32_t per_sector = FAT_SECTOR_SIZE / 4;
    uint32_t end = fat->total_clusters + 2;
    uint32_t sectors = (uint32_t)(((uint64_t)end + per_sector - 1) / per_sector);
    if (sectors > fat->fat_sectors) {
        serial_puts("[FAT] ERROR: the FAT is smaller than the volume needs\n");
        kfree(buf);
        return VFS_ERR_IO;
    }
    uint32_t count = 0;
    for (uint32_t s = 0; s < sectors; s += FAT_COUNT_SECTORS) {
        uint32_t n = sectors - s < FAT_COUNT_SECTORS ? sectors - s : FAT_COUNT_SECTORS;
        if (fat_read_sectors(fat->device, (uint64_t)fat->fat_start + s, n, buf) != 0) {
            serial_puts("[FAT] ERROR: cannot read the FAT to count free space\n");
            kfree(buf);
            return VFS_ERR_IO;
        }
        for (uint32_t i = 0; i < n * per_sector; i++) {
            uint32_t cluster = s * per_sector + i;
            if (cluster < 2) continue;
            if (cluster >= end) break;
            if ((buf[i] & 0x0FFFFFFF) == FAT32_FREE) count++;
        }
    }
    kfree(buf);
    fat->free_count = count;
    fat->free_known = 1;
    *out = count;
    return VFS_OK;
}

int fat_free_chain(fat_mount_t *fat, uint32_t start) {
    uint8_t buffer[FAT_SECTOR_SIZE];
    uint32_t cluster = start;
    
    while (cluster >= 2 && cluster < fat->total_clusters + 2) {
        uint32_t fat_offset = cluster * 4;
        uint32_t fat_sector = fat->fat_start + (fat_offset / fat->bytes_per_sector);
        uint32_t offset_in_sector = fat_offset % fat->bytes_per_sector;
        
        if (fat_read_sector(fat->device, fat_sector, buffer) != 0) {
            return -1;
        }
        
        uint32_t next = *(uint32_t *)(buffer + offset_in_sector) & 0x0FFFFFFF;
        if (fat_set_entry(fat, cluster, FAT32_FREE) != 0) return -1;
        
        if (next >= FAT32_EOC) break;
        cluster = next;
    }
    
    return 0;
}

/* ============ Cluster I/O ============ */

/*
 * One cluster in one drive command. A command per sector made a 4 KB cluster
 * cost eight, which is most of the time a large file takes. At most 128
 * sectors (64 KB, the largest FAT32 cluster), well within one AHCI command.
 */
static int fat_cluster_io(fat_mount_t *fat, uint32_t first_sector, void *buffer, int write) {
    uint32_t n = fat->sectors_per_cluster;
    if (!fat->device || !buffer || n == 0 || n > 128 || fat->bytes_per_sector != FAT_SECTOR_SIZE) return -1;
    int rc = write ? fat_write_sectors(fat->device, first_sector, n, buffer)
                   : fat_read_sectors(fat->device, first_sector, n, buffer);
    if (rc != 0) {
        serial_puts(write ? "[FAT] ERROR: cluster write failed\n" : "[FAT] ERROR: cluster read failed\n");
        return -1;
    }
    return 0;
}

int fat_read_cluster(fat_mount_t *fat, uint32_t cluster, void *buffer) {
    if (cluster < 2) return -1;
    
    uint32_t first_sector = fat->data_start + (cluster - 2) * fat->sectors_per_cluster;
    return fat_cluster_io(fat, first_sector, buffer, 0);
}

int fat_write_cluster(fat_mount_t *fat, uint32_t cluster, const void *buffer) {
    if (cluster < 2) return -1;
    
    uint32_t first_sector = fat->data_start + (cluster - 2) * fat->sectors_per_cluster;
    return fat_cluster_io(fat, first_sector, (void *)(uintptr_t)buffer, 1);
}

/* ============ Name Conversion ============ */

static void fat_8_3_to_name(const fat_dirent_t *entry, char *name) {
    int i, j = 0;
    
    /* Copy filename, trim spaces */
    for (i = 0; i < 8 && entry->name[i] != ' '; i++) {
        name[j++] = entry->name[i];
    }
    
    /* Add extension if present */
    if (entry->ext[0] != ' ') {
        name[j++] = '.';
        for (i = 0; i < 3 && entry->ext[i] != ' '; i++) {
            name[j++] = entry->ext[i];
        }
    }
    
    name[j] = '\0';
    
    /* Convert to lowercase */
    for (i = 0; name[i]; i++) {
        if (name[i] >= 'A' && name[i] <= 'Z') {
            name[i] = name[i] - 'A' + 'a';
        }
    }
}

/* ============ FAT Table Updates ============ */

/*
 * fat_set_entry - Set one FAT32 table entry in every FAT copy.
 * Keeping all copies in step is what other FAT implementations expect;
 * a stale second FAT is reported as corruption by disk checkers.
 * Returns 0 on success, -1 on I/O error or unsupported geometry.
 */
static int fat_set_entry(fat_mount_t *fat, uint32_t cluster, uint32_t value) {
    if (!fat || cluster < 2 || cluster >= fat->total_clusters + 2) return -1;
    if (fat->bytes_per_sector > FAT_SECTOR_SIZE) return -1;
    
    uint32_t fat_offset = cluster * 4;
    uint32_t sector_in_fat = fat_offset / fat->bytes_per_sector;
    uint32_t off_in_sector = fat_offset % fat->bytes_per_sector;
    uint32_t copies = fat->num_fats ? fat->num_fats : 1;
    uint8_t buf[FAT_SECTOR_SIZE];
    
    for (uint32_t c = 0; c < copies; c++) {
        uint32_t sector = fat->fat_start + c * fat->fat_sectors + sector_in_fat;
        if (fat_read_sector(fat->device, sector, buf) != 0) return -1;
        uint32_t old = *(uint32_t *)(buf + off_in_sector);
        /* The top 4 bits of a FAT32 entry are reserved and must be kept */
        *(uint32_t *)(buf + off_in_sector) = (old & 0xF0000000) | (value & 0x0FFFFFFF);
        /* Taking a free cluster or adding to the end of a chain moves nothing.
         * Any other change can cut a chain: forget places before it, so that a
         * failed write cannot leave one behind. */
        if (c == 0) {
            uint32_t was = old & 0x0FFFFFFF, now = value & 0x0FFFFFFF;
            int keeps = was == FAT32_FREE || (was >= FAT32_EOC && now != FAT32_FREE);
            if (!keeps) fat_chain_forget(fat);
        }
        if (fat_write_sector(fat->device, sector, buf) != 0) return -1;
        
        /* Free-space bookkeeping follows the first copy, the one read back */
        if (c == 0) {
            int was_free = (old & 0x0FFFFFFF) == FAT32_FREE;
            int is_free = (value & 0x0FFFFFFF) == FAT32_FREE;
            if (is_free && cluster < fat->free_hint) fat->free_hint = cluster;
            if (was_free && !is_free && fat->free_count) fat->free_count--;
            if (!was_free && is_free) fat->free_count++;
        }
    }
    return 0;
}

/*
 * Allocate a cluster, zero it (when @scratch is given) and link it after
 * @prev (0 = none). Returns VFS_OK with *out set, VFS_ERR_NO_SPACE when the
 * disk is full or VFS_ERR_IO when it fails.
 */
static int fat_alloc_linked(fat_mount_t *fat, uint32_t prev, uint8_t *scratch, uint32_t *out) {
    uint32_t c = 0;
    *out = 0;
    int rc = fat_take_cluster(fat, &c);
    if (rc != VFS_OK) return rc;
    if (scratch) {
        fat_memset(scratch, 0, fat->bytes_per_cluster);
        if (fat_write_cluster(fat, c, scratch) != 0) {
            fat_set_entry(fat, c, FAT32_FREE);
            return VFS_ERR_IO;
        }
    }
    if (prev >= 2 && fat_set_entry(fat, prev, c) != 0) {
        fat_set_entry(fat, c, FAT32_FREE);
        return VFS_ERR_IO;
    }
    *out = c;
    return VFS_OK;
}

/*
 * New clusters for a file that is getting longer. They form a chain of their
 * own until fat_ext_commit() joins it to the file, so that nothing on the
 * media points at a cluster before the media says the cluster is in use.
 */
typedef struct {
    uint32_t after;     /* last cluster the file has, 0 = none yet */
    uint32_t head;      /* the new chain, 0 = nothing added */
    uint32_t tail;
} fat_ext_t;

/*
 * Point the end of a chain at @next, whose own entry is already written.
 * One sector goes to the media whole, so entries in the same FAT sector need
 * no flush in between; entries in two sectors do.
 */
static int fat_link(fat_mount_t *fat, uint32_t cluster, uint32_t next) {
    uint32_t per_sector = fat->bytes_per_sector / 4;
    if (per_sector == 0) return VFS_ERR_INVALID;
    if (cluster / per_sector != next / per_sector && fat_barrier(fat) != VFS_OK) return VFS_ERR_IO;
    return fat_set_entry(fat, cluster, next) == 0 ? VFS_OK : VFS_ERR_IO;
}

/* Add one zeroed cluster to @ext. Same results as fat_alloc_linked(). */
static int fat_ext_add(fat_mount_t *fat, fat_ext_t *ext, uint8_t *scratch, uint32_t *out) {
    int rc = fat_alloc_linked(fat, 0, scratch, out);
    if (rc != VFS_OK) return rc;
    if (ext->head == 0) {
        ext->head = *out;
    } else if (fat_link(fat, ext->tail, *out) != VFS_OK) {
        fat_set_entry(fat, ext->tail, 0x0FFFFFFF);
        fat_set_entry(fat, *out, FAT32_FREE);
        *out = 0;
        return VFS_ERR_IO;
    }
    ext->tail = *out;
    return VFS_OK;
}

/*
 * Join the new clusters to the file and flush, so that the directory entry
 * written next never gives a size or first cluster the FAT on the media does
 * not have. Nothing to do when no cluster was added.
 * On failure the file is as it was and the new clusters are free again, or
 * leaked when the disk refuses that too (logged).
 */
static int fat_ext_commit(fat_mount_t *fat, fat_ext_t *ext) {
    if (ext->head == 0) return VFS_OK;
    int rc = ext->after >= 2 ? fat_link(fat, ext->after, ext->head) : VFS_OK;
    if (rc == VFS_OK) rc = fat_barrier(fat);
    if (rc == VFS_OK) return VFS_OK;
    /* The link may be on the disk: free the clusters only once it is not */
    if (ext->after >= 2 && (fat_set_entry(fat, ext->after, 0x0FFFFFFF) != 0 || fat_barrier(fat) != VFS_OK)) {
        serial_puts("[FAT] ERROR: undo failed (unused clusters stay allocated)\n");
    } else if (fat_free_chain(fat, ext->head) != 0) {
        serial_puts("[FAT] ERROR: undo failed (clusters leaked)\n");
    }
    ext->head = ext->tail = 0;
    return rc;
}

/* ============ Node Helpers ============ */

/*
 * A FAT node keeps its first cluster in private_data and the location of
 * its own directory entry in inode: directory cluster in the high 32
 * bits, entry index + 1 in the low 32 bits. 0 means the node has no
 * directory entry (the root directory).
 */
static uint64_t fat_loc(uint32_t cluster, uint32_t index) {
    return ((uint64_t)cluster << 32) | ((uint64_t)index + 1);
}

static uint32_t fat_node_cluster(fat_mount_t *fat, vfs_node_t *node) {
    uint32_t c = (uint32_t)(uintptr_t)node->private_data;
    if (c < 2 && node == fat->root && fat->fat_type == FAT_TYPE_FAT32) c = fat->root_cluster;
    return c;
}

static int fat_ci_eq(const char *a, const char *b) {
    while (*a && *b) {
        char x = *a++, y = *b++;
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
        if (x != y) return 0;
    }
    return *a == 0 && *b == 0;
}

static uint8_t fat_lfn_checksum(const fat_dirent_t *de) {
    const uint8_t *p = (const uint8_t *)de;   /* name[8] + ext[3] */
    uint8_t sum = 0;
    for (int i = 0; i < 11; i++) sum = (uint8_t)(((sum & 1) << 7) + (sum >> 1) + p[i]);
    return sum;
}

/* 1980-01-01 in FAT date format (day 1, month 1, year 0) */
#define FAT_DATE_EPOCH 0x0021

/* Byte offsets of the 13 UCS-2 characters inside an LFN entry */
static const uint8_t k_lfn_off[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };

/*
 * fat_dir_edit - Change @len bytes at @off of entry @index in directory
 * cluster @cluster. Reads and writes only the sector that holds the entry:
 * the change is on the disk whole or, when this fails, not at all. (Writing
 * the whole cluster could fail after the sector that mattered.)
 */
static int fat_dir_edit(fat_mount_t *fat, uint32_t cluster, uint32_t index, uint32_t off,
                        const void *data, uint32_t len) {
    if (cluster < 2 || cluster >= fat->total_clusters + 2 || fat->bytes_per_sector > FAT_SECTOR_SIZE ||
        index >= fat->bytes_per_cluster / sizeof(fat_dirent_t) || off + len > sizeof(fat_dirent_t)) {
        return VFS_ERR_INVALID;
    }
    uint8_t sec[FAT_SECTOR_SIZE];
    uint32_t pos = index * sizeof(fat_dirent_t);
    uint32_t sector = fat->data_start + (cluster - 2) * fat->sectors_per_cluster + pos / fat->bytes_per_sector;
    if (fat_read_sector(fat->device, sector, sec) != 0) return VFS_ERR_IO;
    fat_memcpy(sec + pos % fat->bytes_per_sector + off, data, len);
    return fat_write_sector(fat->device, sector, sec) == 0 ? VFS_OK : VFS_ERR_IO;
}

/* Write the directory entry of @node back with its first cluster and size. */
static int fat_update_dirent(fat_mount_t *fat, vfs_node_t *node, uint8_t *scratch) {
    if (node->inode == 0) return VFS_OK;                 /* root has no entry */
    if (node->size > 0xFFFFFFFFULL) return VFS_ERR_NO_SPACE;
    uint32_t dcl = (uint32_t)(node->inode >> 32);
    uint32_t idx = (uint32_t)(node->inode & 0xFFFFFFFF) - 1;
    if (idx >= fat->bytes_per_cluster / sizeof(fat_dirent_t)) return VFS_ERR_INVALID;
    if (fat_read_cluster(fat, dcl, scratch) != 0) {
        fat->entry_failed = 1;
        return VFS_ERR_IO;
    }
    fat_dirent_t *de = &((fat_dirent_t *)scratch)[idx];
    uint32_t first = (uint32_t)(uintptr_t)node->private_data;
    de->first_cluster_lo = first & 0xFFFF;
    de->first_cluster_hi = (first >> 16) & 0xFFFF;
    if (node->type != VFS_DIRECTORY) de->file_size = (uint32_t)node->size;
    if (fat_write_cluster(fat, dcl, scratch) == 0) return VFS_OK;
    fat->entry_failed = 1;
    return VFS_ERR_IO;
}

/* ============ Directory Iteration ============ */

/* Directory slots of one name: long-name slots first, the 8.3 entry last */
#define FAT_MAX_SLOTS 21
typedef struct {
    uint32_t count;
    uint32_t cl[FAT_MAX_SLOTS];
    uint32_t ix[FAT_MAX_SLOTS];
} fat_slots_t;

typedef struct {
    fat_mount_t *fat;
    uint8_t     *buf;           /* one cluster of directory entries */
    uint32_t     cluster;       /* cluster held in buf, 0 at end */
    uint32_t     index;         /* next entry to examine */
    uint32_t     per_cluster;
    char         lfn[VFS_NAME_MAX + 1];
    uint32_t     lfn_len;
    uint8_t      lfn_sum;
    uint8_t      lfn_next;      /* next expected LFN sequence, 0 = none pending */
    uint8_t      lfn_ok;        /* a complete LFN precedes the next entry */
    fat_slots_t  lfn_slots;     /* where the pending long-name entries are */
    uint32_t     clusters;      /* followed so far, to stop on a chain that loops */
} fat_dir_iter_t;

/* More clusters than any directory has (FAT allows 65536 entries) */
#define FAT_DIR_MAX_CLUSTERS 65536

typedef struct {
    fat_dirent_t de;
    char         name[VFS_NAME_MAX + 1];   /* long name if present */
    char         short_name[13];           /* 8.3 name, lower case */
    uint32_t     cluster, index;           /* location of the 8.3 entry */
    fat_slots_t  slots;                    /* every slot of this name */
} fat_dir_item_t;

static int fat_dir_iter_open(fat_dir_iter_t *it, fat_mount_t *fat, uint32_t dir_cluster) {
    fat_memset(it, 0, sizeof(*it));
    it->fat = fat;
    if (dir_cluster < 2) return VFS_ERR_INVALID;      /* FAT12/16 fixed root: unsupported */
    it->per_cluster = fat->bytes_per_cluster / sizeof(fat_dirent_t);
    it->buf = (uint8_t *)kmalloc(fat->bytes_per_cluster);
    if (!it->buf) return VFS_ERR_NO_MEM;
    if (fat_read_cluster(fat, dir_cluster, it->buf) != 0) {
        kfree(it->buf);
        it->buf = NULL;
        return VFS_ERR_IO;
    }
    it->cluster = dir_cluster;
    return VFS_OK;
}

static void fat_dir_iter_close(fat_dir_iter_t *it) {
    if (it->buf) kfree(it->buf);
    it->buf = NULL;
}

static void fat_lfn_reset(fat_dir_iter_t *it) {
    it->lfn_next = 0;
    it->lfn_ok = 0;
    it->lfn_len = 0;
    it->lfn_slots.count = 0;
}

/* Fold one LFN entry into the pending long name. */
static void fat_lfn_take(fat_dir_iter_t *it, const uint8_t *raw, uint32_t cl, uint32_t ix) {
    uint8_t ord = raw[0];
    uint8_t seq = ord & 0x1F;
    if (ord & 0x40) {
        if (seq == 0 || seq > 20) { fat_lfn_reset(it); return; }
        it->lfn_sum = raw[13];
        it->lfn_len = (uint32_t)seq * 13;
        if (it->lfn_len > VFS_NAME_MAX) it->lfn_len = VFS_NAME_MAX;
        it->lfn_next = seq;
        it->lfn_ok = 0;
        it->lfn_slots.count = 0;
    }
    if (it->lfn_next == 0 || seq != it->lfn_next || raw[13] != it->lfn_sum) {
        fat_lfn_reset(it);
        return;
    }
    if (it->lfn_slots.count < FAT_MAX_SLOTS - 1) {
        it->lfn_slots.cl[it->lfn_slots.count] = cl;
        it->lfn_slots.ix[it->lfn_slots.count] = ix;
        it->lfn_slots.count++;
    }
    for (int k = 0; k < 13; k++) {
        uint32_t pos = (uint32_t)(seq - 1) * 13 + (uint32_t)k;
        uint16_t ch = (uint16_t)(raw[k_lfn_off[k]] | (raw[k_lfn_off[k] + 1] << 8));
        if (ch == 0x0000) { if (pos < it->lfn_len) it->lfn_len = pos; break; }
        if (pos >= VFS_NAME_MAX) break;
        it->lfn[pos] = (ch == 0xFFFF) ? 0 : (ch < 0x20 || ch > 0x7E) ? '?' : (char)ch;
    }
    it->lfn_next = (uint8_t)(seq - 1);
    if (it->lfn_next == 0) it->lfn_ok = 1;
}

/* Returns 1 with the next entry, 0 at the end of the directory, <0 on error. */
static int fat_dir_iter_next(fat_dir_iter_t *it, fat_dir_item_t *out) {
    while (it->cluster >= 2) {
        if (it->index >= it->per_cluster) {
            uint32_t next = 0;
            if (fat_next_cluster(it->fat, it->cluster, &next) != VFS_OK) return VFS_ERR_IO;
            if (next < 2) { it->cluster = 0; return 0; }
            if (++it->clusters >= FAT_DIR_MAX_CLUSTERS) {
                serial_puts("[FAT] ERROR: the cluster chain of a directory never ends\n");
                return VFS_ERR_IO;
            }
            if (fat_read_cluster(it->fat, next, it->buf) != 0) return VFS_ERR_IO;
            it->cluster = next;
            it->index = 0;
        }
        uint32_t idx = it->index++;
        fat_dirent_t *de = &((fat_dirent_t *)it->buf)[idx];
        uint8_t first = (uint8_t)de->name[0];
        if (first == 0x00) { it->cluster = 0; return 0; }
        if (first == 0xE5) { fat_lfn_reset(it); continue; }
        if (de->attr == FAT_ATTR_LFN) { fat_lfn_take(it, (const uint8_t *)de, it->cluster, idx); continue; }
        if (de->attr & FAT_ATTR_VOLUME_ID) { fat_lfn_reset(it); continue; }
        
        out->de = *de;
        out->cluster = it->cluster;
        out->index = idx;
        fat_8_3_to_name(de, out->short_name);
        out->slots.count = 0;
        if (it->lfn_ok && it->lfn_len > 0 && fat_lfn_checksum(de) == it->lfn_sum) {
            fat_memcpy(out->name, it->lfn, it->lfn_len);
            out->name[it->lfn_len] = '\0';
            out->slots = it->lfn_slots;
        } else {
            fat_strcpy(out->name, out->short_name, sizeof(out->name));
        }
        out->slots.cl[out->slots.count] = it->cluster;
        out->slots.ix[out->slots.count] = idx;
        out->slots.count++;
        fat_lfn_reset(it);
        return 1;
    }
    return 0;
}

/*
 * Find @name (case-insensitive) in a directory. A file that has a long name is
 * found by that name only, not by its 8.3 alias: System Integrity Protection
 * judges paths by their text, and "/APPLIC~1" would be a way around the rules
 * for "/Applications".
 */
static int fat_dir_lookup(fat_mount_t *fat, uint32_t dir_cluster, const char *name, fat_dir_item_t *out) {
    fat_dir_iter_t it;
    int rc = fat_dir_iter_open(&it, fat, dir_cluster);
    if (rc != VFS_OK) return rc;
    while ((rc = fat_dir_iter_next(&it, out)) > 0) {
        if (fat_ci_eq(out->name, name)) {
            fat_dir_iter_close(&it);
            return VFS_OK;
        }
    }
    fat_dir_iter_close(&it);
    return rc < 0 ? rc : VFS_ERR_NOT_FOUND;
}

/* ============ VFS Operations ============ */

static int fat_vfs_open(vfs_node_t *node, uint32_t mode) {
    (void)mode;
    return VFS_OK;
}

static int fat_vfs_close(vfs_node_t *node) {
    return VFS_OK;
}

static int64_t fat_vfs_read(vfs_node_t *node, void *buffer, uint64_t offset, uint64_t size) {
    if (!node || !node->mount) return VFS_ERR_INVALID;
    
    fat_mount_t *fat = (fat_mount_t *)node->mount->private_data;
    uint32_t first_cluster = (uint32_t)(uintptr_t)node->private_data;
    
    if (offset >= node->size) return 0;
    if (offset + size > node->size) size = node->size - offset;
    
    uint8_t *cluster_buffer = (uint8_t *)kmalloc(fat->bytes_per_cluster);
    if (!cluster_buffer) return VFS_ERR_NO_MEM;
    
    uint64_t bytes_read = 0;
    uint8_t *dst = (uint8_t *)buffer;
    uint32_t cluster = 0;
    
    int io_error = 0;
    
    /* Skip to starting cluster, from where the last call ended if possible */
    uint32_t skip_clusters = offset / fat->bytes_per_cluster;
    uint32_t index = fat_chain_start(fat, first_cluster, skip_clusters, &cluster);
    for (; index < skip_clusters && cluster >= 2; index++) {
        if (fat_next_cluster(fat, cluster, &cluster) != VFS_OK) { io_error = 1; break; }
    }
    
    uint32_t cluster_offset = offset % fat->bytes_per_cluster;
    
    while (!io_error && bytes_read < size && cluster >= 2) {
        /* On a failed read the buffer is not used: nothing stale reaches the caller */
        if (fat_read_cluster(fat, cluster, cluster_buffer) != 0) {
            io_error = 1;
            break;
        }
        
        uint32_t to_copy = fat->bytes_per_cluster - cluster_offset;
        if (to_copy > size - bytes_read) to_copy = size - bytes_read;
        
        fat_memcpy(dst + bytes_read, cluster_buffer + cluster_offset, to_copy);
        bytes_read += to_copy;
        cluster_offset = 0;
        
        if (bytes_read < size) {
            if (fat_next_cluster(fat, cluster, &cluster) != VFS_OK) io_error = 1;
            index++;
        }
    }
    
    /* cluster is 0 when the chain ended early or could not be followed */
    fat_chain_remember(fat, first_cluster, index, cluster);
    kfree(cluster_buffer);
    if (io_error) {
        serial_puts("[FAT] ERROR: read failed (disk I/O error)\n");
        /* Bytes already copied are good; report them, the next read fails */
        if (bytes_read == 0) return VFS_ERR_IO;
    }
    return bytes_read;
}

static int64_t fat_vfs_write(vfs_node_t *node, const void *buffer, uint64_t offset, uint64_t size) {
    if (!node || !node->mount || !buffer || size == 0) return VFS_ERR_INVALID;
    if (node->type == VFS_DIRECTORY) return VFS_ERR_IS_DIR;
    
    fat_mount_t *fat = (fat_mount_t *)node->mount->private_data;
    if (!fat) return VFS_ERR_INVALID;
    if (fat->fat_type != FAT_TYPE_FAT32) return VFS_ERR_READ_ONLY;
    if (offset > 0xFFFFFFFFULL || size > 0xFFFFFFFFULL - offset) return VFS_ERR_NO_SPACE;
    
    uint8_t *cluster_buffer = (uint8_t *)kmalloc(fat->bytes_per_cluster);
    if (!cluster_buffer) return VFS_ERR_NO_MEM;
    
    /* Get or allocate first cluster */
    fat_ext_t ext = { 0, 0, 0 };
    uint32_t first_cluster = (uint32_t)(uintptr_t)node->private_data;
    if (first_cluster < 2) {
        int rc = fat_ext_add(fat, &ext, cluster_buffer, &first_cluster);
        if (rc != VFS_OK) {
            serial_puts(rc == VFS_ERR_NO_SPACE ? "[FAT] Write error: no free clusters\n"
                                               : "[FAT] Write error: cannot allocate a cluster\n");
            kfree(cluster_buffer);
            return rc;
        }
    }
    
    uint64_t bytes_written = 0;
    uint32_t current_cluster = 0;
    uint64_t cluster_offset = offset % fat->bytes_per_cluster;
    int64_t result = 0;
    
    /* Skip to starting cluster, from where the last call ended if possible,
     * extending the chain with zeroed clusters */
    uint32_t skip_clusters = (uint32_t)(offset / fat->bytes_per_cluster);
    uint32_t index = fat_chain_start(fat, first_cluster, skip_clusters, &current_cluster);
    for (; index < skip_clusters; index++) {
        uint32_t next = 0;
        if (fat_next_cluster(fat, current_cluster, &next) != VFS_OK) { result = VFS_ERR_IO; goto out; }
        if (next < 2) {
            if (!ext.head) ext.after = current_cluster;
            result = fat_ext_add(fat, &ext, cluster_buffer, &next);
        }
        if (result != VFS_OK) goto out;
        current_cluster = next;
    }
    
    const uint8_t *src = (const uint8_t *)buffer;
    while (bytes_written < size) {
        uint64_t to_write = fat->bytes_per_cluster - cluster_offset;
        if (to_write > size - bytes_written) to_write = size - bytes_written;
        
        /* Partial cluster: keep the bytes around the written range */
        if (to_write < fat->bytes_per_cluster &&
            fat_read_cluster(fat, current_cluster, cluster_buffer) != 0) {
            result = VFS_ERR_IO;
            break;
        }
        fat_memcpy(cluster_buffer + cluster_offset, src + bytes_written, to_write);
        if (fat_write_cluster(fat, current_cluster, cluster_buffer) != 0) {
            serial_puts("[FAT] Write error: cluster write failed\n");
            result = VFS_ERR_IO;
            break;
        }
        bytes_written += to_write;
        cluster_offset = 0;
        
        if (bytes_written < size) {
            uint32_t next = 0;
            if (fat_next_cluster(fat, current_cluster, &next) != VFS_OK) { result = VFS_ERR_IO; break; }
            if (next < 2) {
                if (!ext.head) ext.after = current_cluster;
                result = fat_ext_add(fat, &ext, cluster_buffer, &next);
            }
            if (result != VFS_OK) break;
            current_cluster = next;
            index++;
        }
    }
    
out:
    if (fat_ext_commit(fat, &ext) != VFS_OK) {
        serial_puts("[FAT] Write error: new clusters could not be added to the file\n");
        kfree(cluster_buffer);
        return VFS_ERR_IO;
    }
    if (ext.head && ext.after < 2) node->private_data = (void *)(uintptr_t)first_cluster;
    /* A write past the end that stored nothing must not make the file longer:
     * the clusters up to @offset may not exist */
    if (bytes_written > 0 && offset + bytes_written > node->size) node->size = offset + bytes_written;
    /* Persist first cluster and size so the data survives a remount */
    int dirent_ok = (fat_update_dirent(fat, node, cluster_buffer) == VFS_OK);
    if (!dirent_ok) {
        serial_puts("[FAT] Write error: directory entry update failed\n");
        if (result == 0) result = VFS_ERR_IO;
    }
    /* Only once the file and its entry are complete: current_cluster is then
     * cluster number index of the file's own chain */
    if (result == 0) fat_chain_remember(fat, first_cluster, index, current_cluster);
    kfree(cluster_buffer);
    if (result != 0) {
        serial_puts("[FAT] ERROR: write stopped early (");
        serial_puts(result == VFS_ERR_IO ? "disk I/O error" : "no space");
        serial_puts(")\n");
    }
    /* Without its directory entry the data cannot be found again: fail */
    if (!dirent_ok) return VFS_ERR_IO;
    if (bytes_written > 0) return (int64_t)bytes_written;   /* partial write */
    return result;
}

/* Zero a cluster from byte @from to its end. */
static int fat_zero_tail(fat_mount_t *fat, uint32_t cluster, uint32_t from, uint8_t *scratch) {
    if (from >= fat->bytes_per_cluster) return VFS_OK;
    if (from > 0 && fat_read_cluster(fat, cluster, scratch) != 0) return VFS_ERR_IO;
    fat_memset(scratch + from, 0, fat->bytes_per_cluster - from);
    return fat_write_cluster(fat, cluster, scratch) == 0 ? VFS_OK : VFS_ERR_IO;
}

/*
 * Shorten a file. The entry gets the new size first and the clusters past
 * it are freed last: a crash in between leaks clusters, never leaves the
 * entry pointing at freed ones. Fails without a change while the chain or
 * the entry cannot be read or written; a later I/O error is reported with
 * the new length already in place.
 */
static int fat_shrink(fat_mount_t *fat, vfs_node_t *node, uint64_t size, uint8_t *scratch) {
    uint32_t first = (uint32_t)(uintptr_t)node->private_data;
    uint64_t old_size = node->size;
    uint32_t last = 0;                  /* last cluster to keep, 0 = none */
    uint32_t drop = first;              /* first cluster to free, < 2 = none */
    
    if (size > 0) {
        uint32_t keep = (uint32_t)((size + fat->bytes_per_cluster - 1) / fat->bytes_per_cluster);
        last = first;
        for (uint32_t i = 1; i < keep && last >= 2; i++) {
            if (fat_next_cluster(fat, last, &last) != VFS_OK) return VFS_ERR_IO;
        }
        if (last < 2) {
            serial_puts("[FAT] ERROR: truncate: the cluster chain is shorter than the file\n");
            return VFS_ERR_IO;
        }
        if (fat_next_cluster(fat, last, &drop) != VFS_OK) return VFS_ERR_IO;
    }
    
    node->size = size;
    if (size == 0) node->private_data = (void *)(uintptr_t)0;
    int rc = fat_update_dirent(fat, node, scratch);
    if (rc != VFS_OK) {
        node->size = old_size;
        node->private_data = (void *)(uintptr_t)first;
        return rc;
    }
    if (fat->keep_clusters && drop >= 2) {
        /* Another name may still use them, see fat_settle_move() */
        serial_puts("[FAT] Truncate: clusters stay allocated, an interrupted move is not settled\n");
        drop = 0;
    }
    if ((last >= 2 || drop >= 2) && fat_barrier(fat) != VFS_OK) return VFS_ERR_IO;
    
    if (last >= 2) {
        /* What was cut off must not come back when the file grows again */
        uint32_t tail = (uint32_t)(size % fat->bytes_per_cluster);
        if (tail && fat_zero_tail(fat, last, tail, scratch) != VFS_OK) {
            serial_puts("[FAT] ERROR: truncate: cannot clear the last cluster\n");
            rc = VFS_ERR_IO;
        }
        if (drop >= 2 && fat_set_entry(fat, last, 0x0FFFFFFF) != 0) {
            serial_puts("[FAT] ERROR: truncate: cannot end the cluster chain\n");
            return VFS_ERR_IO;          /* still linked: freeing it would corrupt the file */
        }
        if (drop >= 2 && fat_barrier(fat) != VFS_OK) return VFS_ERR_IO;
    }
    if (drop >= 2 && fat_free_chain(fat, drop) != 0) {
        serial_puts("[FAT] Truncate: freeing cluster chain failed (clusters leaked)\n");
    }
    return rc;
}

/*
 * Lengthen a file with zeros. The new clusters are taken and zeroed as a
 * chain of their own and linked only when all of them exist, so running
 * out of space or a failed write leaves the file as it was.
 */
static int fat_grow(fat_mount_t *fat, vfs_node_t *node, uint64_t size, uint8_t *scratch) {
    const uint32_t bpc = fat->bytes_per_cluster;
    uint32_t first = (uint32_t)(uintptr_t)node->private_data;
    uint64_t old_size = node->size;
    uint32_t need = (uint32_t)((size + bpc - 1) / bpc);
    uint32_t old_index = (uint32_t)(old_size / bpc);    /* cluster holding the old end */
    
    /* How much of the chain exists already, and where the old end is */
    uint32_t have = 0, last = 0, at_end = 0;
    for (uint32_t c = first; c >= 2 && have < need; ) {
        if (have == old_index) at_end = c;
        last = c;
        have++;
        if (fat_next_cluster(fat, c, &c) != VFS_OK) return VFS_ERR_IO;
    }
    if (have < old_index) {
        serial_puts("[FAT] ERROR: truncate: the cluster chain is shorter than the file\n");
        return VFS_ERR_IO;
    }
    
    uint32_t free_clusters = 0;
    int rc = fat_count_free(fat, &free_clusters);
    if (rc != VFS_OK) return rc;
    if (need - have > free_clusters) return VFS_ERR_NO_SPACE;
    
    fat_ext_t ext = { last, 0, 0 };
    for (uint32_t i = have; i < need; i++) {
        uint32_t c = 0;
        rc = fat_ext_add(fat, &ext, scratch, &c);
        if (rc != VFS_OK) {
            if (ext.head && fat_free_chain(fat, ext.head) != 0) {
                serial_puts("[FAT] Truncate: undo failed (clusters leaked)\n");
            }
            return rc;
        }
    }
    
    /* Clear from the old end through the clusters the file already had */
    uint32_t from = (uint32_t)(old_size % bpc);
    for (uint32_t c = at_end, i = old_index; rc == VFS_OK && c >= 2 && i < have; i++) {
        rc = fat_zero_tail(fat, c, from, scratch);
        from = 0;
        if (rc == VFS_OK) rc = fat_next_cluster(fat, c, &c);
    }
    if (rc != VFS_OK) {
        if (ext.head && fat_free_chain(fat, ext.head) != 0) {
            serial_puts("[FAT] Truncate: undo failed (clusters leaked)\n");
        }
        return rc;
    }
    
    rc = fat_ext_commit(fat, &ext);
    if (rc != VFS_OK) return rc;
    if (ext.head && last < 2) node->private_data = (void *)(uintptr_t)ext.head;
    node->size = size;
    rc = fat_update_dirent(fat, node, scratch);
    if (rc == VFS_OK) return VFS_OK;
    
    /* Undo: the old length, the old chain, and the new clusters free again.
     * The new size may be on the disk after all, so the clusters are freed
     * only when the old one is known to be back. */
    node->size = old_size;
    node->private_data = (void *)(uintptr_t)first;
    if (fat_update_dirent(fat, node, scratch) != VFS_OK || fat_barrier(fat) != VFS_OK ||
        (ext.head && last >= 2 && (fat_set_entry(fat, last, 0x0FFFFFFF) != 0 || fat_barrier(fat) != VFS_OK)) ||
        (ext.head && fat_free_chain(fat, ext.head) != 0)) {
        serial_puts("[FAT] Truncate: undo failed (unused clusters stay allocated)\n");
    }
    return rc;
}

/* Set a file's length (ftruncate, O_TRUNC). FAT32 only, like write. */
static int fat_vfs_truncate(vfs_node_t *node, uint64_t size) {
    if (!node || !node->mount) return VFS_ERR_INVALID;
    if (node->type == VFS_DIRECTORY) return VFS_ERR_IS_DIR;
    fat_mount_t *fat = (fat_mount_t *)node->mount->private_data;
    if (!fat) return VFS_ERR_INVALID;
    if (fat->fat_type != FAT_TYPE_FAT32) return VFS_ERR_READ_ONLY;
    if (size > 0xFFFFFFFFULL) return VFS_ERR_FBIG;      /* the size field is 32 bits */
    if (size == node->size && size > 0) return VFS_OK;
    
    uint8_t *scratch = (uint8_t *)kmalloc(fat->bytes_per_cluster);
    if (!scratch) return VFS_ERR_NO_MEM;
    int rc = size > node->size ? fat_grow(fat, node, size, scratch)
                               : fat_shrink(fat, node, size, scratch);
    kfree(scratch);
    return rc;
}

/* Another open node of the same file was written or resized. */
static void fat_vfs_refresh(vfs_node_t *dst, const vfs_node_t *src) {
    dst->size = src->size;
    dst->private_data = src->private_data;      /* first cluster */
}

static int fat_dir_lookup_settled(fat_mount_t *fat, uint32_t dir_cluster, const char *name,
                                  int strict, fat_dir_item_t *out);
static vfs_node_t *fat_vfs_finddir(vfs_node_t *dir, const char *name);
static int fat_vfs_readdir(vfs_node_t *dir, vfs_dirent_t *entries, uint32_t count, uint32_t *read);

/* ============ Name Handling ============ */

static int fat_short_char_ok(char c) {
    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return 1;
    switch (c) {
        case '!': case '#': case '$': case '%': case '&': case '\'': case '(': case ')':
        case '-': case '@': case '^': case '_': case '`': case '{': case '}': case '~':
            return 1;
    }
    return 0;
}

/*
 * Validate a name for a new directory entry. Printable ASCII only, no
 * path separators or characters FAT forbids, no trailing dot or space.
 */
static int fat_name_valid(const char *name) {
    int len = 0;
    for (const char *p = name; *p; p++, len++) {
        char c = *p;
        if (c < 0x20 || c > 0x7E) return 0;
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|') return 0;
    }
    if (len == 0 || len > VFS_NAME_MAX) return 0;
    if (name[len - 1] == '.' || name[len - 1] == ' ') return 0;
    if (fat_ci_eq(name, ".") || fat_ci_eq(name, "..")) return 0;
    return 1;
}

/*
 * If @name (upper-cased) is a valid 8.3 name, fill name8/ext3 and return 1.
 * *exact is set when the name has no lower-case letters, so the 8.3 entry
 * alone reproduces it and no long-name entries are needed.
 */
static int fat_as_short(const char *name, char *name8, char *ext3, int *exact) {
    const char *dot = NULL;
    int base = 0, ext = 0;
    *exact = 1;
    for (int i = 0; i < 8; i++) name8[i] = ' ';
    for (int i = 0; i < 3; i++) ext3[i] = ' ';
    for (const char *p = name; *p; p++) {
        if (*p == '.') { if (dot) return 0; dot = p; continue; }
        char c = *p;
        if (c >= 'a' && c <= 'z') { c = (char)(c - 'a' + 'A'); *exact = 0; }
        if (!fat_short_char_ok(c)) return 0;
        if (!dot) { if (base >= 8) return 0; name8[base++] = c; }
        else      { if (ext >= 3) return 0; ext3[ext++] = c; }
    }
    if (base == 0) return 0;
    if (dot && ext == 0) return 0;
    if ((uint8_t)name8[0] == 0xE5) name8[0] = 0x05;
    return 1;
}

/* Does an entry with this raw 8.3 name exist in the directory? */
static int fat_short_exists(fat_mount_t *fat, uint32_t dir_cluster, const char *name8, const char *ext3) {
    fat_dir_iter_t it;
    fat_dir_item_t item;
    if (fat_dir_iter_open(&it, fat, dir_cluster) != VFS_OK) return -1;
    int rc, found = 0;
    while ((rc = fat_dir_iter_next(&it, &item)) > 0) {
        int same = 1;
        for (int i = 0; i < 8 && same; i++) if (item.de.name[i] != name8[i]) same = 0;
        for (int i = 0; i < 3 && same; i++) if (item.de.ext[i] != ext3[i]) same = 0;
        if (same) { found = 1; break; }
    }
    fat_dir_iter_close(&it);
    return rc < 0 ? -1 : found;
}

/* Build a unique BASE~N.EXT alias for a long name. */
static int fat_make_alias(fat_mount_t *fat, uint32_t dir_cluster, const char *name, char *name8, char *ext3) {
    const char *dot = NULL;
    for (const char *p = name; *p; p++) if (*p == '.') dot = p;
    if (dot == name) dot = NULL;                        /* ".profile": no extension */
    
    char base[8];
    int nb = 0;
    for (const char *p = name; *p && p != dot && nb < 8; p++) {
        char c = *p;
        if (c == ' ' || c == '.') continue;
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        base[nb++] = fat_short_char_ok(c) ? c : '_';
    }
    if (nb == 0) base[nb++] = '_';
    
    for (int i = 0; i < 3; i++) ext3[i] = ' ';
    if (dot) {
        int ne = 0;
        for (const char *p = dot + 1; *p && ne < 3; p++) {
            char c = *p;
            if (c == ' ' || c == '.') continue;
            if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
            ext3[ne++] = fat_short_char_ok(c) ? c : '_';
        }
    }
    
    for (int n = 1; n <= 9999; n++) {
        char tail[6];
        int nt = 0;
        char digits[5];
        int nd = 0;
        for (int v = n; v > 0; v /= 10) digits[nd++] = (char)('0' + v % 10);
        tail[nt++] = '~';
        while (nd > 0) tail[nt++] = digits[--nd];
        int keep = nb < 8 - nt ? nb : 8 - nt;
        for (int i = 0; i < 8; i++) name8[i] = ' ';
        for (int i = 0; i < keep; i++) name8[i] = base[i];
        for (int i = 0; i < nt; i++) name8[keep + i] = tail[i];
        if ((uint8_t)name8[0] == 0xE5) name8[0] = 0x05;
        int ex = fat_short_exists(fat, dir_cluster, name8, ext3);
        if (ex < 0) return VFS_ERR_IO;
        if (!ex) return VFS_OK;
    }
    return VFS_ERR_EXIST;
}

/*
 * Find @count consecutive free entries in a directory, extending it with
 * zeroed clusters when needed. Slot positions go to cl[]/ix[].
 */
static int fat_dir_find_slots(fat_mount_t *fat, uint32_t dir_cluster, uint32_t count,
                              uint32_t *cl, uint32_t *ix, uint8_t *buf) {
    uint32_t per = fat->bytes_per_cluster / sizeof(fat_dirent_t);
    uint32_t run = 0;
    uint32_t cluster = dir_cluster;
    uint32_t guard = 0;
    
    while (guard++ < 65536) {
        if (fat_read_cluster(fat, cluster, buf) != 0) return VFS_ERR_IO;
        fat_dirent_t *de = (fat_dirent_t *)buf;
        for (uint32_t i = 0; i < per; i++) {
            uint8_t f = (uint8_t)de[i].name[0];
            if (f == 0x00 || f == 0xE5) {
                cl[run] = cluster;
                ix[run] = i;
                if (++run == count) return VFS_OK;
            } else {
                run = 0;
            }
        }
        uint32_t next = 0;
        if (fat_next_cluster(fat, cluster, &next) != VFS_OK) return VFS_ERR_IO;
        if (next < 2) {
            /* The zeroed cluster must be on the media before the chain
             * reaches it: old data would read as directory entries */
            int rc = fat_alloc_linked(fat, 0, buf, &next);
            if (rc != VFS_OK) return rc;
            if (fat_barrier(fat) != VFS_OK || fat_set_entry(fat, cluster, next) != 0) {
                fat_set_entry(fat, next, FAT32_FREE);
                return VFS_ERR_IO;
            }
        }
        cluster = next;
    }
    return VFS_ERR_NO_SPACE;
}

/* 1 when the slots of one name are not all in one disk sector. A sector is
 * written whole, so slots that share one can never be seen half changed. */
static int fat_slots_split(fat_mount_t *fat, const uint32_t *cl, const uint32_t *ix, uint32_t count) {
    uint32_t per_sector = fat->bytes_per_sector / sizeof(fat_dirent_t);
    for (uint32_t i = 1; i < count; i++) {
        if (cl[i] != cl[0] || ix[i] / per_sector != ix[0] / per_sector) return 1;
    }
    return 0;
}

/*
 * Mark every slot of a name deleted, the 8.3 entry first: long-name slots
 * without their 8.3 entry are ignored, while an 8.3 entry without them
 * would show the file under its short alias.
 *
 * VFS_OK means the name is gone. Long-name slots that could not be erased
 * after that only waste their place, so they are logged and not an error: a
 * rename that undid itself for them would lose both names. @slots without
 * an 8.3 entry (a half-written name) works the same way.
 */
static int fat_dir_erase(fat_mount_t *fat, const fat_slots_t *slots) {
    static const uint8_t deleted = 0xE5;
    int split = fat_slots_split(fat, slots->cl, slots->ix, slots->count);
    for (uint32_t k = slots->count; k > 0; k--) {
        uint32_t i = k - 1;
        int is_last = (k == slots->count);
        if (split && k + 1 == slots->count && fat_barrier(fat) != VFS_OK) {
            serial_puts("[FAT] Unused long-name slots left in a directory\n");
            return VFS_OK;
        }
        if (fat_dir_edit(fat, slots->cl[i], slots->ix[i], 0, &deleted, 1) != VFS_OK) {
            if (is_last) return VFS_ERR_IO;
            serial_puts("[FAT] Unused long-name slot left in a directory\n");
        }
    }
    return VFS_OK;
}

/*
 * fat_dir_add_entry - Write @name into a directory.
 * @tmpl:  the 8.3 entry to store (attr, first cluster, size, dates); its
 *         name and ext are filled in here.
 * @skip_cl/@skip_ix: an existing 8.3 entry that may carry the same name
 *         (a case-only rename); 0/0 for none.
 * @out:   where the new slots went, so the caller can undo the write.
 */
static int fat_dir_add_entry(fat_mount_t *fat, uint32_t dir_cluster, const char *name,
                             fat_dirent_t *tmpl, uint32_t skip_cl, uint32_t skip_ix,
                             fat_slots_t *out, uint8_t *buf) {
    if (!fat_name_valid(name)) return VFS_ERR_INVALID;
    out->count = 0;
    
    fat_dir_item_t existing;
    int rc = fat_dir_lookup(fat, dir_cluster, name, &existing);
    if (rc == VFS_OK && !(skip_cl >= 2 && existing.cluster == skip_cl && existing.index == skip_ix)) {
        return VFS_ERR_EXIST;
    }
    if (rc != VFS_OK && rc != VFS_ERR_NOT_FOUND) return rc;
    
    /* Short entry: the name itself when it fits 8.3, else a BASE~N alias */
    char name8[8], ext3[3];
    int exact = 0;
    int need_lfn = 1;
    if (fat_as_short(name, name8, ext3, &exact)) {
        int ex = fat_short_exists(fat, dir_cluster, name8, ext3);
        if (ex < 0) return VFS_ERR_IO;
        if (!ex) need_lfn = !exact;
        else if ((rc = fat_make_alias(fat, dir_cluster, name, name8, ext3)) != VFS_OK) return rc;
    } else if ((rc = fat_make_alias(fat, dir_cluster, name, name8, ext3)) != VFS_OK) {
        return rc;
    }
    
    uint32_t len = 0;
    while (name[len]) len++;
    uint32_t nlfn = need_lfn ? (len + 12) / 13 : 0;
    if (nlfn + 1 > FAT_MAX_SLOTS) return VFS_ERR_INVALID;
    
    rc = fat_dir_find_slots(fat, dir_cluster, nlfn + 1, out->cl, out->ix, buf);
    if (rc != VFS_OK) return rc;
    
    fat_memcpy(tmpl->name, name8, 8);
    fat_memcpy(tmpl->ext, ext3, 3);
    
    /* Long-name entries, highest sequence first, then the 8.3 entry */
    uint8_t sum = fat_lfn_checksum(tmpl);
    uint32_t written = 0;
    for (uint32_t k = 0; k < nlfn && rc == VFS_OK; k++) {
        uint32_t seq = nlfn - k;
        uint8_t raw[32];
        fat_memset(raw, 0, sizeof(raw));
        raw[0] = (uint8_t)(seq | (k == 0 ? 0x40 : 0));
        raw[11] = FAT_ATTR_LFN;
        raw[13] = sum;
        for (int c = 0; c < 13; c++) {
            uint32_t pos = (seq - 1) * 13 + (uint32_t)c;
            uint16_t ch = pos < len ? (uint8_t)name[pos] : (pos == len ? 0x0000 : 0xFFFF);
            raw[k_lfn_off[c]] = (uint8_t)(ch & 0xFF);
            raw[k_lfn_off[c] + 1] = (uint8_t)(ch >> 8);
        }
        rc = fat_dir_edit(fat, out->cl[k], out->ix[k], 0, raw, sizeof(raw));
        if (rc == VFS_OK) written++;
    }
    /* The 8.3 entry makes the name exist, so it goes to the media last */
    if (rc == VFS_OK && nlfn > 0 && fat_slots_split(fat, out->cl, out->ix, nlfn + 1)) {
        rc = fat_barrier(fat);
    }
    if (rc == VFS_OK) rc = fat_dir_edit(fat, out->cl[nlfn], out->ix[nlfn], 0, tmpl, sizeof(*tmpl));
    
    if (rc != VFS_OK) {
        /* Leave nothing half-made: mark any written long-name slots deleted */
        out->count = written;
        fat_dir_erase(fat, out);
        out->count = 0;
        return rc;
    }
    out->count = nlfn + 1;
    return VFS_OK;
}

/* Create file or directory in FAT filesystem (long names supported) */
static int fat_vfs_create(vfs_node_t *parent, const char *name, vfs_type_t type, uint32_t mode) {
    if (!parent || !name || !parent->mount) return VFS_ERR_INVALID;
    if (parent->type != VFS_DIRECTORY) return VFS_ERR_NOT_DIR;
    (void)mode; /* FAT doesn't use Unix modes */
    
    fat_mount_t *fat = (fat_mount_t *)parent->mount->private_data;
    if (!fat) return VFS_ERR_INVALID;
    if (fat->fat_type != FAT_TYPE_FAT32) return VFS_ERR_READ_ONLY;
    if (!fat_name_valid(name)) return VFS_ERR_INVALID;
    
    uint32_t dir_cluster = fat_node_cluster(fat, parent);
    if (dir_cluster < 2) return VFS_ERR_INVALID;
    
    uint8_t *buf = (uint8_t *)kmalloc(fat->bytes_per_cluster);
    if (!buf) return VFS_ERR_NO_MEM;
    
    fat_dirent_t entry;
    fat_memset(&entry, 0, sizeof(entry));
    /* No RTC date plumbing here yet: use the FAT epoch, 1980-01-01, which
     * unlike an all-zero date is a valid FAT date. */
    entry.create_date = entry.modify_date = entry.access_date = FAT_DATE_EPOCH;
    
    /* Refuse an existing name before allocating a directory cluster */
    fat_dir_item_t existing;
    int rc = fat_dir_lookup_settled(fat, dir_cluster, name, 1, &existing);
    if (rc == VFS_OK) { kfree(buf); return VFS_ERR_EXIST; }
    if (rc != VFS_ERR_NOT_FOUND) { kfree(buf); return rc; }
    
    uint32_t data_cluster = 0;
    if (type == VFS_DIRECTORY) {
        entry.attr = FAT_ATTR_DIRECTORY;
        rc = fat_alloc_linked(fat, 0, buf, &data_cluster);
        if (rc != VFS_OK) { kfree(buf); return rc; }
        /* "." and ".." entries; ".." is 0 when the parent is the root */
        fat_dirent_t *de = (fat_dirent_t *)buf;
        fat_memset(buf, 0, fat->bytes_per_cluster);
        fat_memset(de[0].name, ' ', 11);
        de[0].name[0] = '.';
        de[0].attr = FAT_ATTR_DIRECTORY;
        de[0].create_date = de[0].modify_date = de[0].access_date = FAT_DATE_EPOCH;
        de[0].first_cluster_lo = data_cluster & 0xFFFF;
        de[0].first_cluster_hi = (data_cluster >> 16) & 0xFFFF;
        fat_memset(de[1].name, ' ', 11);
        de[1].name[0] = '.';
        de[1].name[1] = '.';
        de[1].attr = FAT_ATTR_DIRECTORY;
        de[1].create_date = de[1].modify_date = de[1].access_date = FAT_DATE_EPOCH;
        uint32_t up = (dir_cluster == fat->root_cluster) ? 0 : dir_cluster;
        de[1].first_cluster_lo = up & 0xFFFF;
        de[1].first_cluster_hi = (up >> 16) & 0xFFFF;
        /* On the media before a name points at it, see fat_barrier() */
        if (fat_write_cluster(fat, data_cluster, buf) != 0 || fat_barrier(fat) != VFS_OK) {
            fat_free_chain(fat, data_cluster);
            kfree(buf);
            return VFS_ERR_IO;
        }
        entry.first_cluster_lo = data_cluster & 0xFFFF;
        entry.first_cluster_hi = (data_cluster >> 16) & 0xFFFF;
    } else {
        /* Files start with no clusters (allocated on first write) */
        entry.attr = FAT_ATTR_ARCHIVE;
    }
    
    fat_slots_t slots;
    rc = fat_dir_add_entry(fat, dir_cluster, name, &entry, 0, 0, &slots, buf);
    if (rc != VFS_OK) {
        if (data_cluster >= 2) fat_free_chain(fat, data_cluster);
        kfree(buf);
        serial_puts("[FAT] Create failed: ");
        fs_log_name(name);
        serial_puts("\n");
        return rc;
    }
    
    kfree(buf);
    serial_puts(type == VFS_DIRECTORY ? "[FAT] Created directory: " : "[FAT] Created file: ");
    fs_log_name(name);
    serial_puts("\n");
    return VFS_OK;
}

static int fat_is_dot_entry(const fat_dirent_t *de) {
    return de->name[0] == '.' &&
           (de->name[1] == ' ' || (de->name[1] == '.' && de->name[2] == ' '));
}

static uint32_t fat_entry_cluster(const fat_dirent_t *de) {
    return ((uint32_t)de->first_cluster_hi << 16) | de->first_cluster_lo;
}

/* 1 if the directory holds nothing but "." and "..", 0 if not, <0 on error. */
static int fat_dir_is_empty(fat_mount_t *fat, uint32_t dir_cluster) {
    fat_dir_iter_t it;
    fat_dir_item_t item;
    int rc = fat_dir_iter_open(&it, fat, dir_cluster);
    if (rc != VFS_OK) return rc;
    int empty = 1;
    while ((rc = fat_dir_iter_next(&it, &item)) > 0) {
        if (!fat_is_dot_entry(&item.de)) { empty = 0; break; }
    }
    fat_dir_iter_close(&it);
    return rc < 0 ? rc : empty;
}

/* Cluster of the parent of directory @dir_cluster, read from its ".." entry. */
static uint32_t fat_dir_parent(fat_mount_t *fat, uint32_t dir_cluster, uint8_t *buf) {
    if (fat_read_cluster(fat, dir_cluster, buf) != 0) return 0;
    fat_dirent_t *de = (fat_dirent_t *)buf;
    if (de[1].name[0] != '.' || de[1].name[1] != '.') return 0;
    uint32_t up = fat_entry_cluster(&de[1]);
    return up < 2 ? fat->root_cluster : up;
}

/* Point the ".." entry of directory @dir_cluster at @parent_cluster. */
static int fat_dir_set_parent(fat_mount_t *fat, uint32_t dir_cluster, uint32_t parent_cluster,
                              uint8_t *buf) {
    if (fat_read_cluster(fat, dir_cluster, buf) != 0) return VFS_ERR_IO;
    fat_dirent_t *de = (fat_dirent_t *)buf;
    if (de[1].name[0] != '.' || de[1].name[1] != '.') return VFS_ERR_IO;
    uint32_t up = (parent_cluster == fat->root_cluster) ? 0 : parent_cluster;
    de[1].first_cluster_lo = up & 0xFFFF;
    de[1].first_cluster_hi = (up >> 16) & 0xFFFF;
    return fat_write_cluster(fat, dir_cluster, buf) == 0 ? VFS_OK : VFS_ERR_IO;
}

/*
 * Whether another name in directory @dir_cluster has the same first
 * cluster as @item. Only a rename that was cut between writing the new
 * name and erasing the old one left that behind, before such names were
 * marked (fat_settle_move). FAT has no hard links.
 * Returns 1, 0 or a negative VFS error.
 */
static int fat_dir_has_twin(fat_mount_t *fat, uint32_t dir_cluster, const fat_dir_item_t *item) {
    uint32_t first = fat_entry_cluster(&item->de);
    if (first < 2) return 0;               /* an empty file owns no clusters */
    fat_dir_iter_t it;
    fat_dir_item_t other;
    int rc = fat_dir_iter_open(&it, fat, dir_cluster);
    if (rc != VFS_OK) return rc;
    int twin = 0;
    while ((rc = fat_dir_iter_next(&it, &other)) > 0) {
        if (fat_is_dot_entry(&other.de)) continue;
        if (other.cluster == item->cluster && other.index == item->index) continue;
        if (fat_entry_cluster(&other.de) == first) { twin = 1; break; }
    }
    fat_dir_iter_close(&it);
    return rc < 0 ? rc : twin;
}

/* ============ Interrupted Moves ============ */

/*
 * While a file or folder is renamed or moved, two entries can point at one
 * cluster chain. FAT has no hard links, so using one of them as a file of its
 * own (deleting or emptying it) would free clusters the other still uses.
 * Both entries therefore carry a mark in the reserved byte until the move is
 * over. The order on the media, each step flushed before the next:
 *   1. the old entry is marked LEAVING;
 *   2. the new entry is written, marked ARRIVING (and ".." of a folder set);
 *   3. the old entry is erased;
 *   4. the mark on the new entry is cleared.
 * So whenever two entries share a chain, both are marked. A marked entry found
 * later means the power went in between or the disk failed. fat_settle_move()
 * then ends the move before anything uses the entry: while the old entry is
 * there the move has not happened and the new one is erased; without the old
 * entry it has. A rename that reported an error therefore never takes effect
 * later. Nothing is searched for at mount.
 *
 * Bits 3 and 4 of the byte belong to Windows (lower-case 8.3 names) and are
 * kept. Other systems ignore these two bits.
 * An empty file owns no clusters and is moved without marks.
 */
#define FAT_MOVE_LEAVING  0x40
#define FAT_MOVE_ARRIVING 0x80
#define FAT_MOVE_MASK     (FAT_MOVE_LEAVING | FAT_MOVE_ARRIVING)

/* Set the move mark of @item, on the disk and in memory. @mark 0 clears it. */
static int fat_set_move_mark(fat_mount_t *fat, fat_dir_item_t *item, uint8_t mark) {
    uint8_t value = (uint8_t)((item->de.nt_reserved & ~FAT_MOVE_MASK) | mark);
    int rc = fat_dir_edit(fat, item->cluster, item->index, __builtin_offsetof(fat_dirent_t, nt_reserved), &value, 1);
    if (rc == VFS_OK) item->de.nt_reserved = value;
    return rc;
}

/*
 * Find the entry with move mark @mark and first cluster @first anywhere on
 * the volume, looking in @start_dir first. Sets *out and *out_dir.
 * Returns VFS_OK, VFS_ERR_NOT_FOUND, or an error when a directory cannot be
 * read: the entry may then be in it.
 */
static int fat_find_moving(fat_mount_t *fat, uint32_t start_dir, uint8_t mark, uint32_t first,
                           fat_dir_item_t *out, uint32_t *out_dir) {
    uint32_t cap = 64, count = 0;
    uint32_t *dirs = (uint32_t *)kmalloc(cap * sizeof(uint32_t));   /* every directory seen */
    if (!dirs) return VFS_ERR_NO_MEM;
    dirs[count++] = start_dir;
    if (start_dir != fat->root_cluster) dirs[count++] = fat->root_cluster;
    
    int rc = VFS_ERR_NOT_FOUND;
    for (uint32_t d = 0; d < count && rc == VFS_ERR_NOT_FOUND; d++) {
        fat_dir_iter_t it;
        int more = fat_dir_iter_open(&it, fat, dirs[d]);
        if (more != VFS_OK) { rc = more; break; }
        while ((more = fat_dir_iter_next(&it, out)) > 0) {
            if (fat_is_dot_entry(&out->de)) continue;
            uint32_t c = fat_entry_cluster(&out->de);
            if (c == first && (out->de.nt_reserved & FAT_MOVE_MASK) == mark) {
                *out_dir = dirs[d];
                rc = VFS_OK;
                break;
            }
            if (!(out->de.attr & FAT_ATTR_DIRECTORY) || c < 2 || c >= fat->total_clusters + 2) continue;
            /* Each directory once: a moving folder has two entries, and a
             * damaged volume may hold a folder that contains itself */
            uint32_t k = 0;
            while (k < count && dirs[k] != c) k++;
            if (k < count) continue;
            if (count == cap) {
                uint32_t *bigger = (uint32_t *)kmalloc((uint64_t)cap * 2 * sizeof(uint32_t));
                if (!bigger) { rc = VFS_ERR_NO_MEM; break; }
                fat_memcpy(bigger, dirs, cap * sizeof(uint32_t));
                kfree(dirs);
                dirs = bigger;
                cap *= 2;
            }
            dirs[count++] = c;
        }
        fat_dir_iter_close(&it);
        if (more < 0) rc = more;
    }
    kfree(dirs);
    return rc;
}

/*
 * fat_settle_move - End the move that was interrupted at @item, a marked
 * entry of directory @dir_cluster. With both names there the new one is
 * erased; with one name left the file keeps it. A cut in here changes
 * nothing: the marks are cleared last and the next use starts again.
 *
 * Sets *gone when @item is the name that does not count (erased, or to be
 * erased when the disk works again).
 * Returns VFS_OK when at most one name is left. The mark may still be there
 * if the disk refused to clear it: that is harmless, since nothing frees a
 * cluster without a flush, which also puts the erased name on the media.
 * On an error (logged) both names may still be there. From then on this mount
 * frees no clusters (fat->keep_clusters), so the file can still be read and
 * written without harm; deleting or renaming it is refused.
 */
static int fat_settle_move(fat_mount_t *fat, uint32_t dir_cluster, fat_dir_item_t *item, int *gone) {
    int leaving = (item->de.nt_reserved & FAT_MOVE_LEAVING) != 0;
    uint32_t first = fat_entry_cluster(&item->de);
    fat_dir_item_t twin;
    uint32_t twin_dir = 0;
    *gone = 0;
    int rc = VFS_ERR_NOT_FOUND;
    if (first >= 2) {
        rc = fat_find_moving(fat, dir_cluster, leaving ? FAT_MOVE_ARRIVING : FAT_MOVE_LEAVING,
                             first, &twin, &twin_dir);
    }
    if (rc != VFS_OK && rc != VFS_ERR_NOT_FOUND) {
        fat->keep_clusters = 1;
        serial_puts("[FAT] ERROR: cannot look for the other name of an interrupted move: ");
        fs_log_name(item->name);
        serial_puts("\n");
        return rc;
    }
    int both = rc == VFS_OK;
    *gone = both && !leaving;
    fat_dir_item_t *keep = *gone ? &twin : item;
    fat_dir_item_t *drop = *gone ? item : &twin;            /* only with both */
    uint32_t keep_dir = *gone ? twin_dir : dir_cluster;
    
    rc = VFS_OK;
    if ((keep->de.attr & FAT_ATTR_DIRECTORY) && first >= 2) {
        uint8_t *buf = (uint8_t *)kmalloc(fat->bytes_per_cluster);
        rc = buf ? fat_dir_set_parent(fat, first, keep_dir, buf) : VFS_ERR_NO_MEM;
        if (buf) kfree(buf);
    }
    if (rc == VFS_OK && both) rc = fat_dir_erase(fat, &drop->slots);
    if (rc != VFS_OK) {
        fat->keep_clusters = 1;
        serial_puts("[FAT] ERROR: cannot end an interrupted move of: ");
        fs_log_name(keep->name);
        serial_puts("\n");
        return rc;
    }
    if (fat_barrier(fat) != VFS_OK || fat_set_move_mark(fat, keep, 0) != VFS_OK) {
        serial_puts("[FAT] Move mark left on an entry (cleared on the next use)\n");
    }
    serial_puts(both ? "[FAT] Took back an interrupted move, the file is still: "
                     : "[FAT] Ended an interrupted move of: ");
    fs_log_name(keep->name);
    serial_puts("\n");
    return VFS_OK;
}

/*
 * fat_dir_lookup() for an entry that is going to be used: an interrupted move
 * is ended first, and VFS_ERR_NOT_FOUND is also returned for the new name of
 * one that did not happen. When it cannot be ended: an error with @strict (the
 * name is going to change), else the entry as it is, to read and write.
 */
static int fat_dir_lookup_settled(fat_mount_t *fat, uint32_t dir_cluster, const char *name,
                                  int strict, fat_dir_item_t *out) {
    int rc = fat_dir_lookup(fat, dir_cluster, name, out);
    if (rc != VFS_OK || !(out->de.nt_reserved & FAT_MOVE_MASK) || fat_is_dot_entry(&out->de)) return rc;
    int gone = 0;
    rc = fat_settle_move(fat, dir_cluster, out, &gone);
    if (rc == VFS_OK) return fat_dir_lookup(fat, dir_cluster, name, out);
    if (strict) return rc;
    return gone ? VFS_ERR_NOT_FOUND : VFS_OK;
}

/*
 * fat_vfs_unlink - Delete a file or an empty directory.
 * The name's slots are marked deleted, on the media, before the data
 * clusters are freed, so a crash in between leaks space instead of leaving
 * an entry that points at free clusters. Read-only files are refused.
 *
 * An interrupted move is ended first (fat_settle_move). Volumes written before
 * moves were marked may still hold two unmarked names of one file in one
 * directory; deleting one of those removes only the name, also when it is a
 * directory with content: the clusters, and what is in the directory, belong
 * to the name that stays.
 */
static int fat_vfs_unlink(vfs_node_t *parent, const char *name) {
    if (!parent || !name || !parent->mount) return VFS_ERR_INVALID;
    if (parent->type != VFS_DIRECTORY) return VFS_ERR_NOT_DIR;
    fat_mount_t *fat = (fat_mount_t *)parent->mount->private_data;
    if (!fat) return VFS_ERR_INVALID;
    if (fat->fat_type != FAT_TYPE_FAT32) return VFS_ERR_READ_ONLY;
    
    uint32_t dir_cluster = fat_node_cluster(fat, parent);
    if (dir_cluster < 2) return VFS_ERR_INVALID;
    
    fat_dir_item_t item;
    int rc = fat_dir_lookup_settled(fat, dir_cluster, name, 1, &item);
    if (rc != VFS_OK) return rc;
    if (fat_is_dot_entry(&item.de)) return VFS_ERR_INVALID;
    if (item.de.attr & FAT_ATTR_READ_ONLY) return VFS_ERR_READ_ONLY;
    
    uint32_t first = fat_entry_cluster(&item.de);
    int twin = fat_dir_has_twin(fat, dir_cluster, &item);
    if (twin < 0) return twin;
    if ((item.de.attr & FAT_ATTR_DIRECTORY) && !twin) {
        if (first < 2 || first == fat->root_cluster) return VFS_ERR_INVALID;
        int empty = fat_dir_is_empty(fat, first);
        if (empty < 0) return empty;
        if (!empty) return VFS_ERR_NOT_EMPTY;
    }
    
    rc = fat_dir_erase(fat, &item.slots);
    if (rc != VFS_OK) {
        serial_puts("[FAT] Delete failed while erasing entry: ");
        fs_log_name(name);
        serial_puts("\n");
        return rc;
    }
    if (twin) {
        serial_puts("[FAT] Removed the second name an interrupted rename left: ");
        fs_log_name(name);
        serial_puts("\n");
        return VFS_OK;
    }
    if (first >= 2 && fat->keep_clusters) {
        serial_puts("[FAT] Delete: clusters stay allocated, an interrupted move is not settled\n");
    } else if (first >= 2) {
        /* The name is gone either way; without the flush keep the clusters
         * allocated rather than risk two files sharing them */
        if (fat_barrier(fat) != VFS_OK) {
            serial_puts("[FAT] Delete: clusters leaked, the disk could not be flushed\n");
            return VFS_ERR_IO;
        }
        if (fat_free_chain(fat, first) != 0) {
            serial_puts("[FAT] Delete: freeing cluster chain failed (clusters leaked)\n");
        }
    }
    serial_puts("[FAT] Deleted: ");
    fs_log_name(name);
    serial_puts("\n");
    return VFS_OK;
}

/*
 * fat_vfs_rename - Rename or move a name within one FAT volume.
 * The new entry is on the media before the old one is erased, so a crash
 * leaves the file reachable (possibly under both names, both marked, see
 * "Interrupted Moves") rather than lost. A new name of an empty file may be
 * lost with it, or both be there: neither owns clusters.
 * The erased old name is the point where the move has happened. On an error
 * before it the file keeps its old name.
 * A moved directory gets its ".." entry pointed at the new parent.
 * Refuses an existing target and moving a directory into itself.
 */
static int fat_vfs_rename(vfs_node_t *old_parent, const char *old_name,
                          vfs_node_t *new_parent, const char *new_name) {
    if (!old_parent || !new_parent || !old_name || !new_name) return VFS_ERR_INVALID;
    if (!old_parent->mount || old_parent->mount != new_parent->mount) return VFS_ERR_INVALID;
    if (old_parent->type != VFS_DIRECTORY || new_parent->type != VFS_DIRECTORY) return VFS_ERR_NOT_DIR;
    fat_mount_t *fat = (fat_mount_t *)old_parent->mount->private_data;
    if (!fat) return VFS_ERR_INVALID;
    if (fat->fat_type != FAT_TYPE_FAT32) return VFS_ERR_READ_ONLY;
    if (!fat_name_valid(new_name)) return VFS_ERR_INVALID;
    
    uint32_t src_dir = fat_node_cluster(fat, old_parent);
    uint32_t dst_dir = fat_node_cluster(fat, new_parent);
    if (src_dir < 2 || dst_dir < 2) return VFS_ERR_INVALID;
    
    /* End an interrupted move of the target name before looking at the source:
     * the new name of one that did not happen must not count as existing */
    fat_dir_item_t item;
    int rc = fat_dir_lookup_settled(fat, dst_dir, new_name, 1, &item);
    if (rc != VFS_OK && rc != VFS_ERR_NOT_FOUND) return rc;
    rc = fat_dir_lookup_settled(fat, src_dir, old_name, 1, &item);
    if (rc != VFS_OK) return rc;
    if (fat_is_dot_entry(&item.de)) return VFS_ERR_INVALID;
    if (item.de.attr & FAT_ATTR_READ_ONLY) return VFS_ERR_READ_ONLY;
    
    int is_dir = (item.de.attr & FAT_ATTR_DIRECTORY) != 0;
    uint32_t first = fat_entry_cluster(&item.de);
    
    uint8_t *buf = (uint8_t *)kmalloc(fat->bytes_per_cluster);
    if (!buf) return VFS_ERR_NO_MEM;
    
    /* A directory cannot move into itself or anything below it */
    if (is_dir && src_dir != dst_dir) {
        if (first < 2) { kfree(buf); return VFS_ERR_INVALID; }
        uint32_t c = dst_dir;
        for (uint32_t guard = 0; c >= 2 && c != fat->root_cluster; guard++) {
            if (c == first || guard > 4096) { kfree(buf); return VFS_ERR_INVALID; }
            c = fat_dir_parent(fat, c, buf);
        }
        if (c < 2) { kfree(buf); return VFS_ERR_IO; }
    }
    
    /* The old name is marked, on the media, before a second one exists */
    int marked = first >= 2;
    if (marked) {
        rc = fat_set_move_mark(fat, &item, FAT_MOVE_LEAVING);
        if (rc == VFS_OK) rc = fat_barrier(fat);
        if (rc != VFS_OK) goto fail;
    }
    
    /* Same dates, attributes and data; only the name and place change */
    fat_dirent_t entry = item.de;
    entry.nt_reserved &= (uint8_t)~FAT_MOVE_MASK;
    if (marked) entry.nt_reserved |= FAT_MOVE_ARRIVING;
    fat_slots_t new_slots;
    uint32_t skip_cl = (src_dir == dst_dir) ? item.cluster : 0;
    uint32_t skip_ix = (src_dir == dst_dir) ? item.index : 0;
    rc = fat_dir_add_entry(fat, dst_dir, new_name, &entry, skip_cl, skip_ix, &new_slots, buf);
    if (rc != VFS_OK) goto fail;
    
    if (is_dir && src_dir != dst_dir) rc = fat_dir_set_parent(fat, first, dst_dir, buf);
    if (rc == VFS_OK) rc = fat_barrier(fat);
    if (rc == VFS_OK) rc = fat_dir_erase(fat, &item.slots);
    if (rc != VFS_OK) {
        if (!marked) fat_dir_erase(fat, &new_slots);
        goto fail;
    }
    
    /* The move is done. Its mark goes once the old name is gone for good */
    if (marked) {
        fat_dir_item_t moved;
        moved.de = entry;
        moved.cluster = new_slots.cl[new_slots.count - 1];
        moved.index = new_slots.ix[new_slots.count - 1];
        if (fat_barrier(fat) != VFS_OK || fat_set_move_mark(fat, &moved, 0) != VFS_OK) {
            serial_puts("[FAT] Move mark left on an entry (cleared on the next use)\n");
        }
    }
    
    kfree(buf);
    serial_puts("[FAT] Renamed: ");
    fs_log_name(old_name);
    serial_puts(" -> ");
    fs_log_name(new_name);
    serial_puts("\n");
    return VFS_OK;
    
fail:
    kfree(buf);
    serial_puts("[FAT] Rename failed: ");
    fs_log_name(old_name);
    serial_puts("\n");
    if (marked && rc == VFS_ERR_IO) {
        /* A failed write may be on the disk all the same, so @item is not to
         * be trusted: read the old entry again and settle by what is there.
         * If that fails too (logged), the next use tries again. */
        (void)fat_dir_lookup_settled(fat, src_dir, old_name, 1, &item);
    } else if (marked && fat_set_move_mark(fat, &item, 0) != VFS_OK) {
        /* Refused before anything was written (no space, name exists) */
        serial_puts("[FAT] Move mark left on an entry (cleared on the next use)\n");
    }
    return rc;
}

static vfs_operations_t fat_ops = {
    .open = fat_vfs_open,
    .close = fat_vfs_close,
    .read = fat_vfs_read,
    .write = fat_vfs_write,
    .readdir = fat_vfs_readdir,
    .finddir = fat_vfs_finddir,
    .create = fat_vfs_create,
    .unlink = fat_vfs_unlink,
    .rename = fat_vfs_rename,
    .truncate = fat_vfs_truncate,
    .stat = NULL,
    .chmod = NULL,
    .chown = NULL,
    .refresh = fat_vfs_refresh,
};

/* ============ Directory Operations ============ */

/* Is this the folder that is mounted instead of the whole volume? See
 * fat_mount_efi_folder(). Never true for a volume mounted as a whole. */
static int fat_is_volume_folder(const fat_mount_t *fat, uint32_t dir_cluster) {
    return fat->folder_cluster >= 2 && dir_cluster == fat->folder_cluster;
}

static int fat_vfs_readdir(vfs_node_t *dir, vfs_dirent_t *entries, uint32_t count, uint32_t *read) {
    if (!dir || !entries || !read) return VFS_ERR_INVALID;
    if (dir->type != VFS_DIRECTORY) return VFS_ERR_NOT_DIR;
    *read = 0;
    
    fat_mount_t *fat = (fat_mount_t *)dir->mount->private_data;
    if (!fat) return VFS_ERR_INVALID;
    
    fat_dir_iter_t it;
    fat_dir_item_t item;
    uint32_t dir_cluster = fat_node_cluster(fat, dir);
    int settle = 16;                /* interrupted moves to end in one call */
again:
    *read = 0;
    int rc = fat_dir_iter_open(&it, fat, dir_cluster);
    if (rc != VFS_OK) return rc;
    
    while (*read < count && (rc = fat_dir_iter_next(&it, &item)) > 0) {
        /* Do not show both names of an interrupted move. When it cannot be
         * ended now the listing shows what is there. */
        if (settle > 0 && (item.de.nt_reserved & FAT_MOVE_MASK) && !fat_is_dot_entry(&item.de)) {
            fat_dir_iter_close(&it);
            int gone;
            settle = fat_settle_move(fat, dir_cluster, &item, &gone) == VFS_OK ? settle - 1 : 0;
            goto again;
        }
        if (fat_is_dot_entry(&item.de) && fat_is_volume_folder(fat, dir_cluster)) continue;
        vfs_dirent_t *e = &entries[*read];
        fat_strcpy(e->name, item.name, sizeof(e->name));
        e->type = (item.de.attr & FAT_ATTR_DIRECTORY) ? VFS_DIRECTORY : VFS_FILE;
        e->inode = ((uint32_t)item.de.first_cluster_hi << 16) | item.de.first_cluster_lo;
        e->size = item.de.file_size;
        (*read)++;
    }
    fat_dir_iter_close(&it);
    return rc < 0 ? rc : VFS_OK;
}

static vfs_node_t *fat_vfs_finddir(vfs_node_t *dir, const char *name) {
    if (!dir || !name || !dir->mount || dir->type != VFS_DIRECTORY) return NULL;
    fat_mount_t *fat = (fat_mount_t *)dir->mount->private_data;
    if (!fat) return NULL;
    
    /* The root of a volume has no "..": it must not lead out of the folder
     * that is mounted */
    if (name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2])) &&
        fat_is_volume_folder(fat, fat_node_cluster(fat, dir))) return NULL;
    
    fat_dir_item_t item;
    if (fat_dir_lookup_settled(fat, fat_node_cluster(fat, dir), name, 0, &item) != VFS_OK) return NULL;
    
    vfs_node_t *node = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    if (!node) return NULL;
    
    uint32_t first = ((uint32_t)item.de.first_cluster_hi << 16) | item.de.first_cluster_lo;
    fat_strcpy(node->name, item.name, VFS_NAME_MAX);
    node->type = (item.de.attr & FAT_ATTR_DIRECTORY) ? VFS_DIRECTORY : VFS_FILE;
    node->size = item.de.file_size;
    node->inode = fat_loc(item.cluster, item.index);    /* where the entry lives */
    node->mount = dir->mount;
    node->parent = dir;
    node->ops = &fat_ops;
    node->flags = VFS_NODE_TRANSIENT;                   /* the VFS frees it (vfs_node_put) */
    node->private_data = (void *)(uintptr_t)first;      /* first cluster */
    /* ".." of a top-level directory is stored as cluster 0 */
    if (node->type == VFS_DIRECTORY && first < 2 && fat->fat_type == FAT_TYPE_FAT32) {
        node->private_data = (void *)(uintptr_t)fat->root_cluster;
    }
    return node;
}

/* ============ FAT Mount ============ */

int fat_mount(vfs_mount_t *mount) {
    serial_puts("[FAT] Mounting filesystem...\n");
    
    /* Read boot sector */
    uint8_t boot_sector[FAT_SECTOR_SIZE];
    if (fat_read_sector(mount->device, 0, boot_sector) != 0) {
        serial_puts("[FAT] ERROR: Failed to read boot sector\n");
        return VFS_ERR_IO;
    }
    
    fat32_bpb_t *bpb = (fat32_bpb_t *)boot_sector;
    
    /* ============ STEP 1: Validate boot signature ============ */
    if (boot_sector[510] != 0x55 || boot_sector[511] != 0xAA) {
        serial_puts("[FAT] Not a FAT filesystem (no 55AA signature)\n");
        return VFS_ERR_INVALID;
    }
    
    /* ============ STEP 2: Check FAT type signature ============ */
    /* FAT32 has "FAT32   " at offset 82 */
    /* FAT16/12 has "FAT16   " or "FAT12   " at offset 54 */
    int is_fat32 = (boot_sector[82] == 'F' && boot_sector[83] == 'A' && 
                    boot_sector[84] == 'T' && boot_sector[85] == '3' && 
                    boot_sector[86] == '2');
    int is_fat16 = (boot_sector[54] == 'F' && boot_sector[55] == 'A' && 
                    boot_sector[56] == 'T' && boot_sector[57] == '1');
    int is_fat12 = (boot_sector[54] == 'F' && boot_sector[55] == 'A' && 
                    boot_sector[56] == 'T' && boot_sector[57] == '1' &&
                    boot_sector[58] == '2');
    
    if (!is_fat32 && !is_fat16 && !is_fat12) {
        serial_puts("[FAT] Not a FAT filesystem (no FAT signature found)\n");
        return VFS_ERR_INVALID;
    }
    
    /* ============ STEP 3: HARD BPB SANITY CHECK (before ANY math) ============ */
    /* This prevents divide-by-zero and overflow errors */
    if (bpb->bpb.bytes_per_sector < 512 ||
        bpb->bpb.sectors_per_cluster == 0 ||
        bpb->bpb.num_fats == 0 ||
        (bpb->bpb.bytes_per_sector & (bpb->bpb.bytes_per_sector - 1)) != 0) {
        serial_puts("[FAT] ERROR: Invalid BPB - not a FAT filesystem\n");
        return VFS_ERR_INVALID;
    }
    
    /* ============ STEP 4: Now safe to allocate and do math ============ */
    fat_mount_t *fat = (fat_mount_t *)kzalloc(sizeof(fat_mount_t));
    if (!fat) {
        serial_puts("[FAT] ERROR: Failed to allocate mount info\n");
        return VFS_ERR_NO_MEM;
    }
    
    fat->device = mount->device;
    fat->bytes_per_sector = bpb->bpb.bytes_per_sector;
    fat->sectors_per_cluster = bpb->bpb.sectors_per_cluster;
    fat->bytes_per_cluster = fat->bytes_per_sector * fat->sectors_per_cluster;
    fat->num_fats = bpb->bpb.num_fats;
    
    /* Calculate FAT locations */
    fat->fat_start = bpb->bpb.reserved_sectors;
    
    if (bpb->bpb.fat_size_16 != 0) {
        fat->fat_sectors = bpb->bpb.fat_size_16;
        fat->fat_type = FAT_TYPE_FAT16;
    } else {
        fat->fat_sectors = bpb->fat_size_32;
        fat->fat_type = FAT_TYPE_FAT32;
    }
    
    fat->root_start = fat->fat_start + bpb->bpb.num_fats * fat->fat_sectors;
    fat->root_sectors = (bpb->bpb.root_entry_count * 32 + fat->bytes_per_sector - 1) / fat->bytes_per_sector;
    fat->data_start = fat->root_start + fat->root_sectors;
    
    fat_ahci_dev_t *dev = (fat_ahci_dev_t *)mount->device;
    uint32_t total_sectors = bpb->bpb.total_sectors_16 ? bpb->bpb.total_sectors_16 : bpb->bpb.total_sectors_32;
    /* On a partition the volume must fit in it. The reads and writes are
     * checked too, but a volume that cannot be whole is not used at all. */
    if (dev->partition_offset != 0 && (total_sectors > dev->sector_count || fat->data_start >= total_sectors)) {
        serial_puts("[FAT] ERROR: the volume does not fit in its partition\n");
        kfree(fat);
        return VFS_ERR_INVALID;
    }
    uint32_t data_sectors = total_sectors - fat->data_start;
    fat->total_clusters = data_sectors / fat->sectors_per_cluster;
    
    /* Determine FAT type by cluster count */
    if (fat->total_clusters < 4085) {
        fat->fat_type = FAT_TYPE_FAT12;
    } else if (fat->total_clusters < 65525) {
        fat->fat_type = FAT_TYPE_FAT16;
    } else {
        fat->fat_type = FAT_TYPE_FAT32;
        fat->root_cluster = bpb->root_cluster;
        /* 0 and 0xFFFF mean no FSInfo sector; it is in the reserved area */
        if (bpb->fs_info != 0 && bpb->fs_info < bpb->bpb.reserved_sectors) fat->fsinfo_sector = bpb->fs_info;
    }
    
    /* Copy volume label */
    fat_memcpy(fat->volume_label, bpb->volume_label, 11);
    fat->volume_label[11] = '\0';
    
    serial_puts("[FAT] Type: FAT");
    serial_putc('0' + (fat->fat_type / 10) % 10);
    serial_putc('0' + fat->fat_type % 10);
    serial_puts(", Volume: ");
    serial_puts(fat->volume_label);
    serial_puts("\n");
    
    /* Create root vnode */
    vfs_node_t *root = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    if (!root) {
        kfree(fat);
        return VFS_ERR_NO_MEM;
    }
    
    fat_strcpy(root->name, "/", VFS_NAME_MAX);
    root->type = VFS_DIRECTORY;
    root->mount = mount;
    root->ops = &fat_ops;
    
    if (fat->fat_type == FAT_TYPE_FAT32) {
        root->private_data = (void *)(uintptr_t)fat->root_cluster;
    } else {
        /* FAT12/16: root is special (fixed sectors) */
        root->private_data = (void *)(uintptr_t)0;  /* Special marker */
    }
    
    fat->root = root;
    mount->root = root;
    mount->private_data = fat;
    
    serial_puts("[FAT] Mounted successfully\n");
    return VFS_OK;
}

/*
 * fat_mount_efi_folder - Mount the EFI folder of an EFI partition.
 *
 * The root of the mount is \\EFI, not the root of the volume, so with the mount
 * at /EFI every path is the same as on a disk without partitions
 * (docs/kernel/proposals/installer.md, "Paths in the running system"). The
 * rest of the volume cannot be reached through it. FAT32 only.
 */
static int fat_mount_efi_folder(vfs_mount_t *mount) {
    int rc = fat_mount(mount);
    if (rc != VFS_OK) return rc;
    
    fat_mount_t *fat = (fat_mount_t *)mount->private_data;
    fat_dir_item_t item;
    rc = fat->fat_type == FAT_TYPE_FAT32 ? fat_dir_lookup(fat, fat->root_cluster, "EFI", &item) : VFS_ERR_INVALID;
    if (rc == VFS_OK) {
        uint32_t cluster = fat_entry_cluster(&item.de);
        if (!(item.de.attr & FAT_ATTR_DIRECTORY)) rc = VFS_ERR_NOT_DIR;
        else if (cluster < 2 || cluster >= fat->total_clusters + 2 || cluster == fat->root_cluster) rc = VFS_ERR_INVALID;
        else {
            fat->folder_cluster = cluster;
            mount->root->private_data = (void *)(uintptr_t)cluster;
        }
    }
    if (rc != VFS_OK) {
        serial_puts("[FAT] ERROR: no usable EFI folder on this volume\n");
        kfree(mount->root);
        fat_unmount(mount);
    }
    return rc;
}

int fat_unmount(vfs_mount_t *mount) {
    fat_mount_t *fat = (fat_mount_t *)mount->private_data;
    if (fat) {
        kfree(fat);
    }
    mount->private_data = NULL;
    mount->root = NULL;
    return VFS_OK;
}

/*
 * fat_store_free_count - Write the number of free clusters to the FSInfo
 * sector when it changed. Other systems show it as free space, and disk
 * checkers report a wrong one. A sector without the FSInfo signatures is left
 * alone. Returns VFS_OK, or an error (logged).
 */
static int fat_store_free_count(fat_mount_t *fat) {
    if (!fat || fat->fsinfo_sector == 0 || fat->bytes_per_sector != FAT_SECTOR_SIZE) return VFS_OK;
    
    uint32_t info[FAT_SECTOR_SIZE / 4];
    uint32_t free_clusters = 0;
    int rc = fat_count_free(fat, &free_clusters);
    if (rc == VFS_OK && fat_read_sector(fat->device, fat->fsinfo_sector, info) != 0) rc = VFS_ERR_IO;
    if (rc == VFS_OK) {
        /* Signatures at bytes 0, 484 and 508, the free count at 488 */
        if (info[0] != 0x41615252 || info[121] != 0x61417272 || info[127] != 0xAA550000) {
            serial_puts("[FAT] no valid FSInfo sector, free count not stored\n");
            fat->fsinfo_sector = 0;
            return VFS_OK;
        }
        if (info[122] == free_clusters) return VFS_OK;
        info[122] = free_clusters;
        if (fat_write_sector(fat->device, fat->fsinfo_sector, info) != 0) rc = VFS_ERR_IO;
    }
    if (rc != VFS_OK) serial_puts("[FAT] ERROR: cannot store the free cluster count\n");
    return rc;
}

/*
 * fat_sync - Put everything written to this volume on the media.
 *
 * The FAT driver writes every file, FAT and directory sector through to the
 * disk at once. What is left is the free count and the drive's own volatile
 * write cache: store the one, flush the other. Returns VFS_ERR_IO when the
 * flush fails, so fsync and shutdown can report it. The free count is only
 * advice to other systems: a failure to store it is logged and does not fail
 * the sync of files that are safe.
 */
int fat_sync(vfs_mount_t *mount) {
    if (!mount || !mount->device) {
        serial_puts("[FAT] sync: no device\n");
        return VFS_ERR_INVALID;
    }
    fat_ahci_dev_t *dev = (fat_ahci_dev_t *)mount->device;
    (void)fat_store_free_count((fat_mount_t *)mount->private_data);     /* logged */
    if (ahci_flush(dev->port) != 0) {
        serial_puts("[FAT] sync: disk cache flush FAILED for ");
        serial_puts(mount->path);
        serial_puts("\n");
        return VFS_ERR_IO;
    }
    return VFS_OK;
}

/* ============ Lost Space ============ */

/*
 * As on NXFS (nxfs_reclaim): frees clusters that the FAT has as used and that
 * no name leads to, a window of the FAT at a time. Every window follows all
 * names from the root first, and changes nothing unless each directory could
 * be read and makes sense.
 */
#define FAT_WINDOW_MAX  (1024u * 1024)      /* bytes, a bit per cluster */
#define FAT_WINDOW_MIN  (64u * 1024)
#define FAT_MAX_DIRS    65536u              /* on one volume, for the time it takes */
#define FAT_TABLE_ENTRIES (FAT_COUNT_SECTORS * (FAT_SECTOR_SIZE / 4))   /* read at once */

typedef struct {
    fat_mount_t *fat;
    uint32_t from, end;             /* the window, in FAT entries */
    uint8_t *owned;                 /* a bit per entry of the window */
    uint32_t *table;                /* FAT_TABLE_ENTRIES of the first FAT */
    uint32_t loaded;                /* its first entry, or ~0 */
    uint32_t *dirs;                 /* first cluster of every directory seen */
    uint32_t dir_count, dir_cap;
} fat_walk_t;

static int fat_walk_damaged(const char *what) {
    serial_puts("[FAT] Lost space is not looked for, the volume is damaged: ");
    serial_puts(what);
    serial_puts("\n");
    return VFS_ERR_IO;
}

/* Sectors of FAT copy @copy with the entries from @first on into w->table */
static int fat_walk_table(fat_walk_t *w, uint32_t copy, uint32_t first, int write) {
    fat_mount_t *fat = w->fat;
    uint32_t at = first / (FAT_SECTOR_SIZE / 4), n = FAT_COUNT_SECTORS;
    if (n > fat->fat_sectors - at) n = fat->fat_sectors - at;
    uint64_t sector = (uint64_t)fat->fat_start + (uint64_t)copy * fat->fat_sectors + at;
    int rc = write ? fat_write_sectors(fat->device, sector, n, w->table) : fat_read_sectors(fat->device, sector, n, w->table);
    if (rc == 0) return VFS_OK;
    serial_puts("[FAT] ERROR: cannot read or write the FAT\n");
    return VFS_ERR_IO;
}

/* A name leads to the chain from @first: all of it is in use */
static int fat_walk_chain(fat_walk_t *w, uint32_t first) {
    uint32_t end = w->fat->total_clusters + 2;
    uint32_t c = first;
    for (uint32_t n = 0; ; n++) {
        if (c < 2 || c >= end) return fat_walk_damaged("a chain leads to a cluster that is free or does not exist");
        if (n >= end) return fat_walk_damaged("a chain never ends");
        if (c >= w->from && c < w->end) {
            uint32_t i = c - w->from;
            if (w->owned[i / 8] & (1u << (i % 8))) return fat_walk_damaged("a cluster has two owners");
            w->owned[i / 8] |= (uint8_t)(1u << (i % 8));
        }
        uint32_t base = c - c % FAT_TABLE_ENTRIES;
        if (base != w->loaded) {
            w->loaded = 0xFFFFFFFFu;
            int rc = fat_walk_table(w, 0, base, 0);
            if (rc != VFS_OK) return rc;
            w->loaded = base;
        }
        c = w->table[c - base] & 0x0FFFFFFF;
        if (c >= FAT32_EOC) return VFS_OK;
    }
}

static int fat_walk_add_dir(fat_walk_t *w, uint32_t cluster) {
    for (uint32_t i = 0; i < w->dir_count; i++) {
        if (w->dirs[i] == cluster) return fat_walk_damaged("a folder has two names");
    }
    if (w->dir_count >= FAT_MAX_DIRS) {
        serial_puts("[FAT] Lost space is not looked for: too many folders\n");
        return VFS_ERR_NO_MEM;
    }
    if (w->dir_count == w->dir_cap) {
        uint32_t cap = w->dir_cap ? w->dir_cap * 2 : 64;
        uint32_t *bigger = (uint32_t *)kmalloc((size_t)cap * sizeof(uint32_t));
        if (!bigger) return VFS_ERR_NO_MEM;
        if (w->dirs) fat_memcpy(bigger, w->dirs, w->dir_count * sizeof(uint32_t));
        kfree(w->dirs);
        w->dirs = bigger;
        w->dir_cap = cap;
    }
    w->dirs[w->dir_count++] = cluster;
    return VFS_OK;
}

/* All names in directory @dir. Sets *again when it ended an interrupted move,
 * which changes what the walk has seen. */
static int fat_walk_dir(fat_walk_t *w, uint32_t dir, int *again) {
    fat_dir_iter_t it;
    fat_dir_item_t item;
    int rc = fat_dir_iter_open(&it, w->fat, dir);
    if (rc != VFS_OK) return rc;
    int self = dir == w->fat->root_cluster;     /* the root has no "." */
    while ((rc = fat_dir_iter_next(&it, &item)) > 0) {
        uint32_t first = fat_entry_cluster(&item.de);
        if (fat_is_dot_entry(&item.de)) {
            if (item.de.name[1] == ' ' && first == dir) self = 1;
            continue;
        }
        if (item.de.nt_reserved & FAT_MOVE_MASK) {
            fat_dir_iter_close(&it);
            int gone;
            rc = fat_settle_move(w->fat, dir, &item, &gone);
            *again = rc == VFS_OK;
            return rc;
        }
        int is_dir = (item.de.attr & FAT_ATTR_DIRECTORY) != 0;
        if (first == 0 && !is_dir) continue;    /* an empty file */
        rc = fat_walk_chain(w, first);
        if (rc == VFS_OK && is_dir) rc = fat_walk_add_dir(w, first);
        if (rc != VFS_OK) break;
    }
    fat_dir_iter_close(&it);
    if (rc == VFS_OK && !self) rc = fat_walk_damaged("a folder is not where its name says");
    return rc;
}

static int fat_walk_volume(fat_walk_t *w) {
    int rc = VFS_OK, again = 1;
    /* A mark that the disk refuses to clear would start this over for ever */
    for (int tries = 0; rc == VFS_OK && again; tries++) {
        if (tries >= 64) return fat_walk_damaged("interrupted moves do not end");
        again = 0;
        fat_memset(w->owned, 0, (w->end - w->from + 7) / 8);
        w->loaded = 0xFFFFFFFFu;
        w->dir_count = 0;
        if (w->from == 0) w->owned[0] |= 3;     /* entries 0 and 1 are not clusters */
        rc = fat_walk_chain(w, w->fat->root_cluster);
        if (rc == VFS_OK) rc = fat_walk_add_dir(w, w->fat->root_cluster);
        for (uint32_t d = 0; rc == VFS_OK && !again && d < w->dir_count; d++) rc = fat_walk_dir(w, w->dirs[d], &again);
    }
    return rc;
}

/* Count in *lost the clusters of the window that only the FAT has as used, and
 * with @free give them back in every copy. Bad clusters stay marked. */
static int fat_sweep(fat_walk_t *w, int free, uint32_t *lost) {
    uint32_t copies = free && w->fat->num_fats ? w->fat->num_fats : 1;
    *lost = 0;
    w->loaded = 0xFFFFFFFFu;
    for (uint32_t base = w->from; base < w->end; base += FAT_TABLE_ENTRIES) {
        for (uint32_t copy = 0; copy < copies; copy++) {
            uint32_t found = 0;
            int rc = fat_walk_table(w, copy, base, 0);
            if (rc != VFS_OK) return rc;
            for (uint32_t c = base; c < w->end && c - base < FAT_TABLE_ENTRIES; c++) {
                uint32_t i = c - w->from, value = w->table[c - base] & 0x0FFFFFFF;
                if ((w->owned[i / 8] & (1u << (i % 8))) || value == FAT32_FREE || value == FAT32_BAD) continue;
                w->table[c - base] &= 0xF0000000;
                found++;
            }
            if (found && free) rc = fat_walk_table(w, copy, base, 1);
            if (rc != VFS_OK) return rc;
            if (copy == 0) {
                *lost += found;
                if (free) w->fat->free_count += found;
            }
        }
    }
    return VFS_OK;
}

/*
 * fat_reclaim - Free the lost clusters of one window. See vfs_reclaim().
 *
 * Refused while two names may share a file (keep_clusters), and after a
 * directory entry could not be written: an open file may then have clusters
 * that the disk does not lead to. A new mount settles both.
 */
static int fat_reclaim(vfs_mount_t *mount, uint64_t from, vfs_reclaim_t *out) {
    if (!mount || !mount->private_data || !out) return VFS_ERR_INVALID;
    fat_mount_t *fat = (fat_mount_t *)mount->private_data;
    if (fat->fat_type != FAT_TYPE_FAT32) return VFS_ERR_READ_ONLY;
    if (fat->bytes_per_sector != FAT_SECTOR_SIZE) return VFS_ERR_INVALID;
    uint64_t total = (uint64_t)fat->total_clusters + 2;
    if (total > (uint64_t)fat->fat_sectors * (FAT_SECTOR_SIZE / 4) || total > 0x0FFFFFF0) {
        return fat_walk_damaged("the FAT is smaller than the volume needs");
    }
    if (from >= total || from % FAT_TABLE_ENTRIES != 0) return VFS_ERR_INVALID;
    if (fat->keep_clusters || fat->entry_failed) {
        serial_puts("[FAT] Lost space is not looked for: a write failed since the start\n");
        return VFS_ERR_IO;
    }
    
    fat_walk_t w;
    fat_memset(&w, 0, sizeof(w));
    w.fat = fat;
    w.from = (uint32_t)from;
    uint32_t window = FAT_WINDOW_MAX;
    if ((total - from + 7) / 8 < window) window = (uint32_t)((total - from + 7) / 8);
    w.table = (uint32_t *)kmalloc(FAT_TABLE_ENTRIES * sizeof(uint32_t));
    w.owned = (uint8_t *)kmalloc(window);
    if (!w.owned && window > FAT_WINDOW_MIN) {
        window = FAT_WINDOW_MIN;                /* little memory: smaller steps */
        w.owned = (uint8_t *)kmalloc(window);
    }
    uint64_t end = from + (uint64_t)window * 8;
    w.end = (uint32_t)(end < total ? end : total);
    
    uint32_t lost = 0;
    int rc = w.table && w.owned ? fat_walk_volume(&w) : VFS_ERR_NO_MEM;
    if (rc == VFS_OK) rc = fat_sweep(&w, 0, &lost);
    if (rc == VFS_OK && lost > 0) {
        /* That nothing leads to them must be on the media before others get them */
        rc = fat_barrier(fat);
        fat_chain_forget(fat);
        fat->free_hint = 0;
        if (rc == VFS_OK) rc = fat_sweep(&w, 1, &lost);
    }
    kfree(w.dirs);
    kfree(w.owned);
    kfree(w.table);
    if (rc == VFS_OK) {
        out->next = w.end < total ? w.end : 0;
        out->blocks = lost;
        out->files = 0;
    }
    return rc;
}

/* statfs: blocks are clusters. FAT12/16 volumes are mounted read-only. */
static int fat_statfs(vfs_mount_t *mount, vfs_statfs_t *out) {
    if (!mount || !mount->private_data || !out) return VFS_ERR_INVALID;
    fat_mount_t *fat = (fat_mount_t *)mount->private_data;
    out->block_size = fat->bytes_per_cluster;
    out->total_blocks = fat->total_clusters;
    if (fat->fat_type != FAT_TYPE_FAT32) {
        fat_strcpy(out->fs_type, fat->fat_type == FAT_TYPE_FAT12 ? "fat12" : "fat16",
                   (int)sizeof(out->fs_type));
        out->read_only = 1;
        out->free_blocks = VFS_FREE_UNKNOWN;
        return VFS_OK;
    }
    fat_strcpy(out->fs_type, "fat32", (int)sizeof(out->fs_type));
    out->read_only = 0;
    uint32_t free_clusters = 0;
    int rc = fat_count_free(fat, &free_clusters);
    if (rc != VFS_OK) return rc;
    out->free_blocks = free_clusters;
    return VFS_OK;
}

/* ============ FAT32 Format ============ */

/**
 * fat_validate_label - Validate and normalize a FAT volume label
 * @label: Input label (can be any string)
 * @out: Output buffer (11 chars + null)
 * 
 * FAT labels: max 11 chars, uppercase, no special chars except space
 * Returns 1 if valid, 0 if modified/truncated
 */
static int fat_validate_label(const char *label, char *out) {
    int valid = 1;
    int i = 0, o = 0;
    
    /* Fill with spaces first */
    for (int j = 0; j < 11; j++) out[j] = ' ';
    out[11] = '\0';
    
    if (!label || !label[0]) {
        /* Default label */
        out[0] = 'N'; out[1] = 'O'; out[2] = ' '; out[3] = 'N';
        out[4] = 'A'; out[5] = 'M'; out[6] = 'E';
        return 1;
    }
    
    while (label[i] && o < 11) {
        char c = label[i++];
        
        /* Convert to uppercase */
        if (c >= 'a' && c <= 'z') {
            c = c - 'a' + 'A';
        }
        
        /* Valid chars: A-Z, 0-9, space, $%'-_@~`!(){}^#& */
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ' ||
            c == '$' || c == '%' || c == '\'' || c == '-' || c == '_' ||
            c == '@' || c == '~' || c == '!' || c == '(' || c == ')' ||
            c == '{' || c == '}' || c == '^' || c == '#' || c == '&') {
            out[o++] = c;
        } else {
            /* Replace invalid with underscore */
            out[o++] = '_';
            valid = 0;
        }
    }
    
    if (label[i]) valid = 0;  /* Truncated */
    
    return valid;
}

/**
 * fat_calc_geometry - Calculate FAT filesystem geometry
 * @total_sectors: Total sectors in volume
 * @out_fat_type: Output FAT type (12, 16, or 32)
 * @out_sectors_per_cluster: Output cluster size in sectors
 * @out_fat_sectors: Output FAT size in sectors
 * @out_reserved: Output reserved sector count
 *
 * Based on Microsoft FAT specification:
 * - FAT12: < 4,085 clusters (< ~8MB)
 * - FAT16: 4,085 - 65,524 clusters (~8MB - ~512MB)
 * - FAT32: > 65,524 clusters (> ~512MB)
 */
static void fat_calc_geometry(uint64_t total_sectors, 
                               int *out_fat_type, 
                               uint32_t *out_sectors_per_cluster,
                               uint32_t *out_fat_sectors,
                               uint32_t *out_reserved) {
    uint32_t sectors_per_cluster;
    int fat_type;
    uint32_t reserved;
    
    uint64_t size_mb = (total_sectors * 512) / (1024 * 1024);
    
    /* Determine FAT type and cluster size based on volume size */
    if (size_mb < 8) {
        /* FAT12 for very small volumes */
        fat_type = 12;
        reserved = 1;
        sectors_per_cluster = 1;  /* 512 bytes */
        if (size_mb >= 4) sectors_per_cluster = 2;  /* 1KB */
    } else if (size_mb < 512) {
        /* FAT16 for medium volumes */
        fat_type = 16;
        reserved = 1;
        if (size_mb < 16) sectors_per_cluster = 1;       /* 512B */
        else if (size_mb < 32) sectors_per_cluster = 2;  /* 1KB */
        else if (size_mb < 64) sectors_per_cluster = 4;  /* 2KB */
        else if (size_mb < 128) sectors_per_cluster = 8; /* 4KB */
        else if (size_mb < 256) sectors_per_cluster = 16;/* 8KB */
        else sectors_per_cluster = 32;                    /* 16KB */
    } else {
        /* FAT32 for large volumes */
        fat_type = 32;
        reserved = 32;
        if (size_mb < 8192) sectors_per_cluster = 8;      /* 4KB */
        else if (size_mb < 16384) sectors_per_cluster = 16; /* 8KB */
        else if (size_mb < 32768) sectors_per_cluster = 32; /* 16KB */
        else sectors_per_cluster = 64;                     /* 32KB max */
    }
    
    /* Calculate total clusters and FAT size */
    uint32_t data_sectors = (uint32_t)total_sectors - reserved;
    uint32_t total_clusters = data_sectors / sectors_per_cluster;
    
    uint32_t fat_entry_bits;
    if (fat_type == 12) fat_entry_bits = 12;
    else if (fat_type == 16) fat_entry_bits = 16;
    else fat_entry_bits = 32;
    
    /* FAT size calculation */
    uint32_t fat_bytes;
    if (fat_type == 12) {
        fat_bytes = ((total_clusters + 2) * 3 + 1) / 2;  /* 1.5 bytes per entry */
    } else {
        fat_bytes = (total_clusters + 2) * (fat_entry_bits / 8);
    }
    uint32_t fat_sectors = (fat_bytes + 511) / 512;
    
    *out_fat_type = fat_type;
    *out_sectors_per_cluster = sectors_per_cluster;
    *out_fat_sectors = fat_sectors;
    *out_reserved = reserved;
    
    (void)fat_entry_bits;  /* Suppress warning */
}

/**
 * fat_format - Format a partition as FAT12/16/32 (auto-selected)
 * @device: Pointer to fat_ahci_dev_t (contains port and partition offset)
 * @total_sectors: Total sectors in the partition
 * @volume_label: Volume label (will be validated and normalized)
 *
 * Returns 0 on success, negative on error.
 * 
 * Automatically selects FAT type based on volume size:
 * - FAT12: < 8MB
 * - FAT16: 8MB - 512MB
 * - FAT32: > 512MB
 */
int fat_format(void *device, uint64_t total_sectors, const char *volume_label) {
    if (!device || total_sectors < 128) {
        serial_puts("[FAT] Format error: invalid device or too small\n");
        return -1;
    }
    
    fat_ahci_dev_t *dev = (fat_ahci_dev_t *)device;
    if (total_sectors > dev->sector_count) {
        serial_puts("[FAT] Format error: larger than the partition\n");
        return -1;
    }
    int port = dev->port;
    uint64_t part_offset = dev->partition_offset;
    
    /* Calculate geometry */
    int fat_type;
    uint32_t sectors_per_cluster, fat_sectors, reserved_sectors;
    fat_calc_geometry(total_sectors, &fat_type, &sectors_per_cluster, 
                      &fat_sectors, &reserved_sectors);
    
    /* Validate label */
    char valid_label[12];
    fat_validate_label(volume_label, valid_label);
    
    serial_puts("[FAT] Formatting as FAT");
    if (fat_type == 12) serial_puts("12");
    else if (fat_type == 16) serial_puts("16");
    else serial_puts("32");
    serial_puts(" (cluster size: ");
    uint32_t cluster_kb = (sectors_per_cluster * 512) / 1024;
    if (cluster_kb == 0) serial_puts("512B");
    else {
        serial_putc('0' + (cluster_kb / 10) % 10);
        serial_putc('0' + cluster_kb % 10);
        serial_puts("KB");
    }
    serial_puts(")...\n");
    
    uint32_t bytes_per_sector = 512;
    uint32_t num_fats = 2;
    uint32_t root_cluster = 2;
    
    /* For FAT12/16, we need root directory entries count */
    uint32_t root_dir_entries = (fat_type == 32) ? 0 : 512;  /* 16KB root dir for FAT12/16 */
    uint32_t root_dir_sectors = (root_dir_entries * 32 + 511) / 512;
    
    uint32_t data_start_sector;
    if (fat_type == 32) {
        data_start_sector = reserved_sectors + (num_fats * fat_sectors);
    } else {
        data_start_sector = reserved_sectors + (num_fats * fat_sectors) + root_dir_sectors;
    }
    
    /* Allocate sector buffer */
    uint8_t buffer[FAT_SECTOR_SIZE];
    
    /* === STEP 1: Zero reserved sectors === */
    serial_puts("[FAT] Step 1: Zeroing reserved sectors...\n");
    fat_memset(buffer, 0, FAT_SECTOR_SIZE);
    for (uint32_t s = 0; s < reserved_sectors; s++) {
        if (ahci_write(port, part_offset + s, 1, buffer) != 0) {
            serial_puts("[FAT] Error: Failed to zero reserved sector\n");
            return -2;
        }
    }
    
    /* === STEP 2: Write BPB (Boot Sector at sector 0) === */
    serial_puts("[FAT] Step 2: Writing BPB...\n");
    fat_memset(buffer, 0, FAT_SECTOR_SIZE);
    
    /* Jump instruction */
    buffer[0] = 0xEB; 
    buffer[1] = (fat_type == 32) ? 0x58 : 0x3C;  /* Different jump for FAT12/16 */
    buffer[2] = 0x90;
    
    /* OEM Name */
    buffer[3] = 'N'; buffer[4] = 'E'; buffer[5] = 'O'; buffer[6] = 'L';
    buffer[7] = 'Y'; buffer[8] = 'X'; buffer[9] = 'O'; buffer[10] = 'S';
    
    /* BPB at offset 11 */
    buffer[11] = (bytes_per_sector) & 0xFF;
    buffer[12] = (bytes_per_sector >> 8) & 0xFF;
    buffer[13] = (uint8_t)sectors_per_cluster;
    buffer[14] = (reserved_sectors) & 0xFF;
    buffer[15] = (reserved_sectors >> 8) & 0xFF;
    buffer[16] = (uint8_t)num_fats;
    buffer[17] = (root_dir_entries) & 0xFF;
    buffer[18] = (root_dir_entries >> 8) & 0xFF;
    
    /* Total sectors 16 (for small volumes) */
    if (total_sectors < 0x10000 && fat_type != 32) {
        buffer[19] = total_sectors & 0xFF;
        buffer[20] = (total_sectors >> 8) & 0xFF;
    } else {
        buffer[19] = 0; buffer[20] = 0;
    }
    
    buffer[21] = 0xF8;  /* Media type: fixed disk */
    
    /* FAT size 16 (for FAT12/16), 0 for FAT32 */
    if (fat_type != 32) {
        buffer[22] = fat_sectors & 0xFF;
        buffer[23] = (fat_sectors >> 8) & 0xFF;
    } else {
        buffer[22] = 0; buffer[23] = 0;
    }
    
    buffer[24] = 63; buffer[25] = 0;   /* Sectors per track */
    buffer[26] = 255; buffer[27] = 0;  /* Number of heads */
    buffer[28] = 0; buffer[29] = 0; buffer[30] = 0; buffer[31] = 0; /* Hidden sectors */
    
    /* Total sectors 32 */
    if (total_sectors >= 0x10000 || fat_type == 32) {
        uint32_t total32 = (uint32_t)total_sectors;
        buffer[32] = total32 & 0xFF;
        buffer[33] = (total32 >> 8) & 0xFF;
        buffer[34] = (total32 >> 16) & 0xFF;
        buffer[35] = (total32 >> 24) & 0xFF;
    }
    
    if (fat_type == 32) {
        /* FAT32 specific fields at offset 36 */
        buffer[36] = fat_sectors & 0xFF;
        buffer[37] = (fat_sectors >> 8) & 0xFF;
        buffer[38] = (fat_sectors >> 16) & 0xFF;
        buffer[39] = (fat_sectors >> 24) & 0xFF;
        buffer[40] = 0; buffer[41] = 0;  /* Flags */
        buffer[42] = 0; buffer[43] = 0;  /* Version 0.0 */
        buffer[44] = root_cluster & 0xFF;
        buffer[45] = (root_cluster >> 8) & 0xFF;
        buffer[46] = (root_cluster >> 16) & 0xFF;
        buffer[47] = (root_cluster >> 24) & 0xFF;
        buffer[48] = 1; buffer[49] = 0;  /* FSInfo sector */
        buffer[50] = 6; buffer[51] = 0;  /* Backup boot sector */
        /* Reserved 52-63 already zero */
        buffer[64] = 0x80;               /* Drive number */
        buffer[65] = 0;                  /* Reserved */
        buffer[66] = 0x29;               /* Extended boot sig */
        buffer[67] = 0x12; buffer[68] = 0x34; buffer[69] = 0x56; buffer[70] = 0x78;
        
        /* Volume label */
        for (int i = 0; i < 11; i++) buffer[71 + i] = valid_label[i];
        
        /* Filesystem type */
        buffer[82] = 'F'; buffer[83] = 'A'; buffer[84] = 'T'; buffer[85] = '3';
        buffer[86] = '2'; buffer[87] = ' '; buffer[88] = ' '; buffer[89] = ' ';
    } else {
        /* FAT12/16 extended BPB at offset 36 */
        buffer[36] = 0x80;  /* Drive number */
        buffer[37] = 0;     /* Reserved */
        buffer[38] = 0x29;  /* Extended boot sig */
        buffer[39] = 0x12; buffer[40] = 0x34; buffer[41] = 0x56; buffer[42] = 0x78;
        
        /* Volume label */
        for (int i = 0; i < 11; i++) buffer[43 + i] = valid_label[i];
        
        /* Filesystem type */
        if (fat_type == 12) {
            buffer[54] = 'F'; buffer[55] = 'A'; buffer[56] = 'T'; buffer[57] = '1';
            buffer[58] = '2'; buffer[59] = ' '; buffer[60] = ' '; buffer[61] = ' ';
        } else {
            buffer[54] = 'F'; buffer[55] = 'A'; buffer[56] = 'T'; buffer[57] = '1';
            buffer[58] = '6'; buffer[59] = ' '; buffer[60] = ' '; buffer[61] = ' ';
        }
    }
    
    /* Boot signature */
    buffer[510] = 0x55;
    buffer[511] = 0xAA;
    
    if (ahci_write(port, part_offset + 0, 1, buffer) != 0) {
        serial_puts("[FAT] Error: Failed to write boot sector\n");
        return -3;
    }
    
    /* Backup boot sector for FAT32 */
    if (fat_type == 32) {
        if (ahci_write(port, part_offset + 6, 1, buffer) != 0) {
            serial_puts("[FAT] Error: Failed to write backup boot sector\n");
            return -3;
        }
        
        /* Write FSInfo at sector 1 */
        fat_memset(buffer, 0, FAT_SECTOR_SIZE);
        buffer[0] = 0x52; buffer[1] = 0x52; buffer[2] = 0x61; buffer[3] = 0x41;
        buffer[484] = 0x72; buffer[485] = 0x72; buffer[486] = 0x41; buffer[487] = 0x61;
        
        uint32_t data_clusters = ((uint32_t)total_sectors - data_start_sector) / sectors_per_cluster;
        uint32_t free_clusters = data_clusters - 1;
        buffer[488] = free_clusters & 0xFF;
        buffer[489] = (free_clusters >> 8) & 0xFF;
        buffer[490] = (free_clusters >> 16) & 0xFF;
        buffer[491] = (free_clusters >> 24) & 0xFF;
        buffer[492] = 3; buffer[493] = 0; buffer[494] = 0; buffer[495] = 0;
        buffer[510] = 0x55; buffer[511] = 0xAA;
        
        if (ahci_write(port, part_offset + 1, 1, buffer) != 0) {
            serial_puts("[FAT] Error: Failed to write FSInfo\n");
            return -4;
        }
        if (ahci_write(port, part_offset + 7, 1, buffer) != 0) {
            serial_puts("[FAT] Error: Failed to write backup FSInfo\n");
            return -4;
        }
    }
    
    /* === STEP 3: Initialize FAT tables === */
    serial_puts("[FAT] Step 3: Initializing FAT tables...\n");
    
    fat_memset(buffer, 0, FAT_SECTOR_SIZE);
    
    if (fat_type == 32) {
        /* FAT32: 4 bytes per entry */
        buffer[0] = 0xF8; buffer[1] = 0xFF; buffer[2] = 0xFF; buffer[3] = 0x0F;
        buffer[4] = 0xFF; buffer[5] = 0xFF; buffer[6] = 0xFF; buffer[7] = 0x0F;
        buffer[8] = 0xFF; buffer[9] = 0xFF; buffer[10] = 0xFF; buffer[11] = 0x0F;
    } else if (fat_type == 16) {
        /* FAT16: 2 bytes per entry */
        buffer[0] = 0xF8; buffer[1] = 0xFF;
        buffer[2] = 0xFF; buffer[3] = 0xFF;
    } else {
        /* FAT12: 1.5 bytes per entry (first 3 entries = 4.5 bytes) */
        buffer[0] = 0xF8; buffer[1] = 0xFF; buffer[2] = 0xFF;
    }
    
    uint32_t fat1_start = reserved_sectors;
    if (ahci_write(port, part_offset + fat1_start, 1, buffer) != 0) {
        serial_puts("[FAT] Error: Failed to write FAT1\n");
        return -5;
    }
    
    uint32_t fat2_start = reserved_sectors + fat_sectors;
    if (ahci_write(port, part_offset + fat2_start, 1, buffer) != 0) {
        serial_puts("[FAT] Error: Failed to write FAT2\n");
        return -5;
    }
    
    /* Zero the rest of both FATs, all of it: what an earlier volume left there
     * would count as used space, or give a new file clusters of an old one */
    uint32_t clear_n = 64;
    uint8_t *zeros = (uint8_t *)kzalloc(clear_n * FAT_SECTOR_SIZE);
    if (!zeros) {
        serial_puts("[FAT] Error: No memory to clear the FAT\n");
        return -5;
    }
    for (uint32_t s = 1; s < fat_sectors; s += clear_n) {
        uint32_t n = fat_sectors - s < clear_n ? fat_sectors - s : clear_n;
        if (ahci_write(port, part_offset + fat1_start + s, n, zeros) != 0 ||
            ahci_write(port, part_offset + fat2_start + s, n, zeros) != 0) {
            serial_puts("[FAT] Error: Failed to clear the FAT\n");
            kfree(zeros);
            return -5;
        }
    }
    kfree(zeros);
    
    /* === STEP 4: Zero root directory === */
    serial_puts("[FAT] Step 4: Zeroing root directory...\n");
    fat_memset(buffer, 0, FAT_SECTOR_SIZE);
    
    if (fat_type == 32) {
        /* Root cluster for FAT32 */
        for (uint32_t s = 0; s < sectors_per_cluster; s++) {
            if (ahci_write(port, part_offset + data_start_sector + s, 1, buffer) != 0) {
                serial_puts("[FAT] Error: Failed to zero root directory\n");
                return -6;
            }
        }
    } else {
        /* Fixed root directory for FAT12/16 */
        uint32_t root_start = reserved_sectors + (num_fats * fat_sectors);
        for (uint32_t s = 0; s < root_dir_sectors; s++) {
            if (ahci_write(port, part_offset + root_start + s, 1, buffer) != 0) {
                serial_puts("[FAT] Error: Failed to zero root directory\n");
                return -6;
            }
        }
    }
    
    /* The label once more, as an entry of the root folder: with one only in the
     * boot sector the volume is not consistent (fsck.fat) */
    if (fat_type == 32) {
        for (int i = 0; i < 11; i++) buffer[i] = (uint8_t)valid_label[i];
        buffer[11] = FAT_ATTR_VOLUME_ID;
        if (ahci_write(port, part_offset + data_start_sector, 1, buffer) != 0) {
            serial_puts("[FAT] Error: Failed to write the volume label\n");
            return -6;
        }
    }
    
    serial_puts("[FAT] Format complete!\n");
    return 0;
}

/* ============ Filesystem Registration ============ */

static vfs_fs_type_t fat_fs_type = {
    .name = "fat",
    .mount = fat_mount,
    .unmount = fat_unmount,
    .sync = fat_sync,
    .statfs = fat_statfs,
    .reclaim = fat_reclaim,
};

static vfs_fs_type_t fat32_fs_type = {
    .name = "fat32",
    .mount = fat_mount,
    .unmount = fat_unmount,
    .sync = fat_sync,
    .statfs = fat_statfs,
    .reclaim = fat_reclaim,
};

static vfs_fs_type_t fat32_efi_fs_type = {
    .name = "fat32-efi",
    .mount = fat_mount_efi_folder,
    .unmount = fat_unmount,
    .sync = fat_sync,
    .statfs = fat_statfs,
};

void fat_init(void) {
    serial_puts("[FAT] Initializing FAT filesystem driver...\n");
    /* FAT uses direct AHCI access - block_ops will be set by fat_mount if needed */
    vfs_register_fs(&fat_fs_type);
    vfs_register_fs(&fat32_fs_type);
    vfs_register_fs(&fat32_efi_fs_type);
    serial_puts("[FAT] Ready (FAT12/16/32)\n");
}
