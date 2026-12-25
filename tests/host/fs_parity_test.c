/*
 * Host test: the same file calls on FAT32 and on NXFS give the same answers,
 * and System Integrity Protection holds on both, whichever way a path is
 * spelled. The real vfs.c, sip.c, fat.c and nxfs.c run on disks in memory.
 *
 * Where the two file systems differ on purpose, the test says so and checks
 * both answers, so that neither changes unnoticed.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/nxfs.h"

/* The simulated FAT disk brings a SIP that allows everything; here the real
 * one is compiled in below */
#define sip_check_path unused_sip_check_path
#include "powercut_disk.h"
#undef sip_check_path

#include "../../kernel/src/fs/sip.c"

static process_t g_proc;
static process_t *g_current;
process_t *process_current(void) { return g_current; }
int get_current_pid(void) { return 7; }
uint64_t pit_get_ticks(void) { return 0; }
int boot_guard_get_mode(void) { return 0; }

enum { AS_KERNEL, AS_SYSTEM, AS_USER };
static void as(int who) {
    memset(&g_proc, 0, sizeof(g_proc));
    g_proc.flags = PROC_FLAG_USER | (who == AS_SYSTEM ? PROC_FLAG_SYSTEM : 0);
    g_current = who == AS_KERNEL ? NULL : &g_proc;
}

/* ============ NXFS disk ============ */

#define NX_BLOCKS 4096u
static uint8_t (*nx_disk)[NXFS_BLOCK_SIZE];
static int nx_read(void *d, uint64_t b, void *buf) { (void)d; if (b >= NX_BLOCKS) return -1; memcpy(buf, nx_disk[b], NXFS_BLOCK_SIZE); return 0; }
static int nx_write(void *d, uint64_t b, const void *buf) { (void)d; if (b >= NX_BLOCKS) return -1; memcpy(nx_disk[b], buf, NXFS_BLOCK_SIZE); return 0; }
static uint64_t nx_count(void *d) { (void)d; return NX_BLOCKS; }
static nxfs_block_ops_t nx_ops = { nx_read, nx_write, nx_count, NULL, NULL };

static int nxfs;                        /* which one is mounted */
static const char *fs_name(void) { return nxfs ? "NXFS" : "FAT32"; }

#define SAME(what, want) do { int got_ = (what); CHECK(got_ == (want), "%s: %s is %d, not %d", fs_name(), #what, got_, (want)); } while (0)

static int touch(const char *path) { return vfs_create(path, VFS_FILE, 0644); }
static int mkdir_(const char *path) { return vfs_create(path, VFS_DIRECTORY, 0755); }
static int there(const char *path) { vfs_node_t n; return vfs_stat(path, &n) == VFS_OK; }

static int can_open(const char *path, uint32_t mode) {
    int err;
    vfs_file_t *f = vfs_open_ex(path, mode, &err);
    if (f) vfs_close(f);
    return f ? VFS_OK : err;
}

/* ============ Tests ============ */

