/*
 * Host test for NXFS: the real driver and VFS (kernel/src/fs/nxfs.c, vfs.c)
 * on a disk in memory.
 *
 * Every case runs in a process of its own with a CPU time limit, so a crash,
 * a memory error (AddressSanitizer) or an endless loop fails that case alone.
 *
 * Except in the format cases the volume is laid out here, from the structures
 * in fs/nxfs.h, so that a bug in nxfs_format() does not hide the others.
 *
 * KNOWN BUGS: a case whose third field is text is known to fail; the text
 * says why. It does not fail the run, but it does fail the run once it
 * passes: whoever fixes the bug removes the text, and from then on the case
 * guards the fix. A case without text must pass.
 *
 * Build and run from the repository root:
 *   gcc -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined \
 *       -idirafter kernel/include -o /tmp/nxfs_test tests/host/nxfs_test.c \
 *       kernel/src/fs/nxfs.c kernel/src/fs/vfs.c
 *   /tmp/nxfs_test [-v] [case]      -v also shows the driver's log
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include "fs/nxfs.h"
#include "fs/vfs.h"

#define BS NXFS_BLOCK_SIZE
#define CPU_SECONDS 20

const char *__asan_default_options(void);
const char *__asan_default_options(void) { return "detect_leaks=0:detect_stack_use_after_return=0"; }

/* ============ Results ============ */

static int out_fd = -1;                 /* a case writes its first failure here */

static void fail(int line, const char *fmt, ...) {
    char b[400];
    int n = snprintf(b, sizeof(b), "line %d: ", line);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b + n, sizeof(b) - (size_t)n, fmt, ap);
    va_end(ap);
    if (write(out_fd, b, strlen(b)) < 0) _exit(3);
    _exit(1);
}

#define CHECK(cond, ...) do { if (!(cond)) fail(__LINE__, __VA_ARGS__); } while (0)

/* Does @path exist? Gives the lookup's node back (vfs_resolve's contract). */
static int path_exists(const char *path);

/* ============ Kernel services ============ */

static int verbose;
static int64_t live, allocs, fail_alloc_at;     /* blocks not freed; calls; the call that fails */
static int refuse(void) { return ++allocs == fail_alloc_at; }
void *kmalloc(size_t n) { if (refuse()) return NULL; live++; return malloc(n); }
void *kzalloc(size_t n) { if (refuse()) return NULL; live++; return calloc(1, n); }
void kfree(void *p) { live -= p != NULL; free(p); }
void serial_puts(const char *s) { if (verbose) fputs(s, stderr); }
void serial_putc(char c) { if (verbose) fputc(c, stderr); }
int sip_check_path(const char *path, int operation) { (void)path; (void)operation; return 0; }

/* ============ The disk ============ */

static uint8_t *disk;
static uint64_t disk_blocks;
static int dev;                         /* its address is the device */
static uint64_t out_of_range;           /* accesses past the end of the disk */
static uint32_t writes_done;
static uint32_t fail_write_at;          /* this write fails; 0 = none */
static enum { AND_ALL_LATER, ONLY_THIS, ONLY_THIS_BUT_IT_LANDS } fail_how;
static int fail_reads;
static int unplugged;                   /* writes go nowhere */

typedef struct { uint64_t block; uint8_t data[BS]; } wr_t;
#define FLUSH_MARK UINT64_MAX
#define LOG_MAX 400
static wr_t *wlog;
static uint32_t wlog_n;
static int recording;

static char *stack_low;                 /* deepest the stack was at a disk access */
static void note_stack(void) {
    char *here = __builtin_frame_address(0);
    if (!stack_low || here < stack_low) stack_low = here;
}

static int d_read(void *device, uint64_t block, void *buffer) {
    note_stack();
    if (device != &dev || fail_reads) return -1;
    if (block >= disk_blocks) { out_of_range++; return -1; }
    memcpy(buffer, disk + block * BS, BS);
    return 0;
}

static int d_write(void *device, uint64_t block, const void *buffer) {
    note_stack();
    if (device != &dev) return -1;
    if (unplugged) return 0;
    if (block >= disk_blocks) { out_of_range++; return -1; }
    writes_done++;
    if (fail_write_at && (fail_how == AND_ALL_LATER ? writes_done >= fail_write_at : writes_done == fail_write_at)) {
        if (fail_how == ONLY_THIS_BUT_IT_LANDS) memcpy(disk + block * BS, buffer, BS);
        return -1;
    }
    if (recording) {
        CHECK(wlog_n < LOG_MAX, "test: write log full");
        wlog[wlog_n].block = block;
        memcpy(wlog[wlog_n++].data, buffer, BS);
    }
    memcpy(disk + block * BS, buffer, BS);
    return 0;
}

static int d_flush(void *device) {
    (void)device;
    if (recording) {
        CHECK(wlog_n < LOG_MAX, "test: write log full");
        wlog[wlog_n++].block = FLUSH_MARK;
    }
    return 0;
}

static uint64_t d_count(void *device) { (void)device; return disk_blocks; }
static uint32_t d_size(void *device) { (void)device; return BS; }
static nxfs_block_ops_t ops = { d_read, d_write, d_count, d_size, d_flush };

static void new_disk(uint64_t blocks) {
    disk = calloc(blocks, BS);
    CHECK(disk != NULL, "test: no memory");
    disk_blocks = blocks;
    nxfs_set_block_ops(&ops);
}

/* ============ Volumes ============ */

#define IPB (BS / sizeof(nxfs_inode_t))
static nxfs_superblock_t *sb(void) { return (nxfs_superblock_t *)disk; }
static nxfs_inode_t *ino(uint64_t n) {
    return (nxfs_inode_t *)(disk + (sb()->inode_table_block + n / IPB) * BS) + n % IPB;
}
static int bit(uint64_t bitmap, uint64_t n) { return disk[bitmap * BS + n / 8] >> (n % 8) & 1; }
static void set_bit(uint64_t bitmap, uint64_t n) { disk[bitmap * BS + n / 8] |= (uint8_t)(1 << (n % 8)); }

static uint32_t crc(const uint8_t *p, size_t n) {   /* as the driver computes it */
    uint32_t c = 0;
    while (n--) {
        c ^= *p++;
        for (int j = 0; j < 8; j++) c = c & 1 ? c >> 1 ^ 0xEDB88320u : c >> 1;
    }
    return ~c;
}
#define SB_SUMMED offsetof(nxfs_superblock_t, checksum)

static void entry(uint8_t *at, uint64_t inode, uint32_t len, const char *name, int dir) {
    nxfs_dirent_t *d = (nxfs_dirent_t *)at;
    d->inode = inode;
    d->record_len = (uint16_t)len;
    d->name_len = (uint8_t)strlen(name);
    d->file_type = dir ? 2 : 1;
    memcpy(d->name, name, strlen(name));
}

static void make_dir(uint64_t n, uint64_t parent, uint64_t block) {
    nxfs_inode_t *i = ino(n);
    i->flags = NXFS_INODE_DIR;
    i->permissions = 0755;
    i->size = BS;
    i->blocks = 1;
    i->link_count = 2;
    i->extents[0].start_block = block;
    i->extents[0].block_count = 1;
    entry(disk + block * BS, n, 32, ".", 1);
    entry(disk + block * BS + 32, parent, BS - 32, "..", 1);
    set_bit(sb()->inode_bitmap_block, n);
    set_bit(sb()->block_bitmap_block, block);
}

/* An empty volume whose root holds the empty directories a and b. Working in
 * them keeps a case about files independent of how names are added to root. */
static void make_volume(uint64_t blocks, uint64_t inodes) {
    new_disk(blocks);
    uint64_t table = (inodes + IPB - 1) / IPB;
    nxfs_superblock_t *s = sb();
    s->magic = NXFS_MAGIC;
    s->version = NXFS_VERSION;
    s->block_size = BS;
    s->total_blocks = blocks;
    s->total_inodes = inodes;
    s->block_bitmap_block = 1;
    s->inode_bitmap_block = 1 + (blocks + BS * 8 - 1) / (BS * 8);
    s->inode_table_block = s->inode_bitmap_block + 1;
    s->root_inode = 1;
    strcpy(s->volume_name, "test");
    uint64_t data = s->inode_table_block + table;
    for (uint64_t b = 0; b < data; b++) set_bit(s->block_bitmap_block, b);
    set_bit(s->inode_bitmap_block, 0);
    make_dir(1, 1, data);
    make_dir(2, 1, data + 1);
    make_dir(3, 1, data + 2);
    uint8_t *root = disk + data * BS;
    ((nxfs_dirent_t *)(root + 32))->record_len = 32;
    entry(root + 64, 2, 32, "a", 1);
    entry(root + 96, 3, BS - 96, "b", 1);
    s->free_blocks = blocks - data - 3;
    s->free_inodes = inodes - 4;
    s->checksum = crc(disk, SB_SUMMED);
}

