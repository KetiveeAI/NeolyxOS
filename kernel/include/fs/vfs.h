/*
 * NeolyxOS Virtual File System
 * 
 * VFS abstraction layer for all filesystem types.
 * Supports mounting multiple filesystems.
 * 
 * Design:
 *   - VFS nodes (vnodes) for all files/directories
 *   - Mount points for different filesystems
 *   - File operations abstraction
 *   - Path resolution
 * 
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_VFS_H
#define NEOLYX_VFS_H

#include <stdint.h>
#include <stddef.h>

/* ============ VFS Constants ============ */

#define VFS_NAME_MAX        255
#define VFS_PATH_MAX        1024
#define VFS_MAX_MOUNTS      16
#define VFS_MAX_OPEN_FILES  1024    /* system-wide (beta-process-abi.md 4.1) */

/* File types */
typedef enum {
    VFS_FILE        = 1,
    VFS_DIRECTORY   = 2,
    VFS_SYMLINK     = 3,
    VFS_DEVICE      = 4,
    VFS_PIPE        = 5,
    VFS_SOCKET      = 6,
} vfs_type_t;

/* File open modes */
#define VFS_O_RDONLY    0x0001
#define VFS_O_WRONLY    0x0002
#define VFS_O_RDWR      0x0003
#define VFS_O_CREATE    0x0100
#define VFS_O_TRUNC     0x0200
#define VFS_O_APPEND    0x0400
#define VFS_O_EXCL      0x0800  /* with CREATE: fail with VFS_ERR_EXIST if it exists */

/* Seek modes */
#define VFS_SEEK_SET    0
#define VFS_SEEK_CUR    1
#define VFS_SEEK_END    2

/* ============ Error Codes ============ */

#define VFS_OK              0
#define VFS_ERR_NOT_FOUND   (-1)
#define VFS_ERR_PERM        (-2)
#define VFS_ERR_IO          (-3)
#define VFS_ERR_NO_MEM      (-4)
#define VFS_ERR_EXIST       (-5)
#define VFS_ERR_NOT_DIR     (-6)
#define VFS_ERR_IS_DIR      (-7)
#define VFS_ERR_NOT_EMPTY   (-8)
#define VFS_ERR_BUSY        (-9)
#define VFS_ERR_INVALID     (-10)
#define VFS_ERR_NO_SPACE    (-11)
#define VFS_ERR_READ_ONLY   (-12)
#define VFS_ERR_NFILE       (-13)   /* system open-file table full */
#define VFS_ERR_FBIG        (-14)   /* larger than the filesystem can store */

/* ============ VFS Structures ============ */

/* Forward declarations */
struct vfs_node;
struct vfs_mount;
struct vfs_operations;

/* VFS Node (file/directory/device) */
typedef struct vfs_node {
    char name[VFS_NAME_MAX + 1];
    vfs_type_t type;
    uint32_t permissions;           /* rwxrwxrwx */
    uint32_t uid;                   /* Owner user ID */
    uint32_t gid;                   /* Owner group ID */
    uint64_t size;                  /* File size */
    uint64_t created;               /* Creation time */
    uint64_t modified;              /* Modification time */
    uint64_t accessed;              /* Access time */
    
    uint64_t inode;                 /* Inode number */
    uint32_t ref_count;             /* Open files holding this node */
    uint32_t flags;                 /* VFS_NODE_* */
    
    struct vfs_mount *mount;        /* Mount point this node belongs to */
    struct vfs_node *parent;        /* Parent directory; NULL for a node from
                                     * vfs_resolve, whose parent is gone */
    struct vfs_operations *ops;     /* File operations */
    
    void *private_data;             /* Filesystem-specific data */
} vfs_node_t;

/*
 * Node flags.
 *
 * VFS_NODE_TRANSIENT: the driver allocated this node for one lookup
 * (finddir) with kzalloc, as FAT and NXFS do. The VFS frees it in
 * vfs_node_put once no open file holds it (ref_count 0), calling the
 * driver's release op first. Nodes without the flag (mount roots, ramfs
 * nodes) belong to their driver and are never freed by the VFS.
 */
