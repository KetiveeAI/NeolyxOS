/*
 * nxfs - make, fill, read and check NXFS volumes on the build machine.
 *
 * Everything but "check" goes through the kernel's own driver and VFS
 * (kernel/src/fs/nxfs.c, vfs.c), linked in here: there is no second
 * formatter that could disagree with it. "check" is the opposite on purpose:
 * it reads the raw blocks itself, never mounts and never writes, so it does
 * not share the driver's mistakes and does not repair what it should report.
 *
 * Usage: nxfs [-v] [-o BYTES] [-s BYTES] COMMAND IMAGE ...   (see usage())
 *
 * IMAGE is a file with a volume at its start, or a GPT disk image with one
 * in a partition (found by its superblock). -o and -s give the place
 * instead; format needs them, or it takes the whole file.
 *
 * Exit status: 0 = done or clean, 1 = error or damage, 2 = bad usage,
 * 3 = check found lost space only (a power cut may leave that).
 *
 * Copyright (c) 2026 KetiveeAI
 */

#define _FILE_OFFSET_BITS 64
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "fs/nxfs.h"
#include "fs/vfs.h"

#define BS NXFS_BLOCK_SIZE
#define PATH_CAP VFS_PATH_MAX

static int verbose;

static void die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "nxfs: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    exit(1);
}

/* ============ Kernel services ============ */

void *kmalloc(size_t n) { return malloc(n); }
void *kzalloc(size_t n) { return calloc(1, n); }
void kfree(void *p) { free(p); }
void serial_puts(const char *s) { if (verbose) fputs(s, stderr); }
void serial_putc(char c) { if (verbose) fputc(c, stderr); }
int sip_check_path(const char *path, int operation) { (void)path; (void)operation; return 0; }

/* ============ The volume in the image ============ */

static struct { int fd; uint64_t offset, blocks; } vol;

static int v_read(void *d, uint64_t block, void *buf) {
    (void)d;
    if (block >= vol.blocks) return -1;
    return pread(vol.fd, buf, BS, (off_t)(vol.offset + block * BS)) == BS ? 0 : -1;
}
static int v_write(void *d, uint64_t block, const void *buf) {
    (void)d;
    if (block >= vol.blocks) return -1;
    return pwrite(vol.fd, buf, BS, (off_t)(vol.offset + block * BS)) == BS ? 0 : -1;
}
static uint64_t v_count(void *d) { (void)d; return vol.blocks; }
static uint32_t v_size(void *d) { (void)d; return BS; }
static int v_flush(void *d) { (void)d; return 0; }     /* the image is a build product */
static nxfs_block_ops_t v_ops = { v_read, v_write, v_count, v_size, v_flush };

static int magic_at(uint64_t offset) {
    uint32_t m = 0;
    return pread(vol.fd, &m, 4, (off_t)offset) == 4 && m == NXFS_MAGIC;
}

/* The NXFS partition of a GPT disk. The table is only a hint here: whether
 * the volume is good is for the driver or the checker to say. */
static int find_partition(uint64_t file_size) {
    uint8_t h[512], e[128];
    if (pread(vol.fd, h, 512, 512) != 512 || memcmp(h, "EFI PART", 8) != 0) return 0;
    uint64_t table;
    uint32_t count, size;
    memcpy(&table, h + 72, 8);
    memcpy(&count, h + 80, 4);
    memcpy(&size, h + 84, 4);
    if (size < 128 || size > 4096 || count > 1024 || table > file_size / 512) return 0;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t first, last;
        if (pread(vol.fd, e, 128, (off_t)(table * 512 + (uint64_t)i * size)) != 128) return 0;
        memcpy(&first, e + 32, 8);
        memcpy(&last, e + 40, 8);
        if (first == 0 || last < first || last >= file_size / 512 || !magic_at(first * 512)) continue;
        vol.offset = first * 512;
        vol.blocks = (last - first + 1) * 512 / BS;
        return 1;
    }
    return 0;
}

static void open_volume(const char *image, int writable, int formatting, uint64_t offset, uint64_t size) {
    struct stat st;
    vol.fd = open(image, writable ? O_RDWR : O_RDONLY);
    if (vol.fd < 0 || fstat(vol.fd, &st) != 0) die("cannot open %s: %s", image, strerror(errno));
    uint64_t file_size = (uint64_t)st.st_size;
    if (offset > file_size || size > file_size - offset) die("%s ends before the place given with -o and -s", image);
    vol.offset = offset;
    vol.blocks = (size ? size : file_size - offset) / BS;
    if (!formatting && offset == 0 && !magic_at(0)) find_partition(file_size);
    nxfs_set_block_ops(&v_ops);
}