static int mount_now(void) {
    static int first = 1;
    if (first) { vfs_init(); nxfs_init(); first = 0; }
    else {
        /* As after pulling the plug: unmounting must not repair the disk */
        unplugged = 1;
        vfs_unmount("/");
        unplugged = 0;
    }
    return vfs_mount("/", &dev, "nxfs", 0);
}

static void remount(void) {
    int rc = mount_now();
    CHECK(rc == VFS_OK, "the volume does not mount (%d)", rc);
}

static void volume(void) { make_volume(512, 64); remount(); }

/* ============ Files ============ */

static uint8_t io[600 * BS];

/* Set by a case that leaves a hole at the end of a file, which is valid */
static int holes_ok;

static uint8_t pattern(int id, uint64_t pos) {      /* never 0 */
    return (uint8_t)(1 + (pos * 7 + (pos >> 8) * 13 + (uint64_t)id * 50) % 251);
}

/* Bytes stored, or the error of the first call that failed */
static int64_t put(const char *path, int id, uint64_t at, uint64_t size) {
    int err;
    vfs_file_t *f = vfs_open_ex(path, VFS_O_WRONLY | VFS_O_CREATE, &err);
    if (!f) return err;
    CHECK(vfs_seek(f, (int64_t)at, VFS_SEEK_SET) == (int64_t)at, "seek %s", path);
    for (uint64_t i = 0; i < size; i++) io[i] = pattern(id, at + i);
    int64_t r = vfs_write(f, io, size);
    vfs_close(f);
    return r;
}

/* "" when the file holds exactly @size bytes of pattern @id, else what is wrong */
static const char *look(const char *path, int id, uint64_t size) {
    static char why[200];
    vfs_file_t *f = vfs_open(path, VFS_O_RDONLY);
    if (!f) { snprintf(why, sizeof(why), "%s is not there", path); return why; }
    memset(io, 0, size + 1);
    int64_t got = 0, r;
    while ((uint64_t)got <= size && (r = vfs_read(f, io + got, size + 1 - (uint64_t)got)) > 0) got += r;
    vfs_close(f);
    if ((uint64_t)got != size) {
        snprintf(why, sizeof(why), "%s: %lld of %llu bytes can be read", path, (long long)got, (unsigned long long)size);
        return why;
    }
    for (uint64_t i = 0; i < size; i++) {
        if (io[i] != pattern(id, i)) {
            snprintf(why, sizeof(why), "%s: wrong byte at %llu", path, (unsigned long long)i);
            return why;
        }
    }
    return "";
}

#define STORE(path, id, size) do { \
    int64_t r_ = put(path, id, 0, size); \
    CHECK(r_ == (int64_t)(size), "writing %s gave %lld", path, (long long)r_); \
} while (0)
#define HOLDS(path, id, size, when) do { \
    const char *w_ = look(path, id, size); \
    CHECK(!*w_, "%s: %s", when, w_); \
} while (0)

static int resize(const char *path, uint64_t size) {
    vfs_file_t *f = vfs_open(path, VFS_O_RDWR);
    if (!f) return VFS_ERR_NOT_FOUND;
    int rc = vfs_truncate(f, size);
    vfs_close(f);
    return rc;
}

static uint64_t free_now(void) {
    vfs_statfs_t s;
    CHECK(vfs_statfs("/", &s) == VFS_OK, "statfs");
    return s.free_blocks;
}

static uint64_t clear_bits(void) {
    uint64_t n = 0;
    for (uint64_t b = 0; b < sb()->total_blocks; b++) n += !bit(sb()->block_bitmap_block, b);
    return n;
}

/* The names in a directory except . and .. */
static uint32_t names(const char *path, vfs_dirent_t *e, uint32_t max) {
    static vfs_dirent_t all[200];
    uint32_t got = 0, n = 0;
    CHECK(vfs_readdir(path, all, 200, &got) == VFS_OK, "listing %s failed", path);
    for (uint32_t i = 0; i < got && n < max; i++)
        if (strcmp(all[i].name, ".") && strcmp(all[i].name, "..")) e[n++] = all[i];
    return n;
}

/* ============ Is the volume sound? ============ */

static uint8_t *owner;                  /* inode that has the block */
static int twins;                       /* inodes with two names */

/* Every inode and block in use is marked as used, and no block has two owners */
static const char *sound_dir(uint64_t dir, int depth, uint8_t *seen) {
    static char why[160];
    if (depth > 6) return "directories nested without end";
    for (int x = 0; x < 12 && ino(dir)->extents[x].block_count; x++) {
        for (uint32_t b = 0; b < ino(dir)->extents[x].block_count; b++) {
            uint8_t *block = disk + (ino(dir)->extents[x].start_block + b) * BS;
            for (uint32_t pos = 0; pos + 12 < BS; ) {
                nxfs_dirent_t *d = (nxfs_dirent_t *)(block + pos);
                if (d->record_len == 0) break;
                uint64_t n = d->inode;
                int dots = x == 0 && b == 0 && (pos == 0 || pos == 32);     /* . and .. */
                pos += d->record_len;
                if (n == 0 || dots) continue;
                if (n >= sb()->total_inodes) return "a name points past the inode table";
                if (!bit(sb()->inode_bitmap_block, n)) return "a file's inode is marked free";
                if (seen[n]) { twins++; continue; }
                seen[n] = 1;
                nxfs_inode_t *i = ino(n);
                uint64_t held = 0;
                for (int e = 0; e < 12 && i->extents[e].block_count; e++) {
                    for (uint32_t k = 0; k < i->extents[e].block_count; k++, held++) {
                        uint64_t p = i->extents[e].start_block + k;
                        if (p >= sb()->total_blocks) return "a file has a block past the end";
                        if (!bit(sb()->block_bitmap_block, p)) {
                            snprintf(why, sizeof(why), "block %llu of inode %llu is marked free",
                                     (unsigned long long)p, (unsigned long long)n);
                            return why;
                        }
                        if (owner[p]) return "two files share a block";
                        owner[p] = (uint8_t)n;
                    }
                }
                if (i->size > held * BS && !holes_ok) return "a file is longer than its blocks";
                if (i->flags & NXFS_INODE_DIR) {
                    const char *w = sound_dir(n, depth + 1, seen);
                    if (*w) return w;
                }
            }
        }
    }
    return "";
}

static const char *sound(void) {
    static uint8_t seen[70000];
    memset(seen, 0, sizeof(seen));
    owner = calloc(disk_blocks, 1);
    twins = 0;
    const char *w = sound_dir(sb()->root_inode, 0, seen);
    free(owner);
    return w;
}
#define SOUND(when) do { const char *w_ = sound(); CHECK(!*w_, "%s: %s", when, w_); } while (0)

static int path_exists(const char *path) {
    vfs_node_t *n = vfs_resolve(path);
    int found = n != NULL;
    vfs_node_put(n);
    return found;
}

static uint64_t inode_of(const char *path) {
    vfs_node_t *n = vfs_resolve(path);
    CHECK(n, "%s is not there", path);
    uint64_t i = n->inode;
    vfs_node_put(n);
    return i;
}

/* ============ Cases: format and mount ============ */

static void t_format(void) {
    new_disk(1024);
    CHECK(nxfs_format(&dev, 1024, "Disk", 0, NULL) == 0, "format failed");
    CHECK(sb()->magic == NXFS_MAGIC && !strcmp(sb()->volume_name, "Disk"), "superblock");
    CHECK(sb()->checksum == crc(disk, SB_SUMMED), "superblock checksum");
    CHECK(clear_bits() == sb()->free_blocks, "free count %llu, bitmap has %llu free",
          (unsigned long long)sb()->free_blocks, (unsigned long long)clear_bits());
    remount();
    vfs_dirent_t e[4];
    CHECK(names("/", e, 4) == 0, "a new volume is not empty");
    CHECK(put("/one", 1, 0, 5000) == 5000, "write");
    remount();
    HOLDS("/one", 1, 5000, "after a restart");
}

