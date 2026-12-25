/*
 * NeolyxOS VFS Implementation
 * 
 * Virtual filesystem layer - mount, path resolution, file ops.
 * 
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "fs/vfs.h"
#include "fs/sip.h"
#include "fs/fs_log.h"
#include "mm/kheap.h"
#include "core/panic.h"

/* ============ External Dependencies ============ */

extern void serial_puts(const char *s);
extern void serial_putc(char c);

/* ============ VFS State ============ */

static vfs_mount_t mounts[VFS_MAX_MOUNTS];
static int mount_count = 0;

static vfs_file_t open_files[VFS_MAX_OPEN_FILES];
static int vfs_initialized = 0;

/* Registered filesystem types */
#define MAX_FS_TYPES 8
static vfs_fs_type_t *fs_types[MAX_FS_TYPES];
static int fs_type_count = 0;

/* Root filesystem */
static vfs_mount_t *root_mount = NULL;

/* ============ String Helpers ============ */

static int vfs_strlen(const char *s) {
    int len = 0;
    while (s[len]) len++;
    return len;
}

static void vfs_strcpy(char *dst, const char *src, int max) {
    int i = 0;
    while (src[i] && i < max - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static int vfs_strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a - *b;
}

static char vfs_lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c; }

/* Does @path start with the @n characters of @mount_path? Letter case does not
 * matter: FAT and NXFS ignore it, so "/efi" must not lead to the empty folder
 * that "/EFI" is mounted over. */
static int vfs_below(const char *path, const char *mount_path, int n) {
    int i = 0;
    while (i < n && path[i] && vfs_lower(path[i]) == vfs_lower(mount_path[i])) i++;
    return i == n;
}

static void *vfs_memset(void *s, int c, size_t n) {
    uint8_t *p = (uint8_t *)s;
    while (n--) *p++ = (uint8_t)c;
    return s;
}

/* ============ Path Helpers ============ */

/* Get parent directory path */
static int vfs_dirname(const char *path, char *dir) {
    int len = vfs_strlen(path);
    int i = len - 1;
    
    /* Skip trailing slashes */
    while (i > 0 && path[i] == '/') i--;
    
    /* Find last slash */
    while (i > 0 && path[i] != '/') i--;
    
    if (i == 0) {
        dir[0] = '/';
        dir[1] = '\0';
    } else {
        for (int j = 0; j < i; j++) dir[j] = path[j];
        dir[i] = '\0';
    }
    return 0;
}

/* Get filename from path */
static const char *vfs_basename(const char *path) {
    int len = vfs_strlen(path);
    int i = len - 1;
    
    /* Skip trailing slashes */
    while (i > 0 && path[i] == '/') i--;
    
    /* Find last slash */
    while (i > 0 && path[i - 1] != '/') i--;
    
    return &path[i];
}

/* ============ VFS Implementation ============ */

void vfs_init(void) {
    serial_puts("[VFS] Initializing virtual filesystem...\n");
    
    vfs_memset(mounts, 0, sizeof(mounts));
    vfs_memset(open_files, 0, sizeof(open_files));
    vfs_memset(fs_types, 0, sizeof(fs_types));
    
    mount_count = 0;
    fs_type_count = 0;
    vfs_initialized = 1;
    
    serial_puts("[VFS] Ready\n");
}

void vfs_register_fs(vfs_fs_type_t *fs_type) {
    if (fs_type_count < MAX_FS_TYPES) {
        fs_types[fs_type_count++] = fs_type;
        serial_puts("[VFS] Registered filesystem: ");
        serial_puts(fs_type->name);
        serial_puts("\n");
    }
}

static vfs_fs_type_t *vfs_find_fs(const char *name) {
    for (int i = 0; i < fs_type_count; i++) {
        if (vfs_strcmp(fs_types[i]->name, name) == 0) {
            return fs_types[i];
        }
    }
    return NULL;
}

