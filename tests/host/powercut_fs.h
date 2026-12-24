/*
 * The file system callbacks of the install engine (nxinstall_fs_t) on the
 * kernel's VFS, as desktop/shell/app_install.c has them on the syscalls. For
 * the power-cut tests; include it after powercut_disk.h and nxinstall.h.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#ifndef POWERCUT_FS_H
#define POWERCUT_FS_H

/* ============ Engine callbacks: as in desktop/shell/app_install.c ============ */

static int cb_kind(void *ctx, const char *path) {
    (void)ctx;
    vfs_node_t *n = vfs_resolve(path);
    int kind = !n ? NXINSTALL_KIND_NONE : n->type == VFS_DIRECTORY ? NXINSTALL_KIND_DIR : NXINSTALL_KIND_FILE;
    vfs_node_put(n);
    return kind;
}
static int cb_mkdir(void *ctx, const char *path) {
    (void)ctx;
    return vfs_create(path, VFS_DIRECTORY, 0755) == VFS_OK ? 0 : -1;
}
static int cb_write(void *ctx, const char *path, const uint8_t *data, uint32_t size, int exec) {
    (void)ctx; (void)exec;
    if (write_all(path, data, size, VFS_O_EXCL) == 0) return 0;
    (void)vfs_unlink(path);
    return -1;
}
static long cb_read(void *ctx, const char *path, uint8_t *buf, uint32_t cap) {
    (void)ctx;
    return read_all(path, buf, cap);
}
static int cb_rename(void *ctx, const char *from, const char *to) {
    (void)ctx;
    return vfs_rename(from, to) == VFS_OK ? 0 : -1;
}
static int cb_remove_tree(void *ctx, const char *path) {
    vfs_node_t *n = vfs_resolve(path);
    if (!n) return 0;
    int is_dir = n->type == VFS_DIRECTORY;
    vfs_node_put(n);
    int r = vfs_unlink(path);
    if (r == VFS_OK) return 0;
    if (!is_dir || r != VFS_ERR_NOT_EMPTY) return -1;
    for (;;) {
        static vfs_dirent_t e[64];
        uint32_t count = 0;
        int removed = 0;
        if (vfs_readdir(path, e, 64, &count) != VFS_OK) return -1;
        char names[64][VFS_NAME_MAX + 1];
        for (uint32_t i = 0; i < count; i++) memcpy(names[i], e[i].name, sizeof(names[i]));
        for (uint32_t i = 0; i < count; i++) {
            if (!strcmp(names[i], ".") || !strcmp(names[i], "..")) continue;
            char child[NXINSTALL_PATH_MAX];
            if (snprintf(child, sizeof(child), "%s/%s", path, names[i]) >= (int)sizeof(child)) return -1;
            if (cb_remove_tree(ctx, child) != 0) return -1;
            removed++;
        }
        if (!removed) break;
    }
    return vfs_unlink(path) == VFS_OK ? 0 : -1;
}
static int cb_flush(void *ctx, const char *path) {
    (void)ctx;
    vfs_file_t *f = vfs_open(path, VFS_O_RDONLY);
    if (!f) return -1;
    int r = vfs_sync_node(f->node);
    vfs_close(f);
    return r == VFS_OK ? 0 : -1;
}
static int cb_find(void *ctx, const char *dir, const char *prefix, uint32_t skip, char *name, uint32_t cap) {
    (void)ctx;
    static vfs_dirent_t e[256];
    uint32_t count = 0;
    if (vfs_readdir(dir, e, 256, &count) != VFS_OK) return -1;
    for (uint32_t i = 0; i < count; i++) {
        if (strncmp(e[i].name, prefix, strlen(prefix)) != 0 || strlen(e[i].name) >= cap) continue;
        if (skip) { skip--; continue; }
        strcpy(name, e[i].name);
        return 1;
    }
    return 0;
}
/*
 * The desktop appends each line to a file on the same volume. That file is
 * not flushed: with a reordering disk its own last lines, like any file
 * being written at a power cut, can be left pointing at free clusters (FAT
 * has no journal). That is not about installs, so the reordered cuts run
 * without the log file and the ordered ones with it.
 */
static int log_file;
static void cb_log(void *ctx, const char *line) {
    (void)ctx;
    if (!log_file) return;
    if (verbose) printf("  %s\n", line);
    (void)write_all("/Library/install.log", line, (uint32_t)strlen(line), VFS_O_APPEND);
}

static const nxinstall_fs_t FS = {
    NULL, cb_kind, cb_mkdir, cb_write, cb_read, cb_rename, cb_remove_tree, cb_flush, cb_find, cb_log
};

#endif /* POWERCUT_FS_H */