static void t_format_refuses(void) {
    new_disk(200);
    CHECK(nxfs_format(&dev, 127, "x", 0, NULL) != 0, "a volume of 127 blocks was made");
    CHECK(nxfs_format(NULL, 200, "x", 0, NULL) != 0, "no device was accepted");
    nxfs_set_block_ops(NULL);
    CHECK(nxfs_format(&dev, 200, "x", 0, NULL) != 0, "format without a disk driver succeeded");
    for (uint64_t i = 0; i < 200 * BS; i++) CHECK(disk[i] == 0, "a refused format wrote to the disk");
}

/* One bitmap block describes 32768 blocks */
static void t_format_bitmap_edge(void) {
    new_disk(32769);
    CHECK(nxfs_format(&dev, 32769, "x", 0, NULL) == 0, "format failed");
    CHECK(sb()->inode_bitmap_block >= sb()->block_bitmap_block + 2,
          "32769 blocks got a bitmap for 32768; the last bit is in the inode bitmap");
}

static void t_format_write_error(void) {
    new_disk(200);
    for (uint32_t k = 1; k < 100; k++) {
        writes_done = 0;
        fail_write_at = 0;
        CHECK(nxfs_format(&dev, 200, "x", 0, NULL) == 0, "format failed");
        uint32_t total = writes_done;
        if (k > total) return;
        writes_done = 0;
        fail_write_at = k;
        CHECK(nxfs_format(&dev, 200, "x", 0, NULL) != 0, "write %u of %u failed and format reported success", k, total);
    }
}

static void t_mount_refuses(void) {
    make_volume(512, 64);
    sb()->magic ^= 1;
    CHECK(mount_now() != VFS_OK, "a wrong magic number was accepted");
    sb()->magic ^= 1;
    fail_reads = 1;
    CHECK(mount_now() != VFS_OK, "an unreadable disk was mounted");
    fail_reads = 0;
    CHECK(mount_now() == VFS_OK, "the good volume does not mount");
}

static void t_mount_damaged(void) {
    make_volume(512, 64);
    sb()->total_blocks = 1ull << 40;                    /* the checksum no longer fits */
    CHECK(mount_now() != VFS_OK, "a superblock with a wrong checksum was mounted");
}

static void t_mount_version(void) {
    make_volume(512, 64);
    sb()->version = NXFS_VERSION + 1;
    sb()->checksum = crc(disk, SB_SUMMED);
    CHECK(mount_now() != VFS_OK, "a volume of a newer version was mounted for writing");
}

/* ============ Cases: files ============ */

static void t_file(void) {
    volume();
    STORE("/a/f", 1, 10000);
    HOLDS("/a/f", 1, 10000, "at once");
    SOUND("after the write");
    remount();
    HOLDS("/a/f", 1, 10000, "after a restart");
    vfs_node_t st;
    CHECK(vfs_stat("/a/f", &st) == VFS_OK && st.size == 10000 && st.type == VFS_FILE, "stat");
}

static void t_overwrite(void) {
    volume();
    STORE("/a/f", 1, 5 * BS);
    vfs_file_t *f = vfs_open("/a/f", VFS_O_RDWR);
    CHECK(f, "open");
    vfs_seek(f, BS - 3, VFS_SEEK_SET);
    for (int i = 0; i < 10; i++) io[i] = pattern(1, (uint64_t)(BS - 3 + i));
    CHECK(vfs_write(f, "0123456789", 10) == 10, "write over a block edge");
    vfs_seek(f, BS - 3, VFS_SEEK_SET);
    uint8_t b[10];
    CHECK(vfs_read(f, b, 10) == 10 && !memcmp(b, "0123456789", 10), "read it back");
    vfs_seek(f, BS - 3, VFS_SEEK_SET);
    CHECK(vfs_write(f, io, 10) == 10, "write the old bytes again");
    vfs_close(f);
    remount();
    HOLDS("/a/f", 1, 5 * BS, "the bytes around it");
}

static void t_small_writes(void) {
    volume();
    for (uint64_t at = 0; at < 3 * BS; at += 100)
        CHECK(put("/a/f", 1, at, 100) == 100, "write at %llu", (unsigned long long)at);
    remount();
    HOLDS("/a/f", 1, (3 * BS + 99) / 100 * 100, "after a restart");
}

static void t_handles(void) {
    volume();
    STORE("/a/f", 1, 100);
    vfs_file_t *r = vfs_open("/a/f", VFS_O_RDONLY);
    CHECK(r, "open");
    CHECK(put("/a/f", 1, 100, 9000) == 9000, "append through a second handle");
    int64_t got = 0, n;
    while ((n = vfs_read(r, io + got, 20000)) > 0) got += n;
    CHECK(got == 9100, "the first handle sees %lld of 9100 bytes", (long long)got);
    vfs_close(r);
}

static void t_resize(void) {
    volume();
    STORE("/a/f", 1, 5 * BS);
    CHECK(resize("/a/f", BS + 10) == VFS_OK, "shorten");
    HOLDS("/a/f", 1, BS + 10, "shortened");
    SOUND("shortened");
    CHECK(resize("/a/f", 3 * BS) == VFS_OK, "grow");
    remount();
    vfs_file_t *f = vfs_open("/a/f", VFS_O_RDONLY);
    CHECK(f && vfs_read(f, io, 4 * BS) == 3 * BS, "grown length");
    for (uint32_t i = 0; i < 3 * BS; i++)
        CHECK(io[i] == (i < BS + 10 ? pattern(1, i) : 0), "byte %u after growing", i);
    CHECK(resize("/a/f", 0) == VFS_OK, "empty it");
    SOUND("emptied");
}

/* A write past the end leaves zeros in between, as on FAT */
static void t_gap(void) {
    volume();
    CHECK(put("/a/f", 1, 5 * BS, 100) == 100, "write past the end");
    vfs_file_t *f = vfs_open("/a/f", VFS_O_RDONLY);
    CHECK(f, "open");
    memset(io, 0xEE, 6 * BS);
    int64_t got = 0, r;
    while ((r = vfs_read(f, io + got, 6 * BS)) > 0) got += r;
    CHECK(got == 5 * BS + 100, "%lld of %d bytes can be read", (long long)got, 5 * BS + 100);
    for (uint32_t i = 0; i < 5 * BS; i++) CHECK(io[i] == 0, "byte %u is not 0", i);
}

static void t_48k(void) {
    volume();
    STORE("/a/f", 1, 12 * BS);
    remount();
    HOLDS("/a/f", 1, 12 * BS, "after a restart");
}

static void t_large(void) {
    volume();
    int64_t r = put("/a/f", 1, 0, 100 * BS);
    remount();
    CHECK(r == 100 * BS, "400 KB on an empty 2 MB volume: the write gave %lld", (long long)r);
    HOLDS("/a/f", 1, 100 * BS, "the write reported success");
}

/* Whatever the largest file is: what write() reports as stored is stored */
static void t_no_silent_loss(void) {
    volume();
    uint64_t before = clear_bits();
    int64_t r = put("/a/f", 1, 0, 20 * BS);
    if (r < 0) return;
    remount();
    HOLDS("/a/f", 1, (uint64_t)r, "bytes reported as written");
    CHECK(before - clear_bits() == ((uint64_t)r + BS - 1) / BS, "blocks lost");
}

/* ============ Cases: directories ============ */

static void t_two_names(void) {
    volume();
    CHECK(vfs_create("/a/first.txt", VFS_FILE, 0644) == VFS_OK, "create");
    CHECK(vfs_create("/a/second.txt", VFS_FILE, 0644) == VFS_OK, "create the second");
    vfs_dirent_t e[8];
    uint32_t n = names("/a", e, 8);
    CHECK(path_exists("/a/first.txt"), "first.txt is gone after second.txt was created");
    CHECK(n == 2 && path_exists("/a/second.txt"), "%u names listed, not 2", n);
}

static void t_dots(void) {
    volume();
    CHECK(vfs_create("/a/f", VFS_FILE, 0644) == VFS_OK, "create");
    CHECK(path_exists("/a/.."), ".. is gone after a file was created");
}

static void t_long_name(void) {
    volume();
    const char *p = "/a/Quarterly report 2026 final.txt";
    int rc = vfs_create(p, VFS_FILE, 0644);
    CHECK(rc != VFS_OK || path_exists(p), "a 31-character name was created and cannot be found");
    CHECK(rc == VFS_OK, "a 31-character name was refused (%d)", rc);
}