int vfs_mount(const char *path, void *device, const char *fs_name, uint32_t flags) {
    if (!vfs_initialized) {
        serial_puts("[VFS] ERROR: Not initialized\n");
        return VFS_ERR_INVALID;
    }
    
    if (mount_count >= VFS_MAX_MOUNTS) {
        serial_puts("[VFS] ERROR: Max mounts reached\n");
        return VFS_ERR_NO_MEM;
    }
    
    vfs_fs_type_t *fs = vfs_find_fs(fs_name);
    if (!fs) {
        serial_puts("[VFS] ERROR: Unknown filesystem: ");
        serial_puts(fs_name);
        serial_puts("\n");
        return VFS_ERR_INVALID;
    }
    
    /* Find free mount slot */
    vfs_mount_t *mount = NULL;
    for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
        if (mounts[i].root == NULL) {
            mount = &mounts[i];
            break;
        }
    }
    
    if (!mount) return VFS_ERR_NO_MEM;
    
    /* Initialize mount */
    vfs_strcpy(mount->path, path, VFS_PATH_MAX);
    mount->device = device;
    mount->fs_type = fs;
    mount->flags = flags;
    
    /* Call filesystem mount */
    int ret = fs->mount(mount);
    if (ret != VFS_OK) {
        vfs_memset(mount, 0, sizeof(*mount));
        return ret;
    }
    
    mount_count++;
    
    /* First mount is root */
    if (vfs_strcmp(path, "/") == 0) {
        root_mount = mount;
    }
    
    serial_puts("[VFS] Mounted ");
    serial_puts(fs_name);
    serial_puts(" at ");
    serial_puts(path);
    serial_puts("\n");
    
    return VFS_OK;
}

int vfs_unmount(const char *path) {
    for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
        if (mounts[i].root && vfs_strcmp(mounts[i].path, path) == 0) {
            int rc = VFS_OK;
            if (mounts[i].fs_type->unmount) {
                rc = mounts[i].fs_type->unmount(&mounts[i]);
            }
            /* Unmounted in any case; an error says that not all is on the disk */
            vfs_memset(&mounts[i], 0, sizeof(mounts[i]));
            mount_count--;
            return rc;
        }
    }
    return VFS_ERR_NOT_FOUND;
}

/* ============ Sync (fsync, shutdown) ============ */

/* Sync one mount; logs a failure with the mount path. */
static int vfs_sync_one(vfs_mount_t *m) {
    if (!m->fs_type || !m->fs_type->sync) return VFS_OK;   /* nothing to flush (ramfs) */
    int rc = m->fs_type->sync(m);
    if (rc != VFS_OK) {
        serial_puts("[VFS] sync FAILED for volume ");
        serial_puts(m->path[0] ? m->path : "(unnamed)");
        serial_puts("\n");
        return VFS_ERR_IO;
    }
    return VFS_OK;
}

int vfs_sync_all(vfs_sync_report_t *report) {
    vfs_sync_report_t r;
    vfs_memset(&r, 0, sizeof(r));

    serial_puts("[VFS] Syncing all mounted volumes...\n");
    for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
        vfs_mount_t *m = &mounts[i];
        if (!m->root) continue;
        r.volumes++;
        if (vfs_sync_one(m) == VFS_OK) {
            r.synced++;
        } else {
            if (r.failed == 0) vfs_strcpy(r.first_failed, m->path, (int)sizeof(r.first_failed));
            r.failed++;
        }
    }

    if (r.failed == 0) {
        serial_puts("[VFS] All volumes synced\n");
    } else {
        serial_puts("[VFS] ERROR: some volumes could not be synced; first: ");
        serial_puts(r.first_failed);
        serial_puts("\n");
    }
    if (report) *report = r;
    return r.failed == 0 ? VFS_OK : VFS_ERR_IO;
}

int vfs_sync_node(vfs_node_t *node) {
    if (!node) return VFS_ERR_INVALID;
    vfs_mount_t *m = node->mount;
    if (!m) {
        /* A driver that did not record the node's volume: sync them all
         * rather than report a flush that did not happen. */
        return vfs_sync_all(NULL);
    }
    /* The node's mount must be one of ours and still mounted */
    if (m < &mounts[0] || m >= &mounts[VFS_MAX_MOUNTS] || !m->root) return VFS_ERR_INVALID;
    return vfs_sync_one(m);
}