static void test_calls(void) {
    as(AS_USER);
    SAME(mkdir_("/Users/a"), VFS_OK);
    SAME(mkdir_("/Users/a"), VFS_ERR_EXIST);
    SAME(touch("/Users/a/f.txt"), VFS_OK);
    SAME(touch("/Users/a/f.txt"), VFS_ERR_EXIST);
    SAME(can_open("/Users/a/f.txt", VFS_O_WRONLY | VFS_O_CREATE | VFS_O_EXCL), VFS_ERR_EXIST);
    SAME(can_open("/Users/a/none", VFS_O_RDONLY), VFS_ERR_NOT_FOUND);
    SAME(can_open("/Users/a", VFS_O_WRONLY), VFS_ERR_IS_DIR);
    SAME(touch("/Users/none/f"), VFS_ERR_NOT_FOUND);
    SAME(touch("/Users/a/f.txt/x"), VFS_ERR_NOT_DIR);
    SAME(vfs_unlink("/Users/a"), VFS_ERR_NOT_EMPTY);
    SAME(vfs_unlink("/Users/a/none"), VFS_ERR_NOT_FOUND);

    /* A rename never replaces */
    SAME(touch("/Users/a/g.txt"), VFS_OK);
    SAME(vfs_rename("/Users/a/f.txt", "/Users/a/g.txt"), VFS_ERR_EXIST);
    SAME(vfs_rename("/Users/a/none", "/Users/a/h.txt"), VFS_ERR_NOT_FOUND);
    SAME(vfs_rename("/Users/a", "/Users/a/b"), VFS_ERR_INVALID);
    SAME(vfs_rename("/Users/a/g.txt", "/Users/h"), VFS_OK);
    SAME(vfs_unlink("/Users/h"), VFS_OK);

    /* Only the letter case changes (Notes does this when a title changes) */
    SAME(vfs_rename("/Users/a/f.txt", "/Users/a/F.txt"), VFS_OK);
    SAME(there("/Users/a/F.txt"), 1);
    SAME(vfs_rename("/Users/a/F.txt", "/Users/a/f.txt"), VFS_OK);

    /* A name that no path could reach, or that forges log lines */
    SAME(mkdir_("/Users/a/x/"), VFS_ERR_INVALID);
    SAME(vfs_rename("/Users/a/f.txt", "/Users/a/f/"), VFS_ERR_INVALID);
    SAME(touch("/Users/a/x\ny"), VFS_ERR_INVALID);
    SAME(vfs_rename("/Users/a/f.txt", "/Users/a/x\x7f"), VFS_ERR_INVALID);
    SAME(touch("/Users/a/.."), VFS_ERR_INVALID);

    /* . and .. are listed in folders and can be walked */
    SAME(there("/Users/a/../a/./f.txt"), 1);

    /* An open file is neither deleted nor moved */
    vfs_file_t *f = vfs_open("/Users/a/f.txt", VFS_O_RDWR);
    CHECK(f != NULL, "%s: open", fs_name());
    SAME(vfs_unlink("/Users/a/f.txt"), VFS_ERR_BUSY);
    SAME(vfs_rename("/Users/a/f.txt", "/Users/a/z"), VFS_ERR_BUSY);
    if (f) vfs_close(f);

    /* Erase and Start Over writes out the volume through its top folder */
    f = vfs_open("/", VFS_O_RDONLY);
    CHECK(f && vfs_sync_node(f->node) == VFS_OK, "%s: open and sync /", fs_name());
    if (f) vfs_close(f);
    CHECK(there("/Users"), "%s: / still works after it was closed", fs_name());

    vfs_statfs_t s;
    SAME(vfs_statfs("/", &s), VFS_OK);
    CHECK(s.free_blocks > 0 && s.free_blocks < s.total_blocks && s.block_size && !s.read_only, "%s: free space", fs_name());
}

/* Letter case does not matter, and a name stays as it was typed (owner, 2026-12-25) */
static void test_case(void) {
    as(AS_USER);
    SAME(touch("/Users/Case.txt"), VFS_OK);
    SAME(there("/Users/case.TXT"), 1);
    SAME(there("/USERS/CASE.TXT"), 1);
    SAME(touch("/Users/case.TXT"), VFS_ERR_EXIST);
    SAME(mkdir_("/Users/CASE.txt"), VFS_ERR_EXIST);
    SAME(vfs_rename("/Users/Case.txt", "/Users/Case.txt"), VFS_OK);
    SAME(vfs_rename("/users/case.txt", "/Users/cAsE.txt"), VFS_OK);
    vfs_dirent_t e[32];
    uint32_t n = 0, found = 0;
    SAME(vfs_readdir("/Users", e, 32, &n), VFS_OK);
    for (uint32_t i = 0; i < n; i++) found += strcmp(e[i].name, "cAsE.txt") == 0;
    SAME((int)found, 1);
    SAME(vfs_unlink("/Users/CASE.TXT"), VFS_OK);
    SAME(there("/Users/cAsE.txt"), 0);
}

/* Names FAT has no room for */
static void test_names(void) {
    static const char *const only_nxfs[] = { "/Users/a:b", "/Users/a?b", "/Users/end.", "/Users/caf\xC3\xA9" };
    as(AS_USER);
    for (unsigned i = 0; i < 4; i++) SAME(touch(only_nxfs[i]), nxfs ? VFS_OK : VFS_ERR_INVALID);
}