static void t_many(void) {
    volume();
    char p[32];
    for (int i = 0; i < 40; i++) {
        snprintf(p, sizeof(p), "/a/n%02d", i);
        CHECK(vfs_create(p, VFS_FILE, 0644) == VFS_OK, "creating file %d", i + 1);
    }
    for (int i = 0; i < 40; i++) {
        snprintf(p, sizeof(p), "/a/n%02d", i);
        CHECK(path_exists(p), "file %d of 40 cannot be found", i + 1);
    }
}

/* 40 names laid out by this test, so only the lookup is tested */
static void t_find_many(void) {
    make_volume(512, 64);
    uint8_t *b = disk + ino(2)->extents[0].start_block * BS;
    ((nxfs_dirent_t *)(b + 32))->record_len = 32;
    for (int i = 0; i < 40; i++) {
        char n[16];
        snprintf(n, sizeof(n), "n%02d", i);
        set_bit(sb()->inode_bitmap_block, (uint64_t)(4 + i));
        ino((uint64_t)(4 + i))->flags = NXFS_INODE_FILE;
        entry(b + 64 + i * 32, (uint64_t)(4 + i), i == 39 ? BS - 64 - 39 * 32 : 32, n, 0);
    }
    remount();
    vfs_dirent_t e[50];
    CHECK(names("/a", e, 50) == 40, "listing");
    CHECK(path_exists("/a/n05"), "n05");
    CHECK(path_exists("/a/n39"), "the last of 40 files is listed but cannot be opened");
}

static void t_mkdir(void) {
    volume();
    CHECK(vfs_create("/a/d", VFS_DIRECTORY, 0755) == VFS_OK, "mkdir");
    CHECK(vfs_create("/a/d", VFS_DIRECTORY, 0755) == VFS_ERR_EXIST, "the same name twice");
    STORE("/a/d/f", 1, 5000);
    SOUND("nested file");
    remount();
    HOLDS("/a/d/f", 1, 5000, "after a restart");
    CHECK(vfs_unlink("/a/d") == VFS_ERR_NOT_EMPTY, "a directory with a file in it was deleted");
    HOLDS("/a/d/f", 1, 5000, "after the refused delete");
}

static void t_delete(void) {
    volume();
    uint64_t before = free_now();
    STORE("/a/f", 1, 5 * BS);
    CHECK(free_now() == before - 5, "free blocks after writing 5");
    CHECK(vfs_unlink("/a/f") == VFS_OK, "delete");
    CHECK(free_now() == before && clear_bits() == before, "space was not given back");
    CHECK(sb()->free_blocks == before, "free count on the disk");
}

static void t_after_delete(void) {
    volume();
    STORE("/a/f", 1, 5000);
    CHECK(vfs_unlink("/a/f") == VFS_OK, "delete");
    vfs_dirent_t e[8];
    CHECK(names("/a", e, 8) == 0, "the deleted file is still listed");
    STORE("/a/g", 2, 5000);
    HOLDS("/a/g", 2, 5000, "a new file");
}

/* The entries behind a deleted one stay visible; laid out by this test */
static void t_delete_first(void) {
    make_volume(512, 64);
    uint8_t *b = disk + ino(2)->extents[0].start_block * BS;
    ((nxfs_dirent_t *)(b + 32))->record_len = 32;
    for (int i = 0; i < 2; i++) {
        set_bit(sb()->inode_bitmap_block, (uint64_t)(4 + i));
        ino((uint64_t)(4 + i))->flags = NXFS_INODE_FILE;
        entry(b + 64 + i * 32, (uint64_t)(4 + i), i ? BS - 96 : 32, i ? "two" : "one", 0);
    }
    remount();
    CHECK(path_exists("/a/one") && path_exists("/a/two"), "both files");
    CHECK(vfs_unlink("/a/one") == VFS_OK, "delete");
    CHECK(path_exists("/a/two"), "deleting one file hid the next one");
}

static void t_move(void) {
    volume();
    STORE("/a/f", 1, 9000);
    CHECK(vfs_rename("/a/f", "/b/g") == VFS_OK, "move");
    HOLDS("/b/g", 1, 9000, "moved");
    remount();
    HOLDS("/b/g", 1, 9000, "after a restart");
    SOUND("moved");
    CHECK(twins == 0, "the file has two names");
}

static void t_rename(void) {
    volume();
    STORE("/a/f", 1, 9000);
    CHECK(vfs_rename("/a/f", "/a/g") == VFS_OK, "rename");
    HOLDS("/a/g", 1, 9000, "renamed");
    CHECK(!path_exists("/a/f"), "the old name is still there");
}

/* ============ Cases: limits and errors ============ */

static void t_full_disk(void) {
    make_volume(150, 64);
    remount();
    STORE("/a/keep", 1, 3 * BS);
    uint64_t left = free_now();
    /* use the space up with files the format can hold */
    char p[32];
    CHECK(left > 12, "test: no space to fill");
    set_bit(sb()->block_bitmap_block, 0);
    for (uint64_t b = 0, n = clear_bits() - 4; b < 150 && n; b++)
        if (!bit(sb()->block_bitmap_block, b)) { set_bit(sb()->block_bitmap_block, b); n--; }
    snprintf(p, sizeof(p), "/b/f");
    int64_t r = put(p, 2, 0, 8 * BS);
    CHECK(r == 4 * BS, "4 blocks free, 8 wanted: write gave %lld", (long long)r);
    r = put(p, 2, 4 * BS, 10);
    CHECK(r == VFS_ERR_NO_SPACE, "a write on a full disk gave %lld", (long long)r);
    remount();
    HOLDS("/a/keep", 1, 3 * BS, "the other file");
    HOLDS("/b/f", 2, 4 * BS, "what was reported as written");
    SOUND("full disk");
    CHECK(vfs_unlink("/b/f") == VFS_OK, "delete on a full disk");
    CHECK(put("/a/keep", 1, 3 * BS, BS) == BS, "the freed space can be used");
}

static void t_no_inodes(void) {
    make_volume(512, 5);                /* one inode is free */
    remount();
    CHECK(vfs_create("/a/f", VFS_FILE, 0644) == VFS_OK, "the last inode");
    CHECK(vfs_create("/b/g", VFS_FILE, 0644) == VFS_ERR_NO_SPACE, "a file without an inode");
    CHECK(path_exists("/a/f") && !path_exists("/b/g"), "names");
}

static void t_read_error(void) {
    volume();
    STORE("/a/f", 1, 5000);
    vfs_file_t *f = vfs_open("/a/f", VFS_O_RDONLY);
    fail_reads = 1;
    CHECK(f && vfs_read(f, io, 100) == VFS_ERR_IO, "a failed disk read was not reported");
}

/* Kernel stacks are KERNEL_STACK_SIZE (core/process.h), 16 KB, and the system
 * call and the disk driver need part of it */
static void t_stack(void) {
    volume();
    char *top = __builtin_frame_address(0);
    stack_low = NULL;
    CHECK(vfs_create("/a/d", VFS_DIRECTORY, 0755) == VFS_OK, "mkdir");
    long used = top - stack_low;
    CHECK(used < 12 * 1024, "creating a directory takes %ld bytes of stack", used);
}

/* Every write of every operation fails once, and all after it: the caller is
 * told, and nothing else on the volume is damaged */
static int op_write(void) { return put("/b/f", 2, 0, 3 * BS) == 3 * BS ? 0 : -1; }
static int op_append(void) { return put("/b/f", 2, 3 * BS, 3 * BS) == 3 * BS ? 0 : -1; }
static int op_shorten(void) { return resize("/b/f", BS); }
static int op_shorten_mid(void) { return resize("/b/f", BS + 700); }
static int op_gap(void) { holes_ok = 1; return put("/b/f", 2, 0, 0) || resize("/b/f", 2 * BS + 50) || resize("/b/f", 5 * BS) ? -1 : 0; }

/* After a cut or failed change of length: what is in the file is what was
 * written there, or zeros past the point it had been cut to */