/* Find mount point for a path */
static vfs_mount_t *vfs_find_mount(const char *path) {
    FS_DBG("[VFS_FIND_MOUNT] Looking for: ");
    FS_DBG(path);
    FS_DBG("\n");
    
    vfs_mount_t *best = root_mount;
    int best_len = 1;
    
    for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
        if (mounts[i].root == NULL) continue;
        
        int len = vfs_strlen(mounts[i].path);
        if (len > best_len && vfs_below(path, mounts[i].path, len)) {
            if (path[len] == '/' || path[len] == '\0') {
                best = &mounts[i];
                best_len = len;
            }
        }
    }
    
    if (best) {
        FS_DBG("[VFS_FIND_MOUNT] Best match: ");
        FS_DBG(best->path);
        FS_DBG("\n");
    } else {
        serial_puts("[VFS_FIND_MOUNT] No mount found!\n");
    }
    
    return best;
}

/*
 * Give back a node from vfs_resolve (see vfs.h). Only nodes a driver made
 * for one lookup are freed, and only when no open file holds them; a mount
 * root or a driver-owned node (ramfs) is left alone.
 */
void vfs_node_put(vfs_node_t *node) {
    if (!node) return;
    if (!(node->flags & VFS_NODE_TRANSIENT)) return;
    if (node->ref_count != 0) return;           /* an open file holds it */
    if (node->mount && node == node->mount->root) return;
    if (node->ops && node->ops->release) node->ops->release(node);
    node->ops = NULL;
    node->private_data = NULL;
    kfree(node);
}

vfs_node_t *vfs_resolve(const char *path) {
    if (!path || path[0] != '/') return NULL;
    
    vfs_mount_t *mount = vfs_find_mount(path);
    if (!mount || !mount->root) {
        serial_puts("[VFS_RESOLVE] No mount found\n");
        return NULL;
    }
    
    /* Skip mount path prefix */
    const char *rel_path = path + vfs_strlen(mount->path);
    while (*rel_path == '/') rel_path++;
    
    FS_DBG("[VFS_RESOLVE] Relative path: '");
    FS_DBG(rel_path);
    FS_DBG("'\n");
    
    /* If empty path, return root */
    if (*rel_path == '\0') {
        FS_DBG("[VFS_RESOLVE] Empty rel_path, returning root\n");
        return mount->root;
    }
    
    /* Walk path components */
    vfs_node_t *node = mount->root;
    char component[VFS_NAME_MAX + 1];
    int i = 0;
    
    while (*rel_path) {
        /* Extract component */
        i = 0;
        while (*rel_path && *rel_path != '/') {
            if (i < VFS_NAME_MAX) component[i++] = *rel_path;
            rel_path++;
        }
        component[i] = '\0';
        while (*rel_path == '/') rel_path++;
        
        if (i == 0) continue;
        
        FS_DBG("[VFS_RESOLVE] Looking up: '");
        FS_DBG(component);
        FS_DBG("'\n");
        
        /* Look up component */
        if (node->type != VFS_DIRECTORY) {
            FS_DBG("[VFS_RESOLVE] Node is not a directory!\n");
            vfs_node_put(node);
            return NULL;
        }
        
        if (!node->ops) {
            serial_puts("[VFS_RESOLVE] Node ops is NULL!\n");
            vfs_node_put(node);
            return NULL;
        }
        if (!node->ops->finddir) {
            serial_puts("[VFS_RESOLVE] ops->finddir is NULL!\n");
            vfs_node_put(node);
            return NULL;
        }
        
        vfs_node_t *next = node->ops->finddir(node, component);
        /* The directory walked through is done with: free it when the
         * driver made it for this lookup. The child must not point at it. */
        if (next && next->parent == node && (node->flags & VFS_NODE_TRANSIENT)) {
            next->parent = NULL;
        }
        vfs_node_put(node);
        node = next;
        if (!node) {
            FS_DBG("[VFS_RESOLVE] finddir returned NULL!\n");
            return NULL;
        }
        FS_DBG("[VFS_RESOLVE] Found component\n");
    }
    
    if (node->flags & VFS_NODE_TRANSIENT) node->parent = NULL;
    return node;
}

/*
 * @node was just written or resized: bring every other open node of the
 * same file up to date. Without this a second handle would keep the old
 * size and, after a truncate, a cluster chain that is no longer the file's.
 */
static void vfs_refresh_open(const vfs_node_t *node) {
    if (!node || node->inode == 0 || !node->ops || !node->ops->refresh) return;
    for (int i = 0; i < VFS_MAX_OPEN_FILES; i++) {
        vfs_node_t *o = open_files[i].node;
        if (!o || o == node) continue;
        if (o->mount == node->mount && o->inode == node->inode) node->ops->refresh(o, node);
    }
}