#define VFS_NODE_TRANSIENT  0x00000001u

/* Directory entry for listing */
typedef struct {
    char name[VFS_NAME_MAX + 1];
    vfs_type_t type;
    uint64_t inode;
    uint64_t size;
} vfs_dirent_t;

/* Open file handle */
typedef struct {
    vfs_node_t *node;
    uint64_t offset;
    uint32_t mode;
    uint32_t flags;
} vfs_file_t;

/* File operations (per filesystem) */
typedef struct vfs_operations {
    /* File operations */
    int (*open)(vfs_node_t *node, uint32_t mode);
    int (*close)(vfs_node_t *node);
    int64_t (*read)(vfs_node_t *node, void *buffer, uint64_t offset, uint64_t size);
    int64_t (*write)(vfs_node_t *node, const void *buffer, uint64_t offset, uint64_t size);
    
    /* Directory operations */
    int (*readdir)(vfs_node_t *dir, vfs_dirent_t *entries, uint32_t count, uint32_t *read);
    vfs_node_t *(*finddir)(vfs_node_t *dir, const char *name);
    
    /* File management */
    int (*create)(vfs_node_t *parent, const char *name, vfs_type_t type, uint32_t perms);
    int (*unlink)(vfs_node_t *parent, const char *name);
    int (*rename)(vfs_node_t *old_parent, const char *old_name, 
                  vfs_node_t *new_parent, const char *new_name);
    int (*truncate)(vfs_node_t *node, uint64_t size);
    
    /* Attributes */
    int (*stat)(vfs_node_t *node);
    int (*chmod)(vfs_node_t *node, uint32_t mode);
    int (*chown)(vfs_node_t *node, uint32_t uid, uint32_t gid);
    
    /* Optional. Drivers that create a node per lookup cache the size and
     * the block map in it, so two opens of one file have separate copies.
     * Copy that state from @src, which was just written or resized, into
     * @dst, another node of the same file (same mount and inode). */
    void (*refresh)(vfs_node_t *dst, const vfs_node_t *src);

    /* Optional. Free what a VFS_NODE_TRANSIENT node owns besides itself
     * (NXFS: its inode copy). Called by vfs_node_put just before the VFS
     * frees the node; the node must not be used afterwards. */
    void (*release)(vfs_node_t *node);
} vfs_operations_t;

/* Volume information (statfs) */
#define VFS_FREE_UNKNOWN    0xFFFFFFFFFFFFFFFFULL
typedef struct {
    char     fs_type[16];           /* "fat32", "nxfs", "ramfs", ... */
    uint32_t block_size;            /* bytes; 0 when the volume has no blocks */
    int      read_only;             /* nothing on the volume can be changed */
    uint64_t total_blocks;
    uint64_t free_blocks;           /* VFS_FREE_UNKNOWN when it cannot tell */
    char     mount_path[VFS_PATH_MAX];
} vfs_statfs_t;

/* What vfs_reclaim() did in one call */
typedef struct {
    uint64_t next;                  /* where to go on, 0 when the volume is done */
    uint64_t blocks;                /* blocks or clusters freed */
    uint64_t files;                 /* inodes freed, on volumes that have them */
} vfs_reclaim_t;

/* Filesystem type */
typedef struct {
    const char *name;               /* e.g., "nxfs", "nxfs_enc" */
    int (*mount)(struct vfs_mount *mount);
    int (*unmount)(struct vfs_mount *mount);
    int (*sync)(struct vfs_mount *mount);
    /* Optional: fill block_size, read_only and the block counts. fs_type
     * holds the type name on entry and may be made more precise. */
    int (*statfs)(struct vfs_mount *mount, vfs_statfs_t *out);
    /* Optional: see vfs_reclaim() */
    int (*reclaim)(struct vfs_mount *mount, uint64_t from, vfs_reclaim_t *out);
} vfs_fs_type_t;

/* Mount point */
typedef struct vfs_mount {
    char path[VFS_PATH_MAX];        /* Mount path */
    vfs_node_t *root;               /* Root node of mounted filesystem */
    vfs_fs_type_t *fs_type;         /* Filesystem type */
    void *device;                   /* Block device */
    uint32_t flags;                 /* Mount flags (read-only, etc.) */
    void *private_data;             /* Filesystem-specific mount data */
} vfs_mount_t;

