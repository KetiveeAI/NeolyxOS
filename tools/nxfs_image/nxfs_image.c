/*
 * nxfs_image - format a range of a disk image as NXFS and copy a folder to it
 *
 * Runs the kernel's own driver (kernel/src/fs/nxfs.c) on the host, so an image
 * made here holds exactly what the kernel would have written. Only for test
 * images; the installer does this on a real machine. Used by
 * scripts/make_gpt_image.sh.
 *
 *   gcc -std=gnu11 -O2 -idirafter kernel/include tools/nxfs_image/nxfs_image.c \
 *       kernel/src/fs/nxfs.c kernel/src/fs/vfs.c -o nxfs_image
 *   nxfs_image make IMAGE FIRST_SECTOR SECTORS FOLDER   format, then copy FOLDER's contents
 *   nxfs_image cat  IMAGE FIRST_SECTOR SECTORS /PATH    write one file to standard output
 *   nxfs_image ls   IMAGE FIRST_SECTOR SECTORS /PATH    list one folder
 *
 * Copyright (c) 2026 KetiveeAI
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "fs/nxfs.h"
#include "fs/vfs.h"

/* ============ Kernel services ============ */

static int quiet = 1;
void *kmalloc(size_t n) { return malloc(n); }
void *kzalloc(size_t n) { return calloc(1, n); }
void kfree(void *p) { free(p); }
void serial_puts(const char *s) { if (!quiet || strstr(s, "ERROR")) fputs(s, stderr); }
void serial_putc(char c) { if (!quiet) fputc(c, stderr); }
int sip_check_path(const char *path, int operation) { (void)path; (void)operation; return 0; }

static void die(const char *what, const char *name) {
    fprintf(stderr, "nxfs_image: %s: %s\n", what, name);
    exit(1);
}

/* ============ The partition ============ */

typedef struct { FILE *f; uint64_t first, blocks; } part_t;

static int seek_block(part_t *p, uint64_t block) {
    if (block >= p->blocks) return -1;
    return fseeko(p->f, (off_t)(p->first * 512 + block * NXFS_BLOCK_SIZE), SEEK_SET);
}
static int p_read(void *d, uint64_t block, void *buffer) {
    part_t *p = d;
    return seek_block(p, block) == 0 && fread(buffer, NXFS_BLOCK_SIZE, 1, p->f) == 1 ? 0 : -1;
}
static int p_write(void *d, uint64_t block, const void *buffer) {
    part_t *p = d;
    return seek_block(p, block) == 0 && fwrite(buffer, NXFS_BLOCK_SIZE, 1, p->f) == 1 ? 0 : -1;
}
static uint64_t p_count(void *d) { return ((part_t *)d)->blocks; }
static uint32_t p_size(void *d) { (void)d; return NXFS_BLOCK_SIZE; }
static int p_flush(void *d) { return fflush(((part_t *)d)->f) == 0 ? 0 : -1; }
static nxfs_block_ops_t ops = { p_read, p_write, p_count, p_size, p_flush };

/* ============ Copying ============ */

static uint64_t files, folders;

static void copy_file(const char *from, const char *to) {
    static char buffer[65536];
    FILE *in = fopen(from, "rb");
    if (!in) die("cannot read", from);
    int err = 0;
    vfs_file_t *out = vfs_open_ex(to, VFS_O_WRONLY | VFS_O_CREATE, &err);
    if (!out) die("cannot create in the image", to);
    size_t n;
    while ((n = fread(buffer, 1, sizeof(buffer), in)) > 0) {
        if (vfs_write(out, buffer, n) != (int64_t)n) die("cannot write in the image", to);
    }
    if (ferror(in)) die("cannot read", from);
    fclose(in);
    if (vfs_close(out) != VFS_OK) die("cannot close in the image", to);
    files++;
}

static void copy_folder(const char *from, const char *to) {
    struct dirent **list;
    int count = scandir(from, &list, NULL, alphasort);      /* sorted: same input, same image */
    if (count < 0) die("cannot list", from);
    for (int i = 0; i < count; i++) {
        const char *name = list[i]->d_name;
        if (strcmp(name, ".") != 0 && strcmp(name, "..") != 0) {
            char *a, *b;
            struct stat st;
            if (asprintf(&a, "%s/%s", from, name) < 0 || asprintf(&b, "%s/%s", to, name) < 0) die("out of memory", name);
            if (lstat(a, &st) != 0) die("cannot read", a);
            if (S_ISDIR(st.st_mode)) {
                if (vfs_create(b, VFS_DIRECTORY, 0755) != VFS_OK) die("cannot create in the image", b);
                folders++;
                copy_folder(a, b);
            } else if (S_ISREG(st.st_mode)) {
                copy_file(a, b);
            } else {
                die("neither a file nor a folder", a);
            }
            free(a);
            free(b);
        }
        free(list[i]);
    }
    free(list);
}

static void show_file(const char *path) {
    char buffer[65536];
    int64_t n;
    vfs_file_t *f = vfs_open(path, VFS_O_RDONLY);
    if (!f) die("not in the image", path);
    while ((n = vfs_read(f, buffer, sizeof(buffer))) > 0) fwrite(buffer, 1, (size_t)n, stdout);
    if (n < 0) die("cannot read in the image", path);
    vfs_close(f);
}

static void show_folder(const char *path) {
    static vfs_dirent_t entries[4096];
    uint32_t count = 0;
    if (vfs_readdir(path, entries, 4096, &count) != VFS_OK) die("cannot list in the image", path);
    for (uint32_t i = 0; i < count; i++) {
        printf("%c %10llu %s\n", entries[i].type == VFS_DIRECTORY ? 'd' : '-',
               (unsigned long long)entries[i].size, entries[i].name);
    }
}

static uint64_t number(const char *s) {
    char *end;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno || end == s || *end || *s == '-') die("not a number", s);
    return v;
}

int main(int argc, char **argv) {
    if (argc != 6 || (strcmp(argv[1], "make") && strcmp(argv[1], "cat") && strcmp(argv[1], "ls"))) {
        fprintf(stderr, "usage: nxfs_image make|cat|ls IMAGE FIRST_SECTOR SECTORS FOLDER|/PATH\n");
        return 2;
    }
    int make = strcmp(argv[1], "make") == 0;
    part_t part = { fopen(argv[2], make ? "r+b" : "rb"), number(argv[3]), number(argv[4]) / 8 };
    struct stat st;
    if (!part.f || fstat(fileno(part.f), &st) != 0) die("cannot open", argv[2]);
    uint64_t sectors = (uint64_t)st.st_size / 512;
    if (part.first >= sectors || part.blocks > (sectors - part.first) / 8) die("the range is outside the image", argv[2]);

    vfs_init();
    nxfs_init();
    nxfs_set_block_ops(&ops);
    if (make && nxfs_format(&part, part.blocks, "NeolyxOS", 0, NULL) != 0) die("cannot format", argv[2]);
    if (vfs_mount("/", &part, "nxfs", make ? 0 : NXFS_MOUNT_RDONLY) != VFS_OK) die("cannot mount", argv[2]);
    if (make) {
        copy_folder(argv[5], "");
        if (vfs_unmount("/") != VFS_OK || fclose(part.f) != 0) die("cannot finish", argv[2]);
        printf("nxfs_image: %llu files, %llu folders\n", (unsigned long long)files, (unsigned long long)folders);
    } else if (strcmp(argv[1], "cat") == 0) {
        show_file(argv[5]);
    } else {
        show_folder(argv[5]);
    }
    return 0;
}