vfs_file_t *vfs_open_ex(const char *path, uint32_t mode, int *err) {
    int dummy;
    if (!err) err = &dummy;
    *err = VFS_OK;
    if (!path) {
        *err = VFS_ERR_INVALID;
        return NULL;
    }

    /* SIP check for write modes. VFS_O_RDWR is RDONLY|WRONLY, so the
     * WRONLY bit alone says whether the handle can write. */
    if ((mode & VFS_O_WRONLY) || (mode & (VFS_O_CREATE | VFS_O_TRUNC | VFS_O_APPEND))) {
        if (sip_check_path(path, SIP_OP_WRITE) != 0) {
            serial_puts("[VFS] SIP: Write denied to ");
            fs_log_path(path);
            serial_puts("\n");
            *err = VFS_ERR_PERM;
            return NULL;
        }
    } else if (sip_check_path(path, SIP_OP_READ) != 0) {
        /* SIP SECRET paths (the account store) are not readable by
         * ordinary user processes */
        serial_puts("[VFS] SIP: Read denied to ");
        fs_log_path(path);
        serial_puts("\n");
        *err = VFS_ERR_PERM;
        return NULL;
    }
    
    vfs_node_t *node = vfs_resolve(path);
    if (node && (mode & VFS_O_CREATE) && (mode & VFS_O_EXCL)) {
        vfs_node_put(node);
        *err = VFS_ERR_EXIST;
        return NULL;
    }
    if (!node && (mode & VFS_O_CREATE)) {
        /* Create the file; its parent directory must already exist */
        int rc = vfs_create(path, VFS_FILE, 0644);
        if (rc != VFS_OK && rc != VFS_ERR_EXIST) {
            serial_puts("[VFS_OPEN] create failed for ");
            fs_log_path(path);
            serial_puts("\n");
            *err = rc;
            return NULL;
        }
        node = vfs_resolve(path);
    }
    if (!node) {
        serial_puts("[VFS] Open failed, not found: ");
        fs_log_path(path);
        serial_puts("\n");
        *err = VFS_ERR_NOT_FOUND;
        return NULL;
    }
    
    int writing = (mode & VFS_O_WRONLY) != 0;   /* VFS_O_RDWR includes this bit */
    if (writing && node->type == VFS_DIRECTORY) {
        serial_puts("[VFS_OPEN] cannot open a directory for writing: ");
        fs_log_path(path);
        serial_puts("\n");
        vfs_node_put(node);
        *err = VFS_ERR_IS_DIR;
        return NULL;
    }
    
    /* Find free file handle */
    vfs_file_t *file = NULL;
    for (int i = 0; i < VFS_MAX_OPEN_FILES; i++) {
        if (open_files[i].node == NULL) {
            file = &open_files[i];
            break;
        }
    }
    
    if (!file) {
        serial_puts("[VFS_OPEN] No free file handles: ");
        fs_log_path(path);
        serial_puts("\n");
        vfs_node_put(node);
        *err = VFS_ERR_NFILE;
        return NULL;
    }
    
    /* Call filesystem open */
    if (node->ops && node->ops->open) {
        if (node->ops->open(node, mode) != VFS_OK) {
            serial_puts("[VFS_OPEN] Filesystem open() failed: ");
            fs_log_path(path);
            serial_puts("\n");
            vfs_node_put(node);
            *err = VFS_ERR_IO;
            return NULL;
        }
    }
    
    /* Truncate before the handle is handed out */
    if (writing && (mode & VFS_O_TRUNC) && node->size > 0) {
        if (!node->ops || !node->ops->truncate || node->ops->truncate(node, 0) != VFS_OK) {
            serial_puts("[VFS_OPEN] truncate failed for ");
            fs_log_path(path);
            serial_puts("\n");
            if (node->ops && node->ops->close) node->ops->close(node);
            vfs_refresh_open(node);
            vfs_node_put(node);
            *err = VFS_ERR_IO;
            return NULL;
        }
        vfs_refresh_open(node);
    }
    
    file->node = node;
    file->offset = (writing && (mode & VFS_O_APPEND)) ? node->size : 0;
    file->mode = mode;
    file->flags = 0;
    node->ref_count++;
    
    /* File-access audit: one line per open. The inode tells files apart
     * whose names are hidden. */
    serial_puts(writing ? "[VFS] Opened for writing: " : "[VFS] Opened: ");
    fs_log_path(path);
    serial_puts(" inode ");
    fs_log_u64(node->inode);
    serial_puts("\n");
    return file;
}