static void mount_volume(void) {
    vfs_init();
    nxfs_init();
    if (vfs_mount("/", &vol, "nxfs", 0) != VFS_OK) die("not an NXFS volume this driver can use (-v says why)");
}

/* Everything went through the driver at once; this stores the free counts */
static int unmount_volume(void) {
    int rc = vfs_sync_all(NULL);
    vfs_unmount("/");
    if (rc != VFS_OK || fsync(vol.fd) != 0 || close(vol.fd) != 0) die("cannot write the image");
    return 0;
}

/* ============ Files ============ */

static const char *why(int rc) {
    switch (rc) {
        case VFS_ERR_NOT_FOUND: return "not found";
        case VFS_ERR_EXIST:     return "exists already";
        case VFS_ERR_NO_SPACE:  return "no space left";
        case VFS_ERR_NOT_EMPTY: return "folder is not empty";
        case VFS_ERR_NOT_DIR:   return "not a folder";
        case VFS_ERR_IS_DIR:    return "is a folder";
        case VFS_ERR_INVALID:   return "name not allowed";
        case VFS_ERR_IO:        return "read or write error, or a damaged volume";
        default:                return "failed";
    }
}

/* VFS_FILE, VFS_DIRECTORY, or -1 when there is nothing */
static int kind_of(const char *path) {
    vfs_node_t n;
    return vfs_stat(path, &n) == VFS_OK ? (int)n.type : -1;
}

static void join(char *out, const char *dir, const char *name) {
    int n = snprintf(out, PATH_CAP, "%s/%s", strcmp(dir, "/") == 0 ? "" : dir, name);
    if (n < 0 || n >= PATH_CAP) die("path too long: %s/%s", dir, name);
}

static void make_dir(const char *path) {
    int k = kind_of(path);
    if (k == VFS_DIRECTORY) return;
    int rc = k >= 0 ? VFS_ERR_NOT_DIR : vfs_create(path, VFS_DIRECTORY, 0755);
    if (rc != VFS_OK) die("cannot make the folder %s: %s", path, why(rc));
}

/* Host file (or "-" for stdin) to @path, which it replaces */
static void put_file(const char *from, const char *path) {
    static uint8_t buf[1 << 20];
    int fd = strcmp(from, "-") == 0 ? 0 : open(from, O_RDONLY);
    if (fd < 0) die("cannot read %s: %s", from, strerror(errno));
    int rc = VFS_OK;
    vfs_file_t *f = vfs_open_ex(path, VFS_O_WRONLY | VFS_O_CREATE | VFS_O_TRUNC, &rc);
    if (!f) die("cannot write %s: %s", path, why(rc));
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        for (ssize_t done = 0; done < n; ) {
            int64_t w = vfs_write(f, buf + done, (uint64_t)(n - done));
            if (w <= 0) die("cannot write %s: %s", path, w ? why((int)w) : "failed");
            done += w;
        }
    }
    if (n < 0) die("cannot read %s: %s", from, strerror(errno));
    vfs_close(f);
    if (fd) close(fd);
}

static void get_file(const char *path, const char *to) {
    static uint8_t buf[1 << 20];
    int rc = VFS_OK;
    if (kind_of(path) == VFS_DIRECTORY) die("%s: is a folder", path);
    vfs_file_t *f = vfs_open_ex(path, VFS_O_RDONLY, &rc);
    if (!f) die("%s: %s", path, why(rc));
    int fd = strcmp(to, "-") == 0 ? 1 : open(to, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) die("cannot write %s: %s", to, strerror(errno));
    int64_t n;
    while ((n = vfs_read(f, buf, sizeof(buf))) > 0) {
        for (int64_t done = 0; done < n; ) {
            ssize_t w = write(fd, buf + done, (size_t)(n - done));
            if (w <= 0) die("cannot write %s: %s", to, strerror(errno));
            done += w;
        }
    }
    if (n < 0) die("%s: %s", path, why((int)n));
    vfs_close(f);
    if (fd != 1 && close(fd) != 0) die("cannot write %s: %s", to, strerror(errno));
}