/* ============ VFS API ============ */

/**
 * Initialize the VFS.
 */
void vfs_init(void);

/**
 * Mount a filesystem.
 * 
 * @param path      Mount point path
 * @param device    Block device
 * @param fs_type   Filesystem type name (e.g., "nxfs")
 * @param flags     Mount flags
 * @return VFS_OK on success, error code otherwise
 */
int vfs_mount(const char *path, void *device, const char *fs_type, uint32_t flags);

/**
 * Unmount a filesystem.
 * 
 * @param path Mount point path
 * @return VFS_OK on success, VFS_ERR_NOT_FOUND when nothing is mounted there;
 *         another error means that the volume is unmounted, but its last
 *         writes failed
 */
int vfs_unmount(const char *path);

/* Result of vfs_sync_all */
typedef struct {
    uint32_t volumes;               /* mounted volumes looked at */
    uint32_t synced;                /* volumes whose sync succeeded */
    uint32_t failed;                /* volumes whose sync failed */
    char first_failed[64];          /* mount path of the first failure (cut to fit), or "" */
} vfs_sync_report_t;

/**
 * Put every mounted volume's writes on its media: each filesystem's sync,
 * which also flushes the drive's write cache. A failure on one volume does
 * not skip the others; every failure is logged with its mount path.
 *
 * @param report  Optional; filled in when not NULL
 * @return VFS_OK when every volume synced, VFS_ERR_IO otherwise
 */
int vfs_sync_all(vfs_sync_report_t *report);

/**
 * Sync the one volume a node lives on (fsync). Volumes without a sync
 * operation (ramfs) have nothing to flush and return VFS_OK. A node that
 * does not know its volume syncs every volume.
 *
 * @return VFS_OK, VFS_ERR_INVALID for a bad node, VFS_ERR_IO on failure
 */
int vfs_sync_node(vfs_node_t *node);

/**
 * Open a file.
 * 
 * @param path  File path
 * @param mode  Open mode (VFS_O_RDONLY, etc.)
 * @return File handle or NULL on error
 */
vfs_file_t *vfs_open(const char *path, uint32_t mode);

/**
 * Open a file and report why it failed.
 *
 * @param path  File path (absolute)
 * @param mode  VFS_O_* bits
 * @param err   Out: VFS_OK, or the VFS_ERR_* reason when NULL is returned
 *              (may be NULL)
 * @return File handle or NULL on error
 */
vfs_file_t *vfs_open_ex(const char *path, uint32_t mode, int *err);

/**
 * Close a file.
 * 
 * @param file File handle
 * @return VFS_OK on success
 */
int vfs_close(vfs_file_t *file);

/**
 * Read from a file.
 * 
 * @param file   File handle
 * @param buffer Buffer to read into
 * @param size   Number of bytes to read
 * @return Number of bytes read, or negative error
 */
int64_t vfs_read(vfs_file_t *file, void *buffer, uint64_t size);

/**
 * Write to a file.
 * 
 * @param file   File handle
 * @param buffer Data to write
 * @param size   Number of bytes to write
 * @return Number of bytes written, or negative error
 */
int64_t vfs_write(vfs_file_t *file, const void *buffer, uint64_t size);

/**
 * Set the length of an open regular file. Growing adds zeros, shrinking
 * gives the space back. The offset does not move. Every other open handle
 * of the same file sees the new length.
 *
 * @param file File handle, open for writing
 * @param size New length in bytes
 * @return VFS_OK, VFS_ERR_PERM (not open for writing), VFS_ERR_INVALID (not
 *         a regular file), VFS_ERR_FBIG, VFS_ERR_NO_SPACE, VFS_ERR_IO, or
 *         VFS_ERR_READ_ONLY when the filesystem cannot change files
 */
int vfs_truncate(vfs_file_t *file, uint64_t size);

/**
 * Describe the volume that holds a path.
 *
 * @param path Existing path (absolute)
 * @param out  Filled in on success
 * @return VFS_OK, VFS_ERR_NOT_FOUND, VFS_ERR_INVALID or VFS_ERR_IO
 */