vfs_file_t *vfs_open(const char *path, uint32_t mode) {
    return vfs_open_ex(path, mode, NULL);
}

int vfs_close(vfs_file_t *file) {
    if (!file || !file->node) return VFS_ERR_INVALID;
    
    if (file->node->ops && file->node->ops->close) {
        file->node->ops->close(file->node);
    }
    
    vfs_node_t *node = file->node;
    if (node->ref_count > 0) node->ref_count--;
    file->node = NULL;
    file->offset = 0;
    vfs_node_put(node);     /* frees a per-lookup node no other handle holds */
    
    return VFS_OK;
}

int64_t vfs_read(vfs_file_t *file, void *buffer, uint64_t size) {
    if (!file || !file->node) return VFS_ERR_INVALID;
    if (!(file->mode & VFS_O_RDONLY) && !(file->mode & VFS_O_RDWR)) {
        return VFS_ERR_PERM;
    }
    
    if (!file->node->ops || !file->node->ops->read) {
        return VFS_ERR_IO;
    }
    
    int64_t read = file->node->ops->read(file->node, buffer, file->offset, size);
    if (read > 0) {
        file->offset += read;
    }
    
    return read;
}

int64_t vfs_write(vfs_file_t *file, const void *buffer, uint64_t size) {
    if (!file || !file->node) return VFS_ERR_INVALID;
    /* VFS_O_RDWR is VFS_O_RDONLY | VFS_O_WRONLY, so the write bit decides */
    if (!(file->mode & VFS_O_WRONLY)) {
        return VFS_ERR_PERM;
    }
    
    if (!file->node->ops || !file->node->ops->write) {
        return VFS_ERR_IO;
    }
    
    int64_t written = file->node->ops->write(file->node, buffer, file->offset, size);
    if (written > 0) {
        file->offset += written;
        if (file->offset > file->node->size) {
            file->node->size = file->offset;
        }
    }
    /* Also after an error: a partial write may have extended the file */
    vfs_refresh_open(file->node);
    
    return written;
}

int vfs_truncate(vfs_file_t *file, uint64_t size) {
    if (!file || !file->node) return VFS_ERR_INVALID;
    if (!(file->mode & VFS_O_WRONLY)) return VFS_ERR_PERM;
    vfs_node_t *node = file->node;
    if (node->type != VFS_FILE) return VFS_ERR_INVALID;
    if (!node->ops || !node->ops->truncate) return VFS_ERR_READ_ONLY;
    
    int rc = node->ops->truncate(node, size);
    /* Also after an error, so no handle disagrees with the others */
    vfs_refresh_open(node);
    if (rc != VFS_OK) {
        serial_puts("[VFS] Truncate failed: ");
        fs_log_name(node->name);
        serial_puts("\n");
    }
    return rc;
}

int vfs_statfs(const char *path, vfs_statfs_t *out) {
    if (!path || !out) return VFS_ERR_INVALID;
    vfs_node_t *node = vfs_resolve(path);
    if (!node) return VFS_ERR_NOT_FOUND;
    vfs_mount_t *m = node->mount ? node->mount : vfs_find_mount(path);
    vfs_node_put(node);
    if (!m || !m->root || !m->fs_type) return VFS_ERR_NOT_FOUND;
    
    vfs_memset(out, 0, sizeof(*out));
    vfs_strcpy(out->fs_type, m->fs_type->name, (int)sizeof(out->fs_type));
    vfs_strcpy(out->mount_path, m->path, (int)sizeof(out->mount_path));
    if (m->fs_type->statfs) return m->fs_type->statfs(m, out);
    
    /* Drivers without the hook (ramfs, ntfs) cannot count their space;
     * they are read-only when no file can be created or resized. */
    out->free_blocks = VFS_FREE_UNKNOWN;
    out->read_only = !m->root->ops || (!m->root->ops->create && !m->root->ops->truncate);
    return VFS_OK;
}