static int by_name(const struct dirent **a, const struct dirent **b) { return strcmp((*a)->d_name, (*b)->d_name); }

/* The contents of host folder @from into folder @path, in the order of names
 * so that the same input gives the same image */
static void put_tree(const char *from, const char *path) {
    struct dirent **e;
    int n = scandir(from, &e, NULL, by_name);
    if (n < 0) die("cannot read %s: %s", from, strerror(errno));
    make_dir(path);
    /* The volume ignores letter case: the second file would replace the first */
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < i; j++) {
            if (strcasecmp(e[i]->d_name, e[j]->d_name) == 0) die("%s: %s and %s differ in letter case only", from, e[j]->d_name, e[i]->d_name);
        }
    }
    for (int i = 0; i < n; i++) {
        const char *name = e[i]->d_name;
        if (strcmp(name, ".") != 0 && strcmp(name, "..") != 0) {
            char src[8192], dst[PATH_CAP];
            struct stat st;
            if (snprintf(src, sizeof(src), "%s/%s", from, name) >= (int)sizeof(src)) die("path too long: %s", from);
            join(dst, path, name);
            if (stat(src, &st) != 0) die("cannot read %s: %s", src, strerror(errno));
            if (S_ISDIR(st.st_mode)) put_tree(src, dst);
            else if (S_ISREG(st.st_mode)) put_file(src, dst);
            else die("%s is neither a file nor a folder", src);
        }
        free(e[i]);
    }
    free(e);
}

/* All entries of a folder. The VFS gives a folder from its start each time,
 * so ask again with more room until some of it stays empty. */
static vfs_dirent_t *read_dir(const char *path, uint32_t *count) {
    for (uint32_t cap = 256; ; cap *= 4) {
        vfs_dirent_t *e = calloc(cap, sizeof(*e));
        if (!e) die("out of memory");
        int rc = vfs_readdir(path, e, cap, count);
        if (rc != VFS_OK) die("%s: %s", path, why(rc));
        if (*count < cap) return e;
        free(e);
    }
}

static int is_dot(const char *n) { return strcmp(n, ".") == 0 || strcmp(n, "..") == 0; }

static void list(const char *path, int deep) {
    int k = kind_of(path);
    if (k < 0) die("%s: not found", path);
    if (k != VFS_DIRECTORY) { printf("%s\n", path); return; }
    uint32_t n;
    vfs_dirent_t *e = read_dir(path, &n);
    for (uint32_t i = 0; i < n; i++) {
        if (is_dot(e[i].name)) continue;
        char child[PATH_CAP];
        join(child, path, e[i].name);
        if (e[i].type == VFS_DIRECTORY) printf("%12s %s/\n", "-", child);
        else printf("%12llu %s\n", (unsigned long long)e[i].size, child);
        if (deep && e[i].type == VFS_DIRECTORY) list(child, 1);
    }
    free(e);
}

static void get_tree(const char *path, const char *to) {
    if (mkdir(to, 0755) != 0 && errno != EEXIST) die("cannot make %s: %s", to, strerror(errno));
    uint32_t n;
    vfs_dirent_t *e = read_dir(path, &n);
    for (uint32_t i = 0; i < n; i++) {
        /* A name from a damaged volume must not lead out of @to */
        if (is_dot(e[i].name) || strchr(e[i].name, '/')) continue;
        char child[PATH_CAP], out[8192];
        join(child, path, e[i].name);
        if (snprintf(out, sizeof(out), "%s/%s", to, e[i].name) >= (int)sizeof(out)) die("path too long: %s", to);
        if (e[i].type == VFS_DIRECTORY) get_tree(child, out);
        else get_file(child, out);
    }
    free(e);
}

static void remove_path(const char *path, int deep) {
    if (deep && kind_of(path) == VFS_DIRECTORY) {
        uint32_t n;
        vfs_dirent_t *e = read_dir(path, &n);
        for (uint32_t i = 0; i < n; i++) {
            char child[PATH_CAP];
            if (is_dot(e[i].name)) continue;
            join(child, path, e[i].name);
            remove_path(child, 1);
        }
        free(e);
    }
    int rc = vfs_unlink(path);
    if (rc != VFS_OK) die("cannot delete %s: %s", path, why(rc));
}

/* ============ Check ============ */