/* Other ways to write a protected place. A program must not get in by any */
static void test_sip(void) {
    static const char *const doors[] = {
        "/Applications", "/APPLICATIONS", "/applications", "//Applications", "/./Applications",
        "/Users/../Applications", "/Users/Shared/../../Applications", "/APPLIC~1", "/applic~1",
        "/Users/../APPLIC~1", "/Applications.", "/Applications ", "/Applications/../Applications",
    };
    for (unsigned i = 0; i < sizeof(doors) / sizeof(doors[0]); i++) {
        char p[128];
        as(AS_USER);
        snprintf(p, sizeof(p), "%s/Evil.app", doors[i]);
        CHECK(mkdir_(p) != VFS_OK, "%s: a program made %s", fs_name(), p);
        snprintf(p, sizeof(p), "%s/Good.app/app", doors[i]);
        CHECK(can_open(p, VFS_O_WRONLY) != VFS_OK, "%s: a program opened %s for writing", fs_name(), p);
        CHECK(vfs_unlink(p) != VFS_OK, "%s: a program deleted %s", fs_name(), p);
        CHECK(vfs_rename(p, "/Users/Shared/taken") != VFS_OK, "%s: a program moved %s", fs_name(), p);
        as(AS_KERNEL);
        CHECK(there("/Applications/Good.app/app"), "%s: the app is gone after %s", fs_name(), doors[i]);
    }
    /* The account store cannot be read, or listed */
    static const char *const secrets[] = {
        "/System/Security/accounts-backup.nlc", "/SYSTEM/SECURITY/ACCOUN~1.NLC", "/system/security/accounts-backup.nlc",
        "/Users/../System/Security/accounts-backup.nlc", "/System/./Security//accounts-backup.nlc",
    };
    as(AS_USER);
    for (unsigned i = 0; i < 5; i++) {
        CHECK(can_open(secrets[i], VFS_O_RDONLY) != VFS_OK, "%s: a program read %s", fs_name(), secrets[i]);
    }
    vfs_dirent_t e[8];
    uint32_t n;
    SAME(vfs_readdir("/system/SECURITY", e, 8, &n), VFS_ERR_PERM);
    as(AS_SYSTEM);
    SAME(can_open("/System/Security/accounts-backup.nlc", VFS_O_RDONLY), VFS_OK);
}

static void fill(void) {
    as(AS_KERNEL);
    static const char *const dirs[] = {
        "/System", "/System/Security", "/Applications", "/Applications/Good.app", "/Users", "/Users/Shared",
    };
    for (unsigned i = 0; i < 6; i++) SAME(mkdir_(dirs[i]), VFS_OK);
    SAME(touch("/Applications/Good.app/app"), VFS_OK);
    SAME(touch("/System/Security/accounts-backup.nlc"), VFS_OK);
}

static void all(void) {
    fill();
    test_calls();
    test_case();
    test_names();
    test_sip();
}

int main(int argc, char **argv) {
    (void)argv;
    verbose = argc > 1;
    arena = malloc(ARENA_SIZE);
    disk = calloc(SECTORS_MAX, UNIT);
    saved = calloc(SECTORS_MAX, UNIT);
    is_dirty = calloc(SECTORS_MAX, 1);
    nx_disk = calloc(NX_BLOCKS, NXFS_BLOCK_SIZE);
    if (!arena || !disk || !saved || !is_dirty || !nx_disk) { printf("RESULT: FAIL (no memory)\n"); return 1; }
    sip_init();

    make_volume(1);
    boot();
    all();
    CHECK(volume_sound(), "FAT32: the volume is damaged");
    vfs_unmount("/");

    nxfs = 1;
    nxfs_init();
    nxfs_set_block_ops(&nx_ops);
    CHECK(nxfs_format(nx_disk, NX_BLOCKS, "TEST", 0, NULL) == 0, "format");
    CHECK(vfs_mount("/", nx_disk, "nxfs", 0) == VFS_OK, "mount");
    all();

    printf("%d checks, %d failed\nRESULT: %s\n", checks, failures, failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