static void vfs_log_number(uint64_t n) {
    char text[21];
    int i = 20;
    text[i] = '\0';
    do { text[--i] = (char)('0' + n % 10); n /= 10; } while (n);
    serial_puts(text + i);
}

int vfs_reclaim(const char *path, uint64_t from, vfs_reclaim_t *out) {
    if (!path || !out) return VFS_ERR_INVALID;
    vfs_memset(out, 0, sizeof(*out));
    vfs_node_t *node = vfs_resolve(path);
    if (!node) return VFS_ERR_NOT_FOUND;
    vfs_mount_t *m = node->mount;
    vfs_node_put(node);
    if (!m || !m->root || !m->fs_type || !m->fs_type->reclaim) return VFS_ERR_INVALID;
    
    int rc = m->fs_type->reclaim(m, from, out);
    if (rc != VFS_OK) {
        vfs_memset(out, 0, sizeof(*out));
        serial_puts("[VFS] Lost space could not be freed on ");
        serial_puts(m->path);
        serial_puts("\n");
    } else if (out->blocks || out->files) {
        serial_puts("[VFS] Freed lost space on ");
        serial_puts(m->path);
        serial_puts(": blocks ");
        vfs_log_number(out->blocks);
        serial_puts(", files ");
        vfs_log_number(out->files);
        serial_puts("\n");
    }
    return rc;
}

int64_t vfs_seek(vfs_file_t *file, int64_t offset, int whence) {
    if (!file || !file->node) return VFS_ERR_INVALID;
    
    int64_t new_offset;
    switch (whence) {
        case VFS_SEEK_SET:
            new_offset = offset;
            break;
        case VFS_SEEK_CUR:
            new_offset = file->offset + offset;
            break;
        case VFS_SEEK_END:
            new_offset = file->node->size + offset;
            break;
        default:
            return VFS_ERR_INVALID;
    }
    
    if (new_offset < 0) return VFS_ERR_INVALID;
    file->offset = new_offset;
    return new_offset;
}

int vfs_stat(const char *path, vfs_node_t *node) {
    if (!node) return VFS_ERR_INVALID;
    vfs_node_t *found = vfs_resolve(path);
    if (!found) return VFS_ERR_NOT_FOUND;
    
    /* Copy node info; the pointers would outlive the node they belong to */
    *node = *found;
    node->private_data = NULL;
    node->parent = NULL;
    node->ref_count = 0;
    node->flags = 0;
    vfs_node_put(found);
    return VFS_OK;
}

int vfs_readdir(const char *path, vfs_dirent_t *entries, uint32_t count, uint32_t *read) {
    /* Listing a SIP SECRET directory is reading it */
    if (sip_check_path(path, SIP_OP_READ) != 0) return VFS_ERR_PERM;
    vfs_node_t *dir = vfs_resolve(path);
    if (!dir) return VFS_ERR_NOT_FOUND;
    int rc;
    if (dir->type != VFS_DIRECTORY) {
        rc = VFS_ERR_NOT_DIR;
    } else if (!dir->ops || !dir->ops->readdir) {
        rc = VFS_ERR_IO;
    } else {
        rc = dir->ops->readdir(dir, entries, count, read);
    }
    vfs_node_put(dir);
    return rc;
}

/*
 * Is the last component of @path "." or ".."? Those name the directory
 * itself or its parent and must never be created, deleted or renamed.
 */
static int vfs_is_dot_name(const char *name) {
    if (!name) return 1;
    if (name[0] == '.' && name[1] == '\0') return 1;
    if (name[0] == '.' && name[1] == '.' && name[2] == '\0') return 1;
    return 0;
}

/*
 * May @name be given to something new? The rules every file system shares: a
 * "/" (from a path that ends in one) would make a name no path can reach, and
 * control characters forge lines in logs and listings. A driver may refuse
 * more; FAT does.
 */
static int vfs_name_ok(const char *name) {
    if (!name || !name[0] || vfs_is_dot_name(name)) return 0;
    for (const char *p = name; *p; p++) {
        if (*p == '/' || (unsigned char)*p < 0x20 || *p == 0x7F) return 0;
    }
    return 1;
}

/*
 * Is the on-disk object behind @node held open? FAT nodes are created per
 * lookup, so compare the mount and the entry location (inode), not the
 * node pointer. Deleting or moving an open file would leave its handle
 * writing through a stale directory entry.
 */