static nxfs_superblock_t *sb;
static uint8_t *block_map, *inode_map, *meta;   /* bitmaps and inode table as on the disk */
static uint32_t *owner;                         /* inode that has the block; 1 for metadata */
static uint32_t *named_in;                      /* folder with a name of the inode; 0 = none yet */
static uint64_t data_start, problems, lost_blocks, lost_inodes, files, folders;

static void problem(const char *fmt, ...) {
    if (++problems > 40) return;
    va_list ap;
    va_start(ap, fmt);
    printf("DAMAGE: ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

static int bit(const uint8_t *map, uint64_t n) { return map[n / 8] >> (n % 8) & 1; }

static uint32_t crc(const void *data, size_t n) {   /* as the disk format defines it */
    const uint8_t *p = data;
    uint32_t c = 0;
    while (n--) {
        c ^= *p++;
        for (int i = 0; i < 8; i++) c = c & 1 ? c >> 1 ^ 0xEDB88320u : c >> 1;
    }
    return ~c;
}

static const nxfs_inode_t *inode_at(uint64_t n) {
    uint64_t per = BS / sizeof(nxfs_inode_t);
    return (const nxfs_inode_t *)(meta + (sb->inode_table_block + n / per) * BS) + n % per;
}

static void claim(uint64_t block, uint64_t n, const char *path) {
    if (block < data_start || block >= sb->total_blocks) {
        problem("%s: uses block %llu, outside the data area", path, (unsigned long long)block);
    } else if (owner[block]) {
        problem("%s: block %llu is used twice (also by inode %u)", path, (unsigned long long)block, owner[block]);
    } else {
        owner[block] = (uint32_t)n;
        if (!bit(block_map, block)) problem("%s: block %llu is marked as free", path, (unsigned long long)block);
    }
}

typedef struct { uint64_t start, count, logical; } piece_t;
typedef struct { piece_t *p; uint32_t n, cap; } pieces_t;

static void add_piece(pieces_t *l, uint64_t start, uint64_t count, uint64_t logical, uint64_t n, const char *path) {
    if (start >= sb->total_blocks || count > sb->total_blocks - start) {
        problem("%s: a piece of it is outside the volume", path);
        return;
    }
    for (uint64_t i = 0; i < count; i++) claim(start + i, n, path);
    if (l->n == l->cap && !(l->p = realloc(l->p, (l->cap = l->cap * 2 + 16) * sizeof(piece_t)))) die("out of memory");
    l->p[l->n++] = (piece_t){ start, count, logical };
}

static int by_logical(const void *a, const void *b) {
    uint64_t x = ((const piece_t *)a)->logical, y = ((const piece_t *)b)->logical;
    return x < y ? -1 : x > y;
}

/* The pieces of inode @n, by their place in the file */
static pieces_t pieces_of(uint64_t n, const char *path) {
    const nxfs_inode_t *in = inode_at(n);
    pieces_t l = { 0 };
    for (int i = 0; i < 12 && in->extents[i].block_count; i++) {
        add_piece(&l, in->extents[i].start_block, in->extents[i].block_count, in->extents[i].logical_start, n, path);
    }
#ifdef NXFS_CHAIN_MAGIC
    static nxfs_chain_block_t c;
    uint64_t at = sb->version >= 2 ? in->extent_tree : 0;
    for (int len = 0; at; at = c.next) {
        if (++len > 1000) { problem("%s: its list of pieces does not end", path); break; }
        claim(at, n, path);
        if (at >= sb->total_blocks || v_read(NULL, at, &c) != 0 || c.magic != NXFS_CHAIN_MAGIC || c.count == 0 ||
            c.count > NXFS_CHAIN_EXTENTS || c.checksum != crc((uint8_t *)&c + 4, BS - 4)) {
            problem("%s: a list of pieces (block %llu) is damaged", path, (unsigned long long)at);
            break;
        }
        for (int i = 0; i < c.count; i++) {
            add_piece(&l, c.extents[i].start_block, c.extents[i].block_count, c.extents[i].logical_start, n, path);
        }
    }
#endif
    qsort(l.p, l.n, sizeof(piece_t), by_logical);
    uint64_t total = 0;
    for (uint32_t i = 0; i < l.n; i++) {
        total += l.p[i].count;
        if (i && l.p[i - 1].logical + l.p[i - 1].count > l.p[i].logical) problem("%s: two pieces are for the same place in the file", path);
    }
    if (total != in->blocks) {
        problem("%s: has %llu blocks and says %llu", path, (unsigned long long)total, (unsigned long long)in->blocks);
    }
    return l;
}

/* A move that a power cut stopped is noted in the superblock (format 2) and
 * ended by the next mount: until then what moves may have a name in the old
 * folder and one in the new, and a folder that moves may lead back to either */
static int moving(uint64_t n, uint64_t a, uint64_t b) {
#ifdef NXFS_CHAIN_MAGIC
    const nxfs_move_t *m = &sb->move;
    return sb->version >= 2 && m->inode == n && (a == m->from || a == m->to) && (b == m->from || b == m->to);
#else
    (void)n; (void)a; (void)b;
    return 0;
#endif
}

static void check_inode(uint64_t n, uint64_t parent, int is_dir, const char *path, int depth);

static void check_dir(uint64_t n, uint64_t parent, const pieces_t *l, const char *path, int depth) {
    uint8_t *b = malloc(BS);
    if (!b) die("out of memory");
    int dots = 0;
    char (*names)[NXFS_NAME_MAX + 1] = NULL;
    size_t names_n = 0, names_cap = 0;
    for (uint32_t i = 0; i < l->n; i++) {
        for (uint64_t k = 0; k < l->p[i].count; k++) {
            uint64_t block = l->p[i].start + k;
            if (v_read(NULL, block, b) != 0) { problem("%s: cannot read block %llu", path, (unsigned long long)block); continue; }
            for (uint32_t pos = 0; pos < BS; ) {
                const nxfs_dirent_t *de = (const nxfs_dirent_t *)(b + pos);
                if (BS - pos < 12 || de->record_len < 12 || de->record_len > BS - pos || de->record_len < 12u + (de->inode ? de->name_len : 0)) {
                    problem("%s: the list of names in block %llu is damaged", path, (unsigned long long)block);
                    break;
                }
                pos += de->record_len;
                if (de->inode == 0) continue;
                char name[NXFS_NAME_MAX + 1], child[8192];
                memcpy(name, (const uint8_t *)de + 12, de->name_len);
                name[de->name_len] = '\0';
                if (is_dot(name)) {
                    dots++;
                    uint64_t want = name[1] ? parent : n;
                    if (de->inode != want && !(name[1] && moving(n, de->inode, parent))) problem("%s: its %s entry leads to inode %llu, not %llu", path, name,
                                                   (unsigned long long)de->inode, (unsigned long long)want);
                    continue;
                }
                if (de->name_len == 0 || strlen(name) != de->name_len || strchr(name, '/')) problem("%s: has a name that no path can reach", path);
                for (size_t j = 0; j < names_n; j++) {
                    if (strcmp(names[j], name) == 0) problem("%s: has the name %s twice", path, name);
                    /* Possible until 2026-12-25; each is still found as it is spelled */
                    else if (strcasecmp(names[j], name) == 0) printf("NOTE: %s: %s and %s differ in letter case only\n", path, names[j], name);
                }
                if (names_n == names_cap && !(names = realloc(names, (names_cap = names_cap * 2 + 64) * sizeof(*names)))) die("out of memory");
                strcpy(names[names_n++], name);
                snprintf(child, sizeof(child), "%s/%s", n == sb->root_inode ? "" : path, name);
                check_inode(de->inode, n, de->file_type == 2, child, depth + 1);
            }
        }
    }
    if (dots != 2) problem("%s: has %d of the two entries . and ..", path, dots);
    free(names);
    free(b);
}

static void check_inode(uint64_t n, uint64_t parent, int is_dir, const char *path, int depth) {
    if (n == 0 || n >= sb->total_inodes) { problem("%s: leads to inode %llu, which does not exist", path, (unsigned long long)n); return; }
    if (named_in[n] && named_in[n] != parent && moving(n, named_in[n], parent)) return;
    if (named_in[n]) { problem("%s: inode %llu has two names", path, (unsigned long long)n); return; }
    named_in[n] = (uint32_t)parent;
    if (!bit(inode_map, n)) problem("%s: its inode %llu is marked as free", path, (unsigned long long)n);
    const nxfs_inode_t *in = inode_at(n);
    int dir = (in->flags & NXFS_INODE_DIR) != 0, file = (in->flags & NXFS_INODE_FILE) != 0;
    if (dir == file) { problem("%s: inode %llu is neither a file nor a folder", path, (unsigned long long)n); return; }
    if (dir != is_dir) problem("%s: the name and the inode disagree on what it is", path);
    pieces_t l = pieces_of(n, path);
    /* Blocks behind the end of a file are space nobody gets back */
    if (l.n && file && (l.p[l.n - 1].logical + l.p[l.n - 1].count - 1) * BS >= in->size) problem("%s: has blocks behind its end", path);
    if (dir) {
        folders++;
        if (depth > 200) problem("%s: too deep", path);
        else check_dir(n, parent, &l, path, depth);
    } else {
        files++;
    }
    free(l.p);
}

static int check(void) {
    sb = malloc(BS);
    if (!sb || v_read(NULL, 0, sb) != 0) die("cannot read the superblock");
    uint64_t t = sb->total_blocks, inodes = sb->total_inodes, per = BS / sizeof(nxfs_inode_t);
    if (sb->magic != NXFS_MAGIC) { printf("DAMAGE: not an NXFS volume\n"); return 1; }
    if (sb->version == 0 || sb->version > NXFS_VERSION) die("disk format %u is not known to this tool", sb->version);
    if (sb->checksum != crc(sb, NXFS_SUPERBLOCK_SUMMED)) { printf("DAMAGE: superblock checksum\n"); return 1; }
    data_start = sb->inode_table_block + (inodes + per - 1) / per;
    if (sb->block_size != BS || t > vol.blocks || t >> 32 || inodes < 2 || inodes > t || sb->block_bitmap_block < 1 ||
        sb->block_bitmap_block + (t + BS * 8 - 1) / (BS * 8) > sb->inode_bitmap_block ||
        sb->inode_bitmap_block + (inodes + BS * 8 - 1) / (BS * 8) > sb->inode_table_block || sb->inode_table_block >= t ||
        data_start >= t || sb->root_inode == 0 || sb->root_inode >= inodes) {
        printf("DAMAGE: superblock layout\n");
        return 1;
    }
    meta = malloc(data_start * BS);
    owner = calloc(t, sizeof(*owner));
    named_in = calloc(inodes, sizeof(*named_in));
    if (!meta || !owner || !named_in) die("out of memory");
    for (uint64_t b = 0; b < data_start; b++) {
        if (v_read(NULL, b, meta + b * BS) != 0) die("cannot read block %llu", (unsigned long long)b);
        owner[b] = 1;
    }
    block_map = meta + sb->block_bitmap_block * BS;
    inode_map = meta + sb->inode_bitmap_block * BS;

#ifdef NXFS_CHAIN_MAGIC
    const nxfs_move_t *m = &sb->move;
    if (sb->version >= 2 && (m->inode | m->from | m->to | m->checksum) != 0 &&
        (m->checksum != crc(m, offsetof(nxfs_move_t, checksum)) || !m->inode || !m->from || !m->to)) {
        problem("the note of an unfinished move is damaged, and the volume cannot be mounted");
    } else if (sb->version >= 2 && m->inode) {
        printf("NOTE: a move was cut off; the next start finishes it (inode %llu). Until then it may have two names.\n",
               (unsigned long long)sb->move.inode);
    }
#endif
    check_inode(sb->root_inode, sb->root_inode, 1, "/", 0);

    uint64_t free_blocks = 0;
    for (uint64_t b = 0; b < t; b++) {
        if (!bit(block_map, b)) {
            free_blocks++;
            if (b < data_start) problem("block %llu of the volume's own tables is marked as free", (unsigned long long)b);
        } else if (!owner[b]) {
            lost_blocks++;
        }
    }
    for (uint64_t n = 1; n < inodes; n++) if (bit(inode_map, n) && !named_in[n]) lost_inodes++;

    printf("%llu files, %llu folders, format %u, %llu of %llu blocks free\n", (unsigned long long)files,
           (unsigned long long)folders, sb->version, (unsigned long long)free_blocks, (unsigned long long)t);
    if (sb->free_blocks != free_blocks) {
        printf("NOTE: the stored free count is %llu (normal without a clean shutdown; the driver counts at mount)\n",
               (unsigned long long)sb->free_blocks);
    }
    if (lost_blocks || lost_inodes) {
        printf("LOST: %llu blocks (%llu KB) and %llu inodes are marked as used, but no file has them\n",
               (unsigned long long)lost_blocks, (unsigned long long)lost_blocks * BS / 1024, (unsigned long long)lost_inodes);
    }
    if (problems > 40) printf("... and %llu more\n", (unsigned long long)(problems - 40));
    printf(problems ? "RESULT: DAMAGED (%llu)\n" : lost_blocks || lost_inodes ? "RESULT: LOST SPACE\n" : "RESULT: CLEAN\n",
           (unsigned long long)problems);
    return problems ? 1 : lost_blocks || lost_inodes ? 3 : 0;
}

/* ============ Commands ============ */

static int usage(void) {
    fprintf(stderr,
        "usage: nxfs [-v] [-o BYTES] [-s BYTES] COMMAND IMAGE ...\n"
        "  format IMAGE [LABEL]         make an empty volume\n"
        "  fill   IMAGE FOLDER [PATH]   copy what is in FOLDER to PATH (/)\n"
        "  put    IMAGE FILE PATH       copy a file (- = standard input), replacing it\n"
        "  get    IMAGE PATH FILE       copy a file (- = standard output) or folder out\n"
        "  mkdir  IMAGE PATH...         make folders\n"
        "  rm     IMAGE PATH...         delete files and folders with all in them\n"
        "  mv     IMAGE OLD NEW         rename or move\n"
        "  ls     IMAGE [PATH]          list a folder\n"
        "  tree   IMAGE [PATH]          list it with everything below\n"
        "  check  IMAGE                 look for damage and lost space; writes nothing\n"
        "  where  IMAGE                 print the volume's offset and size in bytes\n");
    return 2;
}

static uint64_t number(const char *s) {
    char *end;
    errno = 0;
    unsigned long long n = strtoull(s, &end, 0);
    if (errno || end == s || *end || *s == '-') die("not a number: %s", s);
    return n;
}

int main(int argc, char **argv) {
    uint64_t offset = 0, size = 0;
    int c;
    while ((c = getopt(argc, argv, "+vo:s:")) != -1) {
        if (c == 'v') verbose = 1;
        else if (c == 'o') offset = number(optarg);
        else if (c == 's') size = number(optarg);
        else return usage();
    }
    argc -= optind;
    argv += optind;
    if (argc < 2) return usage();
    const char *cmd = argv[0], *image = argv[1];
    char **a = argv + 2;
    int n = argc - 2;
#define IS(name, least, most) (strcmp(cmd, name) == 0 && n >= (least) && n <= (most))

    if (IS("format", 0, 1)) {
        open_volume(image, 1, 1, offset, size);
        if (nxfs_format(&vol, vol.blocks, n ? a[0] : NULL, 0, NULL) != 0) die("cannot format %s", image);
        return 0;
    }
    if (IS("check", 0, 0)) {
        open_volume(image, 0, 0, offset, size);
        return check();
    }
    if (IS("where", 0, 0)) {
        open_volume(image, 0, 0, offset, size);
        if (!magic_at(vol.offset)) die("no NXFS volume in %s", image);
        printf("%llu %llu\n", (unsigned long long)vol.offset, (unsigned long long)vol.blocks * BS);
        return 0;
    }
    int reads = IS("get", 2, 2) || IS("ls", 0, 1) || IS("tree", 0, 1);
    if (!reads && !IS("fill", 1, 2) && !IS("put", 2, 2) && !IS("mkdir", 1, 999) && !IS("rm", 1, 999) && !IS("mv", 2, 2)) return usage();
    open_volume(image, 1, 0, offset, size);
    mount_volume();
    if (IS("fill", 1, 2)) put_tree(a[0], n == 2 ? a[1] : "/");
    else if (IS("put", 2, 2)) put_file(a[0], a[1]);
    else if (IS("mv", 2, 2)) { int rc = vfs_rename(a[0], a[1]); if (rc != VFS_OK) die("cannot move %s: %s", a[0], why(rc)); }
    else if (IS("mkdir", 1, 999)) for (int i = 0; i < n; i++) make_dir(a[i]);
    else if (IS("rm", 1, 999)) for (int i = 0; i < n; i++) remove_path(a[i], 1);
    else if (IS("get", 2, 2)) { if (kind_of(a[0]) == VFS_DIRECTORY) get_tree(a[0], a[1]); else get_file(a[0], a[1]); }
    else list(n ? a[0] : "/", IS("tree", 0, 1));
    return unmount_volume();
}