static const char *old_or_new(int (*op)(void)) {
    if (op != op_shorten && op != op_shorten_mid && op != op_append && op != op_gap) return "";
    vfs_node_t *n = vfs_resolve("/b/f");
    if (!n) return "the file is gone";
    uint64_t size = n->size;
    vfs_node_put(n);
    if (op != op_gap) return look("/b/f", 2, size);
    vfs_file_t *f = vfs_open("/b/f", VFS_O_RDONLY);
    if (!f) return "cannot open";
    int64_t got = vfs_read(f, io, 6 * BS);
    vfs_close(f);
    if (got != (int64_t)size) return "wrong length";
    for (uint64_t i = 0; i < size; i++) {
        uint8_t want = i < 2 * BS + 50 || size == 3 * BS ? pattern(2, i) : 0;
        if (io[i] != want) return size == 3 * BS ? "the old contents are damaged" : "cut off data is back";
    }
    return "";
}
static int op_delete(void) { return vfs_unlink("/b/f"); }
static int op_move(void) { return vfs_rename("/b/f", "/a/d/m"); }
static int op_rename(void) { return vfs_rename("/b/f", "/b/g"); }
static int op_mkdir(void) { return vfs_create("/b/d", VFS_DIRECTORY, 0755); }

/* After an operation that failed or was cut off: the other file is whole, and
 * using the volume further damages neither it nor the new file */
#define KEEP (2 * BS + 77)
static void still_good(const char *op, uint32_t k) {
    const char *w = look("/a/keep", 3, KEEP);
    CHECK(!*w, "%s %u: %s", op, k, w);
    CHECK(put("/a/new", 4, 0, 5 * BS) == 5 * BS, "%s %u: a new file cannot be written", op, k);
    put("/b/f", 2, 0, 4 * BS);
    w = look("/a/new", 4, 5 * BS);
    if (!*w) w = look("/a/keep", 3, KEEP);
    if (!*w) w = sound();
    CHECK(!*w, "%s %u, then more writes: %s", op, k, w);
}

/* /a/d, /a/keep and, when wanted, /b/f with 3 blocks. Returns a copy of the disk */
static uint8_t *prepare(int with_file) {
    volume();
    CHECK(vfs_create("/a/d", VFS_DIRECTORY, 0755) == VFS_OK, "setup");
    STORE("/a/keep", 3, KEEP);
    if (with_file) STORE("/b/f", 2, 3 * BS);
    vfs_sync_all(NULL);
    uint8_t *image = malloc(disk_blocks * BS);
    memcpy(image, disk, disk_blocks * BS);
    return image;
}

static void write_errors(int (*op)(void), int with_file) {
    uint8_t *image = prepare(with_file);
    writes_done = 0;
    CHECK(op() == 0, "the operation fails on a good disk");
    uint32_t total = writes_done;
    for (uint32_t i = 0; i < 3 * total; i++) {
        uint32_t k = i % total + 1;
        fail_how = i / total;
        memcpy(disk, image, disk_blocks * BS);
        remount();
        writes_done = 0;
        fail_write_at = k;
        int rc = op();
        fail_write_at = 0;
        CHECK(rc != 0, "write %u of %u failed and success was reported", k, total);
        remount();
        const char *w = sound();
        CHECK(!*w, "write %u of %u failed (kind %d): %s", k, total, (int)fail_how, w);
        w = old_or_new(op);
        CHECK(!*w, "write %u of %u failed (kind %d): %s", k, total, (int)fail_how, w);
        if (op == op_move) {
            CHECK(twins == 0 || fail_how == AND_ALL_LATER, "write %u of %u failed (kind %d): the file has two names", k, total, (int)fail_how);
            CHECK(!*look("/b/f", 2, 3 * BS) || !*look("/a/d/m", 2, 3 * BS), "write %u of %u failed (kind %d): the moved file is gone", k, total, (int)fail_how);
        }
        still_good("failed write", k);
    }
}

static void t_err_write(void) { write_errors(op_write, 0); }
static void t_err_append(void) { write_errors(op_append, 1); }
static void t_err_shorten(void) { write_errors(op_shorten, 1); }
static void t_err_shorten_mid(void) { write_errors(op_shorten_mid, 1); }
static void t_err_gap(void) { write_errors(op_gap, 1); }
static void t_err_delete(void) { write_errors(op_delete, 1); }
static void t_err_rename(void) { write_errors(op_rename, 1); }
static void t_err_move(void) { write_errors(op_move, 1); }
static void t_err_mkdir(void) { write_errors(op_mkdir, 0); }

/* ============ Cases: power cuts ============ */

/*
 * The power goes after each write of the operation. @reorder: the drive has a
 * cache and had stored any part of what came after the last flush.
 */
static void cuts(int (*op)(void), int with_file, int reorder) {
    uint8_t *image = prepare(with_file);
    wlog = malloc(LOG_MAX * sizeof(*wlog));
    recording = 1;
    CHECK(op() == 0, "the operation fails");
    recording = 0;
    uint32_t rng = 12345, n = wlog_n;
    for (uint32_t k = 0; k <= n; k++) {
        for (int round = 0; round < (reorder ? 12 : 1); round++) {
            memcpy(disk, image, disk_blocks * BS);
            uint32_t safe = 0;
            for (uint32_t i = 0; i < k; i++) if (wlog[i].block == FLUSH_MARK) safe = i + 1;
            for (uint32_t i = 0; i < k; i++) {
                rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
                int keep = !reorder || i < safe || (round == 0 ? i == k - 1 : round == 1 ? i != safe : (rng & 1) != 0);
                if (wlog[i].block != FLUSH_MARK && keep) memcpy(disk + wlog[i].block * BS, wlog[i].data, BS);
            }
            remount();
            const char *w = sound();
            CHECK(!*w, "power cut after write %u of %u%s: %s", k, n, reorder ? ", reordered" : "", w);
            CHECK(twins == 0, "power cut after write %u of %u: the file has two names", k, n);
            CHECK(op != op_rename || look("/b/f", 2, 3 * BS)[0] == 0 || look("/b/g", 2, 3 * BS)[0] == 0,
                  "power cut after write %u of %u: the renamed file is gone", k, n);
            CHECK(op != op_move || look("/b/f", 2, 3 * BS)[0] == 0 || look("/a/d/m", 2, 3 * BS)[0] == 0,
                  "power cut after write %u of %u: the moved file is gone", k, n);
            w = old_or_new(op);
            CHECK(!*w, "power cut after write %u of %u: %s", k, n, w);
            still_good("power cut", k);
        }
    }
}

static void t_cut_write(void) { cuts(op_write, 0, 0); }
static void t_cut_append(void) { cuts(op_append, 1, 0); }
static void t_cut_shorten(void) { cuts(op_shorten, 1, 0); }
static void t_cut_delete(void) { cuts(op_delete, 1, 0); }
static void t_cut_move(void) { cuts(op_move, 1, 0); }
static void t_cut_mkdir(void) { cuts(op_mkdir, 0, 0); }
static void t_cache_write(void) { cuts(op_write, 0, 1); }
static void t_cache_append(void) { cuts(op_append, 1, 1); }
static void t_cache_delete(void) { cuts(op_delete, 1, 1); }
static void t_cut_shorten_mid(void) { cuts(op_shorten_mid, 1, 0); }
static void t_cut_gap(void) { cuts(op_gap, 1, 0); }
static void t_cache_shorten_mid(void) { cuts(op_shorten_mid, 1, 1); }
static void t_cache_gap(void) { cuts(op_gap, 1, 1); }
static void t_cut_rename(void) { cuts(op_rename, 1, 0); }
static void t_cache_shorten(void) { cuts(op_shorten, 1, 1); }
static void t_cache_rename(void) { cuts(op_rename, 1, 1); }
static void t_cache_mkdir(void) { cuts(op_mkdir, 0, 1); }

/* The same for a directory that needs a second block for the new name */
static void t_cut_grow_dir(void) {
    for (int k = 1; k < 12; k++) {
        make_volume(512, 400);
        remount();
        char p[32];
        for (int i = 0; i < 254; i++) {
            snprintf(p, sizeof(p), "/b/n%03d", i);
            CHECK(vfs_create(p, VFS_FILE, 0644) == VFS_OK, "file %d", i);
        }
        CHECK(ino(3)->size == BS, "test: the directory has grown already");
        writes_done = 0;
        fail_write_at = (uint32_t)k;
        int rc = vfs_create("/b/last", VFS_FILE, 0644);
        fail_write_at = 0;
        remount();
        SOUND("growing a directory failed");
        for (int i = 0; i < 254; i += 23) {
            snprintf(p, sizeof(p), "/b/n%03d", i);
            CHECK(path_exists(p), "%s is gone", p);
        }
        if (rc == VFS_OK) {
            CHECK(path_exists("/b/last") && ino(3)->size == 2 * BS && k > 5, "the name in the second block");
            return;
        }
    }
    fail(__LINE__, "never succeeded");
}