static int vfs_node_busy(const vfs_node_t *node) {
    if (!node || node->inode == 0) return 0;
    for (int i = 0; i < VFS_MAX_OPEN_FILES; i++) {
        const vfs_node_t *o = open_files[i].node;
        if (o && o->mount == node->mount && o->inode == node->inode) return 1;
    }
    return 0;
}

int vfs_create(const char *path, vfs_type_t type, uint32_t perms) {
    if (!path || path[0] != '/') return VFS_ERR_INVALID;
    if (vfs_strlen(path) >= VFS_PATH_MAX) return VFS_ERR_INVALID;
    
    const char *name = vfs_basename(path);
    if (!vfs_name_ok(name)) return VFS_ERR_INVALID;
    
    /* Existing entries are reported as such, not as a protection hit */
    vfs_node_t *existing = vfs_resolve(path);
    if (existing) {
        vfs_node_put(existing);
        return VFS_ERR_EXIST;
    }
    
    /* SIP check before creating */
    if (sip_check_path(path, type == VFS_DIRECTORY ? SIP_OP_MKDIR : SIP_OP_CREATE) != 0) {
        serial_puts("[VFS] SIP: Create denied at ");
        fs_log_path(path);
        serial_puts("\n");
        return VFS_ERR_PERM;
    }
    
    char parent_path[VFS_PATH_MAX];
    vfs_dirname(path, parent_path);
    
    vfs_node_t *parent = vfs_resolve(parent_path);
    if (!parent) return VFS_ERR_NOT_FOUND;
    if (parent->type != VFS_DIRECTORY) {
        vfs_node_put(parent);
        return VFS_ERR_NOT_DIR;
    }
    
    if (!parent->ops || !parent->ops->create) {
        vfs_node_put(parent);
        return VFS_ERR_IO;
    }
    
    int rc = parent->ops->create(parent, name, type, perms);
    vfs_node_put(parent);
    serial_puts(rc == VFS_OK ? "[VFS] Created: " : "[VFS] Create failed: ");
    fs_log_path(path);
    serial_puts("\n");
    return rc;
}

int vfs_unlink(const char *path) {
    if (!path || path[0] != '/') return VFS_ERR_INVALID;
    if (vfs_strlen(path) >= VFS_PATH_MAX) return VFS_ERR_INVALID;
    
    const char *name = vfs_basename(path);
    if (!name[0] || name[0] == '/' || vfs_is_dot_name(name)) return VFS_ERR_INVALID;
    
    /* SIP check before deleting */
    if (sip_check_path(path, SIP_OP_DELETE) != 0) {
        serial_puts("[VFS] SIP: Delete denied for ");
        fs_log_path(path);
        serial_puts("\n");
        return VFS_ERR_PERM;
    }
    
    vfs_node_t *node = vfs_resolve(path);
    if (!node) return VFS_ERR_NOT_FOUND;
    int is_root = node->mount && node == node->mount->root;     /* a mount point */
    int busy = !is_root && vfs_node_busy(node);
    vfs_node_put(node);
    if (is_root) return VFS_ERR_BUSY;
    if (busy) {
        serial_puts("[VFS] Delete refused, file is open: ");
        fs_log_path(path);
        serial_puts("\n");
        return VFS_ERR_BUSY;
    }
    
    char parent_path[VFS_PATH_MAX];
    vfs_dirname(path, parent_path);
    
    vfs_node_t *parent = vfs_resolve(parent_path);
    if (!parent) return VFS_ERR_NOT_FOUND;
    
    if (!parent->ops || !parent->ops->unlink) {
        vfs_node_put(parent);
        return VFS_ERR_IO;
    }
    
    int rc = parent->ops->unlink(parent, name);
    vfs_node_put(parent);
    serial_puts(rc == VFS_OK ? "[VFS] Deleted: " : "[VFS] Delete failed: ");
    fs_log_path(path);
    serial_puts("\n");
    return rc;
}