int vfs_statfs(const char *path, vfs_statfs_t *out);

/**
 * Free lost space: blocks that are marked as used and that no name leads to,
 * after a power cut or a disk error. What they hold is not erased.
 * One call does a part of the volume, and none of it unless every directory
 * could be read and makes sense. Files that have a name are never changed.
 *
 * @param path Existing path on the volume (absolute)
 * @param from 0, then out->next of the call before, until that is 0
 * @param out  Filled in on success
 * @return VFS_OK, VFS_ERR_NOT_FOUND, VFS_ERR_INVALID (also: the filesystem
 *         cannot do it), VFS_ERR_READ_ONLY, VFS_ERR_NO_MEM or VFS_ERR_IO
 *         (also: the volume is damaged)
 */
int vfs_reclaim(const char *path, uint64_t from, vfs_reclaim_t *out);

/**
 * Seek in a file.
 * 
 * @param file   File handle
 * @param offset Offset
 * @param whence SEEK_SET, SEEK_CUR, or SEEK_END
 * @return New offset or negative error
 */
int64_t vfs_seek(vfs_file_t *file, int64_t offset, int whence);

/**
 * Get file information.
 * 
 * @param path Path to file
 * @param node Node structure to fill: a copy of the file's fields. Its
 *             private_data and parent are NULL (the node they came from
 *             is released), so use only the plain fields.
 * @return VFS_OK on success
 */
int vfs_stat(const char *path, vfs_node_t *node);

/**
 * List directory contents.
 * 
 * @param path    Directory path
 * @param entries Array to fill
 * @param count   Maximum entries to return
 * @param read    Actual entries read
 * @return VFS_OK on success
 */
int vfs_readdir(const char *path, vfs_dirent_t *entries, uint32_t count, uint32_t *read);

/**
 * Create a file or directory.
 * 
 * @param path  Path to create
 * @param type  VFS_FILE or VFS_DIRECTORY
 * @param perms Permissions
 * @return VFS_OK on success
 */
int vfs_create(const char *path, vfs_type_t type, uint32_t perms);

/**
 * Delete a file or empty directory.
 * 
 * @param path Path to delete
 * @return VFS_OK on success
 */
int vfs_unlink(const char *path);

/**
 * Rename or move a file or directory within one volume.
 * Fails with VFS_ERR_EXIST if @new_path exists, VFS_ERR_INVALID across
 * volumes or when moving a directory into itself, VFS_ERR_BUSY if the
 * file is open, and VFS_ERR_PERM when System Integrity Protection refuses
 * either path.
 *
 * @param old_path Existing path
 * @param new_path New path (its parent directory must exist)
 * @return VFS_OK on success
 */
int vfs_rename(const char *old_path, const char *new_path);

/**
 * Create a directory and all parent directories.
 * Like 'mkdir -p' - creates intermediate directories as needed.
 * 
 * @param path Full path to create
 * @param perms Permissions for directories
 * @return VFS_OK on success
 */
int vfs_makedirs(const char *path, uint32_t perms);

/**
 * Resolve a path to a VFS node.
 *
 * The caller owns the result and must give it back with vfs_node_put when
 * done, on every path (FAT and NXFS make a new node per lookup; without
 * the put each lookup loses it). vfs_open keeps the node for the open
 * file and vfs_close gives it back. Nodes the walk passes through are
 * released inside, so the result's parent is NULL.
 *
 * @param path Full path
 * @return VFS node or NULL
 */
vfs_node_t *vfs_resolve(const char *path);

/**
 * Give back a node from vfs_resolve. Frees it when the driver made it for
 * the lookup (VFS_NODE_TRANSIENT) and no open file holds it; does nothing
 * for NULL, mount roots and driver-owned nodes.
 */
void vfs_node_put(vfs_node_t *node);

/**
 * Register a filesystem type.
 * 
 * @param fs_type Filesystem type structure
 */
void vfs_register_fs(vfs_fs_type_t *fs_type);

#endif /* NEOLYX_VFS_H */