/* ============ Cases: more files ============ */

static void t_300_files(void) {
    make_volume(1024, 400);
    remount();
    char p[32];
    for (int i = 0; i < 300; i++) {
        snprintf(p, sizeof(p), "/a/file%03d", i);
        CHECK(vfs_create(p, VFS_FILE, 0644) == VFS_OK, "creating file %d", i);
    }
    remount();
    for (int i = 0; i < 300; i++) {
        snprintf(p, sizeof(p), "/a/file%03d", i);
        CHECK(path_exists(p), "%s", p);
    }
    for (int i = 0; i < 300; i++) {
        snprintf(p, sizeof(p), "/a/file%03d", i * 7 % 300);
        CHECK(vfs_unlink(p) == VFS_OK, "deleting %s", p);
    }
    vfs_dirent_t e[4];
    CHECK(names("/a", e, 4) == 0, "the directory is not empty");
    CHECK(vfs_unlink("/a") == VFS_OK, "delete the emptied directory");
    SOUND("all deleted");
}

/* Space freed is used again, without a remount in between */
static void t_reuse_space(void) {
    make_volume(300, 64);
    remount();
    int64_t first = 0;
    for (int i = 0; i < 4; i++) {
        int64_t r = put("/a/f", i, 0, 400 * BS);
        CHECK(r > 0 && r < 400 * BS && r % BS == 0, "round %d: wrote %lld", i, (long long)r);
        if (i == 0) first = r;
        CHECK(r == first, "round %d: %lld bytes fit, %lld at first", i, (long long)r, (long long)first);
        HOLDS("/a/f", i, (uint64_t)r, "a full disk");
        if (i % 2) CHECK(resize("/a/f", 0) == VFS_OK, "shorten");
        CHECK(vfs_unlink("/a/f") == VFS_OK, "delete");
    }
}

/* Two files growing in turns share the free space without running out of extents */
static void t_side_by_side(void) {
    make_volume(4096, 64);
    remount();
    for (uint64_t i = 0; i < 500; i++) {
        CHECK(put("/a/f", 1, i * BS, BS) == BS, "block %llu of the first", (unsigned long long)i);
        CHECK(put("/b/g", 2, i * BS, BS) == BS, "block %llu of the second", (unsigned long long)i);
    }
    remount();
    HOLDS("/a/f", 1, 500 * BS, "first");
    HOLDS("/b/g", 2, 500 * BS, "second");
    SOUND("side by side");
}

/* Too many pieces for the inode: refused, and nothing already stored is lost */
static void t_too_many_pieces(void) {
    volume();
    int64_t r = 0;
    int i;
    for (i = 0; i < 30 && r >= 0; i++) r = put("/a/f", 1, (uint64_t)(40 - i) * 3 * BS, BS);
    CHECK(r == VFS_ERR_FBIG && i == 13, "write %d gave %lld", i, (long long)r);
    remount();
    vfs_file_t *f = vfs_open("/a/f", VFS_O_RDONLY);
    CHECK(f, "open");
    for (int k = 0; k < 12; k++) {
        uint64_t at = (uint64_t)(40 - k) * 3 * BS;
        vfs_seek(f, (int64_t)at, VFS_SEEK_SET);
        CHECK(vfs_read(f, io, BS) == BS && io[5] == pattern(1, at + 5), "piece %d", k);
    }
    vfs_close(f);
    uint64_t before = clear_bits();
    CHECK(resize("/a/f", 3 * 35 * BS) == VFS_OK, "shorten a file whose pieces are not in order");
    CHECK(clear_bits() == before + 6, "%llu blocks freed, not 6", (unsigned long long)(clear_bits() - before));
}

static void t_move_dir(void) {
    volume();
    CHECK(vfs_create("/a/d", VFS_DIRECTORY, 0755) == VFS_OK, "mkdir");
    STORE("/a/d/f", 1, 100);
    CHECK(vfs_rename("/a", "/a/d/x") != VFS_OK, "a directory was moved into itself");
    HOLDS("/a/d/f", 1, 100, "after the refused move");
    CHECK(vfs_rename("/a/d", "/b/d") == VFS_OK, "move");
    HOLDS("/b/d/f", 1, 100, "moved");
    CHECK(inode_of("/b/d/..") == 3, ".. of the moved directory");
}

static void t_attributes(void) {
    volume();
    STORE("/a/f", 1, 100);
    vfs_node_t *n = vfs_resolve("/a/f");
    CHECK(put("/a/f", 1, 100, 9000) == 9000, "append after the lookup");
    CHECK(n->ops->chmod(n, 0600) == VFS_OK && n->ops->chown(n, 5, 6) == VFS_OK, "chmod and chown");
    vfs_node_put(n);
    remount();
    HOLDS("/a/f", 1, 9100, "chmod through an older node");
    vfs_node_t st;
    CHECK(vfs_stat("/a/f", &st) == VFS_OK && st.permissions == 0600 && st.uid == 5 && st.gid == 6, "attributes");
}

/* A bit of everything, with refusals. Returns the number of calls that failed. */
static int everything(void) {
    holes_ok = 1;
    vfs_dirent_t e[8];
    uint32_t got;
    int bad = 0;
    bad += put("/a/f", 1, 0, 3 * BS) != 3 * BS;
    bad += vfs_create("/a/f", VFS_FILE, 0644) != VFS_ERR_EXIST;
    bad += vfs_create("/a/d", VFS_DIRECTORY, 0755) != VFS_OK;
    bad += vfs_unlink("/a") != VFS_ERR_NOT_EMPTY;
    bad += vfs_rename("/a", "/a/d/x") != VFS_ERR_INVALID;
    bad += vfs_rename("/a/d", "/b/d") != VFS_OK;
    bad += vfs_rename("/a/f", "/b/d/g") != VFS_OK;
    bad += vfs_rename("/b/d/g", "/b/d/h") != VFS_OK;
    bad += resize("/b/d/h", 5000) != VFS_OK;
    bad += resize("/b/d/h", 9000) != VFS_OK;
    bad += vfs_readdir("/b/d", e, 8, &got) != VFS_OK;
    bad += vfs_unlink("/b/d/h") != VFS_OK;
    bad += vfs_unlink("/b/d") != VFS_OK;
    bad += vfs_unlink("/b/none") != VFS_ERR_NOT_FOUND;
    return bad;
}

/* No call keeps memory */
static void t_memory(void) {
    volume();
    int64_t before = live;
    for (int i = 0; i < 3; i++) CHECK(everything() == 0, "round %d", i);
    CHECK(live == before, "%lld blocks of memory lost", (long long)(live - before));
}

/* Each allocation fails in turn: the volume stays sound and no memory is lost */
static void t_no_memory(void) {
    volume();
    int64_t start = allocs;
    CHECK(everything() == 0, "test: a call failed");
    int64_t total = allocs - start;
    for (int64_t k = 1; k <= total; k++) {
        free(disk);
        volume();
        int64_t before = live;
        fail_alloc_at = allocs + k;
        everything();
        fail_alloc_at = 0;
        CHECK(live == before, "allocation %lld failed: %lld blocks of memory lost", (long long)k, (long long)(live - before));
        remount();
        const char *w = sound();
        CHECK(!*w, "allocation %lld of %lld failed: %s", (long long)k, (long long)total, w);
    }
}

/* A clean unmount leaves the right counts on the disk, and reports a failure */
static void t_unmount(void) {
    volume();
    STORE("/a/f", 1, 20 * BS);
    CHECK(vfs_unmount("/") == VFS_OK, "unmount");
    CHECK(sb()->free_blocks == clear_bits(), "the free count on the disk is %llu, not %llu",
          (unsigned long long)sb()->free_blocks, (unsigned long long)clear_bits());
    CHECK(vfs_mount("/", &dev, "nxfs", 0) == VFS_OK, "mount again");
    HOLDS("/a/f", 1, 20 * BS, "after a clean unmount");
    writes_done = 0;
    fail_write_at = 1;
    CHECK(vfs_unmount("/") != VFS_OK, "a failed unmount reported success");
    fail_write_at = 0;
    CHECK(!path_exists("/a/f"), "still mounted");
}