int vfs_rename(const char *old_path, const char *new_path) {
    if (!old_path || !new_path || old_path[0] != '/' || new_path[0] != '/') {
        return VFS_ERR_INVALID;
    }
    if (vfs_strlen(old_path) >= VFS_PATH_MAX || vfs_strlen(new_path) >= VFS_PATH_MAX) {
        return VFS_ERR_INVALID;
    }
    
    const char *old_name = vfs_basename(old_path);
    const char *new_name = vfs_basename(new_path);
    if (!old_name[0] || old_name[0] == '/' || vfs_is_dot_name(old_name) ||
        !vfs_name_ok(new_name)) {
        return VFS_ERR_INVALID;
    }
    
    /* Both ends are checked: taking a file out of a protected place and
     * putting one into a protected place are both modifications. */
    if (sip_check_path(old_path, SIP_OP_RENAME) != 0 ||
        sip_check_path(new_path, SIP_OP_RENAME) != 0) {
        serial_puts("[VFS] SIP: Rename denied: ");
        fs_log_path(old_path);
        serial_puts(" -> ");
        fs_log_path(new_path);
        serial_puts("\n");
        return VFS_ERR_PERM;
    }
    
    vfs_node_t *node = vfs_resolve(old_path);
    if (!node) return VFS_ERR_NOT_FOUND;
    int is_root = node->mount && node == node->mount->root;
    int busy = !is_root && vfs_node_busy(node);
    vfs_mount_t *node_mount = node->mount;
    vfs_node_put(node);
    if (is_root) return VFS_ERR_BUSY;
    if (busy) {
        serial_puts("[VFS] Rename refused, file is open: ");
        fs_log_path(old_path);
        serial_puts("\n");
        return VFS_ERR_BUSY;
    }
    
    char old_dir[VFS_PATH_MAX], new_dir[VFS_PATH_MAX];
    vfs_dirname(old_path, old_dir);
    vfs_dirname(new_path, new_dir);
    
    vfs_node_t *old_parent = vfs_resolve(old_dir);
    vfs_node_t *new_parent = vfs_resolve(new_dir);
    int pre = VFS_OK;                   /* refused before the driver is asked */
    if (!old_parent || !new_parent) {
        pre = VFS_ERR_NOT_FOUND;
    } else if (new_parent->type != VFS_DIRECTORY) {
        pre = VFS_ERR_NOT_DIR;
    } else if (old_parent->mount != new_parent->mount || node_mount != old_parent->mount) {
        /* A rename never crosses volumes; callers copy and delete instead */
        pre = VFS_ERR_INVALID;
    } else if (!old_parent->ops || !old_parent->ops->rename) {
        pre = VFS_ERR_IO;
    }
    int rc = pre;
    if (pre == VFS_OK) {
        rc = old_parent->ops->rename(old_parent, old_name, new_parent, new_name);
    }
    vfs_node_put(old_parent);
    vfs_node_put(new_parent);
    if (pre != VFS_OK) return pre;
    
    serial_puts(rc == VFS_OK ? "[VFS] Renamed: " : "[VFS] Rename failed: ");
    fs_log_path(old_path);
    serial_puts(" -> ");
    fs_log_path(new_path);
    serial_puts("\n");
    return rc;
}

/*
 * vfs_makedirs - Create directory and all parent directories
 * Like 'mkdir -p' - creates /a, /a/b, /a/b/c for path "/a/b/c"
 */
int vfs_makedirs(const char *path, uint32_t perms) {
    if (!path || path[0] != '/') return VFS_ERR_INVALID;
    
    /* Work buffer for building partial paths */
    char partial[VFS_PATH_MAX];
    int idx = 0;
    const char *p = path + 1;  /* Skip leading slash */
    
    /* Create each component */
    while (*p) {
        /* Build partial path up to next component */
        partial[idx++] = '/';
        while (*p && *p != '/') {
            if (idx < VFS_PATH_MAX - 1) {
                partial[idx++] = *p;
            }
            p++;
        }
        partial[idx] = '\0';
        
        /* Skip duplicate slashes */
        while (*p == '/') p++;
        
        /* Try to create this directory */
        int result = vfs_create(partial, VFS_DIRECTORY, perms);
        
        if (result != VFS_OK && result != VFS_ERR_EXIST) {
            /* An existing directory is fine */
            /* Log the failure but continue anyway */
            serial_puts("[VFS] makedirs: failed at ");
            fs_log_path(partial);
            serial_puts("\n");
        }
    }
    
    /* Return success if final directory exists or was created */
    vfs_node_t *check = vfs_resolve(path);
    if (!check) return VFS_ERR_NOT_FOUND;
    vfs_node_put(check);
    return VFS_OK;
}