static void t_read_only(void) {
    volume();
    STORE("/a/f", 1, 100);
    vfs_unmount("/");
    CHECK(vfs_mount("/", &dev, "nxfs", NXFS_MOUNT_RDONLY) == VFS_OK, "mount read-only");
    uint32_t before = writes_done;
    HOLDS("/a/f", 1, 100, "read-only");
    CHECK(put("/a/f", 1, 0, 10) == VFS_ERR_READ_ONLY && put("/a/g", 1, 0, 10) < 0 && resize("/a/f", 5) != VFS_OK &&
          vfs_unlink("/a/f") != VFS_OK && vfs_rename("/a/f", "/b/f") != VFS_OK, "a change was accepted");
    CHECK(writes_done == before, "the disk was written");
}

/* ============ Cases: random ============ */

static uint32_t rng_state;
static uint32_t rnd(uint32_t n) {
    rng_state ^= rng_state << 13; rng_state ^= rng_state >> 17; rng_state ^= rng_state << 5;
    return rng_state % n;
}

/* Random work on 14 files with names of all lengths, compared with a copy in
 * memory. The disk is nearly too small, so that running out happens too. */
#define FILES 14
#define FMAX (40 * BS)
static void t_random_work(void) {
    static uint8_t *want[FILES], got[FMAX + 1];
    static int64_t size[FILES];
    static int in_b[FILES];
    char path[FILES][300];
    int full = 0, pieces = 0;
    for (int seed = 1; seed <= 6; seed++) {
        rng_state = (uint32_t)seed * 7919;
        make_volume(seed % 2 ? 90 : 700, 40);
        remount();
        uint64_t empty = clear_bits();
        for (int i = 0; i < FILES; i++) {
            if (!want[i]) want[i] = malloc(FMAX);
            size[i] = -1;
            in_b[i] = i & 1;
        }
        for (int step = 0; step < 900; step++) {
            int i = (int)rnd(FILES);
            char name[256];
            int len = 1 + i * i + (i == 13 ? 85 : 0);           /* 1 to 255 */
            memset(name, 'a' + i, (size_t)len);
            name[len] = '\0';
            snprintf(path[i], sizeof(path[i]), "/%c/%s", in_b[i] ? 'b' : 'a', name);
            uint32_t what = rnd(100);
            if (what < 55) {
                uint64_t at = rnd(3) && size[i] > 0 ? (uint64_t)size[i] : rnd(FMAX);
                uint64_t n = 1 + rnd(rnd(2) ? 300 : 6 * BS);
                if (at >= FMAX) at = FMAX - 1;
                if (n > FMAX - at) n = FMAX - at;
                int64_t r = put(path[i], step, at, n);
                if (r == VFS_ERR_NO_SPACE) full++;
                if (r == VFS_ERR_FBIG) pieces++;
                CHECK(r > 0 || r == VFS_ERR_NO_SPACE || r == VFS_ERR_FBIG, "seed %d step %d: write gave %lld", seed, step, (long long)r);
                if (size[i] < 0 && path_exists(path[i])) size[i] = 0;
                if (r > 0) {
                    if ((int64_t)at > size[i]) memset(want[i] + size[i], 0, at - (uint64_t)size[i]);
                    for (int64_t k = 0; k < r; k++) want[i][at + (uint64_t)k] = pattern(step, at + (uint64_t)k);
                    if ((int64_t)at + r > size[i]) size[i] = (int64_t)at + r;
                }
            } else if (size[i] < 0) {
                CHECK(!path_exists(path[i]), "seed %d step %d: a deleted file is back", seed, step);
            } else if (what < 70) {
                int64_t to = rnd(4) ? rnd((uint32_t)size[i] + 1) : rnd(FMAX);
                CHECK(resize(path[i], (uint64_t)to) == VFS_OK, "seed %d step %d: resize", seed, step);
                if (to > size[i]) memset(want[i] + size[i], 0, (size_t)(to - size[i]));
                size[i] = to;
            } else if (what < 82) {
                CHECK(vfs_unlink(path[i]) == VFS_OK, "seed %d step %d: delete", seed, step);
                size[i] = -1;
            } else if (what < 90) {
                char to[300];
                snprintf(to, sizeof(to), "/%c/%s", in_b[i] ? 'a' : 'b', name);
                int rc = vfs_rename(path[i], to);
                CHECK(rc == VFS_OK || rc == VFS_ERR_NO_SPACE, "seed %d step %d: move gave %d", seed, step, rc);
                if (rc == VFS_OK) in_b[i] = !in_b[i];
            } else if (what < 93) {
                remount();
            } else {
                vfs_file_t *f = vfs_open(path[i], VFS_O_RDONLY);
                CHECK(f, "seed %d step %d: open", seed, step);
                int64_t n = 0, r;
                while ((r = vfs_read(f, got + n, 1 + rnd(3 * BS) < FMAX + 1 - n ? 1 + rnd(BS) : 1)) > 0 && n < FMAX) n += r;
                vfs_close(f);
                CHECK(n == size[i] && !memcmp(got, want[i], (size_t)n), "seed %d step %d: contents (%lld of %lld bytes)",
                      seed, step, (long long)n, (long long)size[i]);
            }
        }
        remount();
        CHECK(free_now() == clear_bits(), "free count");
        for (int i = 0; i < FILES; i++) {
            char name[256];
            int len = 1 + i * i + (i == 13 ? 85 : 0);
            memset(name, 'a' + i, (size_t)len);
            name[len] = '\0';
            snprintf(path[i], sizeof(path[i]), "/%c/%s", in_b[i] ? 'b' : 'a', name);
            vfs_file_t *f = vfs_open(path[i], VFS_O_RDONLY);
            CHECK(!f == (size[i] < 0), "seed %d: file %d is%s there", seed, i, f ? "" : " not");
            if (!f) continue;
            memset(got, 0, sizeof(got));
            CHECK(vfs_read(f, got, FMAX + 1) == size[i] && !memcmp(got, want[i], (size_t)size[i]), "seed %d: file %d at the end", seed, i);
            vfs_close(f);
            CHECK(vfs_unlink(path[i]) == VFS_OK, "seed %d: delete file %d", seed, i);
        }
        uint64_t dirs = ino(2)->blocks + ino(3)->blocks - 2;    /* a and b keep the blocks they grew by */
        CHECK(clear_bits() + dirs == empty, "seed %d: %lld blocks lost", seed, (long long)(empty - dirs - clear_bits()));
        free(disk);
    }
    CHECK(full > 0, "test: the disk never ran full (%d, %d)", full, pieces);
}

/* Any bytes may be on a disk: no crash, no endless loop, no access past its end */
static void t_damaged_disk(void) {
    make_volume(200, 64);
    remount();
    STORE("/a/f", 1, 9000);
    STORE("/a/g", 2, 100);
    CHECK(vfs_create("/b/d", VFS_DIRECTORY, 0755) == VFS_OK, "mkdir");
    STORE("/b/d/h", 3, 30000);
    /* A directory block full of records up to its very end */
    char p[256] = "/b/d/0";
    memset(p + 6, 'n', 199);
    for (int i = 0; i < 19; i++) {
        p[5] = (char)('A' + i);
        CHECK(vfs_create(p, VFS_FILE, 0644) == VFS_OK, "name %d", i);
    }
    uint8_t *image = malloc(disk_blocks * BS);
    memcpy(image, disk, disk_blocks * BS);
    uint64_t full = ino(inode_of("/b/d"))->extents[0].start_block;
    uint64_t table = sb()->inode_table_block, end = table + 5;  /* data starts there: root, a, b, files */
    uint64_t mounted = 0;
    rng_state = 4711;
    for (int round = 0; round < 3000; round++) {
        memcpy(disk, image, disk_blocks * BS);
        int n = 1 + (int)rnd(6);
        for (int i = 0; i < n; i++) {
            uint64_t block = rnd(10) == 0 ? 0 : rnd(3) ? table : end + rnd(12);
            uint64_t at = block * BS + (block == 0 ? rnd(240) : rnd(rnd(2) ? 200 : 2200));
            disk[at] = rnd(3) ? (uint8_t)rnd(256) : rnd(2) ? 0xFF : 0;
        }
        if (rnd(2)) {
            uint32_t at = 0, len, skip = rnd(24);               /* a length in one of its records */
            while (skip-- && (len = disk[full * BS + at + 8] + 256u * disk[full * BS + at + 9]) && at + len < BS) at += len;
            disk[full * BS + at + 8 + rnd(3)] = (uint8_t)rnd(256);
        }
        if (rnd(4)) sb()->checksum = crc(disk, SB_SUMMED);      /* get past the checksum */
        if (mount_now() != VFS_OK) continue;
        mounted++;
        vfs_dirent_t e[30];
        uint32_t got;
        static const char *dirs[] = { "/", "/a", "/b", "/b/d" };
        for (int d = 0; d < 4; d++) vfs_readdir(dirs[d], e, 30, &got);
        look("/a/f", 1, 9000);
        look("/b/d/h", 3, 30000);
        put("/a/f", 1, 9000, 20000);
        put("/b/new", 4, 0, 5000);
        resize("/b/d/h", 5000);
        vfs_rename("/a/g", "/b/a name that needs more room");
        for (int i = 0; i < 4; i++) {
            p[5] = (char)('a' + i);
            p[6 + rnd(190)] = 'x';
            vfs_create(p, VFS_FILE, 0644);
        }
        vfs_unlink("/a/f");
        vfs_unlink("/b/d/h");
        vfs_unlink("/b/d");
    }
    CHECK(mounted > 1000, "test: only %llu damaged volumes were mounted", (unsigned long long)mounted);
}

/* ============ Cases: encryption ============ */

static uint8_t key[32];
static void make_key(void) { for (int i = 0; i < 32; i++) key[i] = (uint8_t)(i * 37 + 11); }

static void t_enc_key(void) {
    make_key();
    new_disk(200);
    if (nxfs_format(&dev, 200, "x", 1, key) != 0) return;      /* refused: fine */
    int plain = 1;
    for (int i = 1; i < 32; i++)
        if ((sb()->encryption_key_hash[i] ^ key[i]) != (sb()->encryption_key_hash[0] ^ key[0])) plain = 0;
    CHECK(!plain, "the key can be read back from the superblock (each byte XOR 0x%02X)",
          sb()->encryption_key_hash[0] ^ key[0]);
}

/* The driver has no way to be given the key, so it must refuse the volume */
static void t_enc_mount(void) {
    make_volume(512, 64);
    sb()->encryption_mode = NXFS_ENCRYPT_AES256;
    sb()->checksum = crc(disk, SB_SUMMED);
    CHECK(mount_now() != VFS_OK, "an encrypted volume was mounted without its key");
}

/* ============ Runner ============ */

typedef struct { const char *name; void (*run)(void); const char *known; } case_t;
#define T(f) #f, t_##f
static const case_t cases[] = {
    { T(format), NULL },
    { T(format_refuses), NULL },
    { T(format_bitmap_edge), NULL },
    { T(format_write_error), NULL },
    { T(mount_refuses), NULL },
    { T(mount_damaged), NULL },
    { T(mount_version), NULL },
    { T(file), NULL },
    { T(overwrite), NULL },
    { T(small_writes), NULL },
    { T(handles), NULL },
    { T(resize), NULL },
    { T(gap), NULL },
    { T(48k), NULL },
    { T(large), NULL },
    { T(no_silent_loss), NULL },
    { T(two_names), NULL },
    { T(dots), NULL },
    { T(long_name), NULL },
    { T(many), NULL },
    { T(find_many), NULL },
    { T(mkdir), NULL },
    { T(delete), NULL },
    { T(after_delete), NULL },
    { T(delete_first), NULL },
    { T(move), NULL },
    { T(rename), NULL },
    { T(full_disk), NULL },
    { T(no_inodes), NULL },
    { T(read_error), NULL },
    { T(stack), NULL },
    { T(err_write), NULL },
    { T(err_append), NULL },
    { T(err_shorten), NULL },
    { T(err_delete), NULL },
    { T(err_mkdir), NULL },
    { T(err_rename), NULL },
    { T(err_move), NULL },
    { T(cut_write), NULL },
    { T(cut_append), NULL },
    { T(cut_shorten), NULL },
    { T(cut_delete), NULL },
    { T(cut_move),
      "a move between directories is two writes, and the format has no mark to end it at the next mount" },
    { T(cut_mkdir), NULL },
    { T(cache_write), NULL },
    { T(cache_append), NULL },
    { T(cache_delete), NULL },
    { T(cut_shorten_mid), NULL },
    { T(cut_gap), NULL },
    { T(cache_shorten_mid), NULL },
    { T(cache_gap), NULL },
    { T(err_shorten_mid), NULL },
    { T(err_gap), NULL },
    { T(cut_rename), NULL },
    { T(cut_grow_dir), NULL },
    { T(cache_shorten), NULL },
    { T(cache_rename), NULL },
    { T(cache_mkdir), NULL },
    { T(300_files), NULL },
    { T(reuse_space), NULL },
    { T(side_by_side), NULL },
    { T(too_many_pieces), NULL },
    { T(move_dir), NULL },
    { T(attributes), NULL },
    { T(memory), NULL },
    { T(no_memory), NULL },
    { T(unmount), NULL },
    { T(read_only), NULL },
    { T(random_work), NULL },
    { T(damaged_disk), NULL },
    { T(enc_key), NULL },
    { T(enc_mount), NULL },
};
#define CASES (sizeof(cases) / sizeof(cases[0]))

typedef struct { pid_t pid; int fd; } job_t;

static job_t start(const case_t *c) {
    int p[2];
    job_t j = { -1, -1 };
    if (pipe(p) != 0) return j;
    fflush(NULL);
    j.pid = fork();
    if (j.pid == 0) {
        close(p[0]);
        out_fd = p[1];
        struct rlimit cpu = { CPU_SECONDS, CPU_SECONDS + 1 }, core = { 0, 0 };
        setrlimit(RLIMIT_CPU, &cpu);
        setrlimit(RLIMIT_CORE, &core);
        if (!verbose && !freopen("/dev/null", "w", stderr)) _exit(3);
        c->run();
        CHECK(out_of_range == 0, "%llu accesses past the end of the disk", (unsigned long long)out_of_range);
        _exit(0);
    }
    close(p[1]);
    j.fd = p[0];
    return j;
}

/* 1 = passed; otherwise @why says what happened */
static int finish(job_t j, char *why, size_t cap) {
    size_t n = 0;
    ssize_t r;
    int st = 0;
    if (j.pid < 0) { snprintf(why, cap, "test: cannot start a process"); return 0; }
    while (n < cap - 1 && (r = read(j.fd, why + n, cap - 1 - n)) > 0) n += (size_t)r;
    why[n] = '\0';
    close(j.fd);
    if (waitpid(j.pid, &st, 0) != j.pid) { snprintf(why, cap, "test: waitpid failed"); return 0; }
    if (WIFEXITED(st) && WEXITSTATUS(st) == 0) return 1;
    if (n == 0) {
        if (WIFSIGNALED(st) && WTERMSIG(st) == SIGXCPU) snprintf(why, cap, "endless loop (%d s of CPU time)", CPU_SECONDS);
        else snprintf(why, cap, "crash or memory error (status 0x%x; run with -v)", (unsigned)st);
    }
    return 0;
}

int main(int argc, char **argv) {
    const char *only = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v")) verbose = 1;
        else only = argv[i];
    }
    int passed = 0, known = 0, failed = 0;
    job_t jobs[CASES];
    for (size_t i = 0; i < CASES; i++)
        if (!only || !strcmp(only, cases[i].name)) jobs[i] = start(&cases[i]);
    for (size_t i = 0; i < CASES; i++) {
        if (only && strcmp(only, cases[i].name)) continue;
        char why[500];
        if (finish(jobs[i], why, sizeof(why))) {
            if (cases[i].known) {
                failed++;
                printf("[NXFS] FAIL  %s passes now: remove its known-bug text (%s)\n", cases[i].name, cases[i].known);
            } else {
                passed++;
                printf("[NXFS] pass  %s\n", cases[i].name);
            }
        } else if (cases[i].known) {
            known++;
            printf("[NXFS] KNOWN BUG  %s: %s\n                  %s\n", cases[i].name, cases[i].known, why);
        } else {
            failed++;
            printf("[NXFS] FAIL  %s: %s\n", cases[i].name, why);
        }
    }
    if (passed + known + failed == 0) { printf("[NXFS] no case has that name\n"); return 2; }
    printf("[NXFS] %d passed, %d known bugs, %d failed\nRESULT: %s\n", passed, known, failed, failed ? "FAIL" : "PASS");
    return failed ? 1 : 0;
}
