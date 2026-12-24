/*
 * NeolyxOS Installer - putting the running system on another disk.
 * See core/install_core.h.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include "core/install_core.h"
#include "drivers/ahci.h"
#include "fs/nxfs.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "security/random.h"
#include "storage/ahci_block.h"
#include "storage/boot_volume.h"
#include "storage/gpt_write.h"
#include "storage/write_guard.h"

extern void serial_puts(const char *s);
extern int fat_format(void *device, uint64_t total_sectors, const char *volume_label);

#define EFI_MOUNT       "/.install-efi"
#define SYSTEM_MOUNT    "/.install"
#define LOADER          "/EFI/BOOT/BOOTX64.EFI"
#define LOADER_WAITING  "/EFI/BOOT/BOOTX64.NEW"     /* its name until the end */
#define MARKER          "/EFI/BOOT/instald.mrk"
#define BOOT_LOG        "/EFI/NEOLYX/boot.log"
#define BOOT_LOG_BYTES  65536u                      /* core/boot_logfile.h */
#define MARKER_TEXT     "NeolyxOS Installed\n"

#define MAX_ITEMS       2048u
#define LIST_MAX        512u                        /* entries of one folder */
#define CHUNK           65536u                      /* also holds the boot log */
#define UNIT            4096u                       /* cluster and block size */

static const char NO_MEMORY[] = "There is not enough memory to install NeolyxOS.";
static const char NOT_READABLE[] = "The system files on the install disk cannot be read.";
static const char NOT_WRITABLE[] = "The new disk could not be written. It may be damaged.";
static const char NOT_THE_SAME[] = "The new disk did not give back what was written to it. It may be damaged.";
static const char INVALID[] = "The installer was not started correctly.";

/*
 * What an installed system consists of. A list of what is copied, not of what
 * is left out: a folder nobody thought of may hold something personal.
 * System Integrity Protection keeps programs from changing any of the copied
 * folders, so they hold what the image was built with.
 */
static const struct { const char *path; uint8_t copy, efi; } PLACES[] = {
    { "/System",            0, 0 }, { "/System/Fonts",      1, 0 }, { "/System/Library",    1, 0 },
    { "/apps",              1, 0 },
    { "/Applications",      0, 0 }, { "/Library",           0, 0 }, { "/Library/Logs",      0, 0 },
    { "/Users",             0, 0 }, { "/Users/Shared",      0, 0 }, { "/tmp",               0, 0 },
    { "/EFI",               0, 0 },                 /* where the EFI partition shows */
    { "/EFI",               0, 1 }, { "/EFI/BOOT",          0, 1 }, { "/EFI/NEOLYX",        0, 1 },
};
static const char *const EFI_FILES[] = { "/EFI/BOOT/kernel.bin", "/EFI/BOOT/desktop.elf", LOADER };

/* ============ Small helpers ============ */

static int equal(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

/* a + b. 0, or -1 when it does not fit. */
static int join(char *out, uint32_t size, const char *a, const char *b) {
    uint32_t n = 0;
    for (int k = 0; k < 2; k++)
        for (const char *s = k ? b : a; *s; s++) {
            if (n + 1 >= size) return -1;
            out[n++] = *s;
        }
    out[n] = '\0';
    return 0;
}

static void say(const char *what, const char *path) {
    serial_puts("[INSTALL] ");
    serial_puts(what);
    serial_puts(path);
    serial_puts("\n");
}

static uint64_t whole_units(uint64_t bytes) {
    return bytes / UNIT * UNIT + (bytes % UNIT ? UNIT : 0);
}

/* ============ Disks ============ */

static uint64_t system_first(void) {
    uint64_t at = NEOLYX_ESP_FIRST_LBA + NEOLYX_ESP_SECTORS;
    return (at + NEOLYX_PART_ALIGN - 1) / NEOLYX_PART_ALIGN * NEOLYX_PART_ALIGN;
}

static int identify(int port, install_disk_t *out) {
    ahci_drive_t drive = { 0 };
    if (ahci_identify(port, &drive) != AHCI_OK || drive.sectors == 0) return -1;
    drive.model[sizeof(drive.model) - 1] = drive.serial[sizeof(drive.serial) - 1] = '\0';
    out->port = port;
    out->sectors = drive.sectors;
    (void)join(out->model, sizeof(out->model), drive.model, "");
    (void)join(out->serial, sizeof(out->serial), drive.serial, "");
    return 0;
}

int install_find_disks(install_disk_t *disks, int max) {
    if (!disks || max <= 0) return 0;
    ahci_drive_t *drives = kzalloc(AHCI_MAX_PORTS * sizeof(*drives));
    if (!drives) return 0;
    int found = ahci_probe_drives(drives, AHCI_MAX_PORTS), count = 0;
    /* Asked again one by one: the probe also reports drives that failed */
    for (int i = 0; i < found && count < max; i++)
        if (identify(drives[i].port, &disks[count]) == 0) count++;
    kfree(drives);
    return count;
}

const char *install_refusal(const install_disk_t *d) {
    if (!d || d->port < 0 || d->port >= AHCI_MAX_PORTS) return INVALID;
    int running = boot_volume_port();
    if (running < 0) return "The install disk cannot be read.";
    if (d->port == running) return "NeolyxOS is running from this disk.";
    if (d->sectors < INSTALL_MIN_BYTES / GPT_SECTOR_SIZE) return "This disk is too small. NeolyxOS needs 16 GB.";
    if (storage_write_guard_active()) return "This computer was started without permission to write to disks.";
    return 0;
}

/* ============ Plan ============ */

static const char *plan_add(install_plan_t *p, const char *path, uint64_t size, int dir, int efi) {
    if (p->count >= MAX_ITEMS) return "The system has more files than the installer can copy.";
    install_item_t *it = &p->items[p->count];
    if (join(it->path, sizeof(it->path), path, "") != 0) return NOT_READABLE;
    it->size = size;
    it->dir = (uint8_t)dir;
    it->efi = (uint8_t)efi;
    p->count++;
    *(efi ? &p->efi_bytes : &p->system_bytes) += dir ? UNIT : whole_units(size);
    return 0;
}

/* The contents of a folder; the folders found are listed when their turn comes */
static const char *plan_folder(install_plan_t *p, const char *path, vfs_dirent_t *list) {
    uint32_t n = 0;
    if (vfs_readdir(path, list, LIST_MAX, &n) != VFS_OK) { say("ERROR: cannot list ", path); return NOT_READABLE; }
    if (n >= LIST_MAX) { say("ERROR: too many files in ", path); return "The system has more files than the installer can copy."; }
    for (uint32_t i = 0; i < n; i++) {
        char child[INSTALL_PATH_MAX], dir[INSTALL_PATH_MAX];
        list[i].name[VFS_NAME_MAX] = '\0';
        if (!list[i].name[0] || equal(list[i].name, ".") || equal(list[i].name, "..")) continue;
        if (join(dir, sizeof(dir), path, "/") != 0 || join(child, sizeof(child), dir, list[i].name) != 0 ||
            (list[i].type != VFS_DIRECTORY && list[i].type != VFS_FILE)) {
            say("ERROR: cannot copy something in ", path);
            return NOT_READABLE;
        }
        const char *why = plan_add(p, child, list[i].size, list[i].type == VFS_DIRECTORY, 0);
        if (why) return why;
    }
    return 0;
}

const char *install_plan_make(install_plan_t *p) {
    if (!p) return INVALID;
    *p = (install_plan_t){ 0 };
    p->items = kzalloc(MAX_ITEMS * sizeof(*p->items));
    vfs_dirent_t *list = kzalloc(LIST_MAX * sizeof(*list));
    const char *why = p->items && list ? 0 : NO_MEMORY;
    for (uint32_t i = 0; !why && i < sizeof(PLACES) / sizeof(PLACES[0]); i++) {
        uint32_t at = p->count;
        why = plan_add(p, PLACES[i].path, 0, 1, PLACES[i].efi);
        if (!PLACES[i].copy) continue;
        for (; !why && at < p->count; at++)
            if (p->items[at].dir) why = plan_folder(p, p->items[at].path, list);
    }
    /* The loader is the last one, and install_run() relies on that */
    for (uint32_t i = 0; !why && i < sizeof(EFI_FILES) / sizeof(EFI_FILES[0]); i++) {
        vfs_node_t node;
        if (vfs_stat(EFI_FILES[i], &node) != VFS_OK || node.type != VFS_FILE || node.size == 0) {
            say("ERROR: missing on the install disk: ", EFI_FILES[i]);
            why = "The install disk is not complete.";
        } else why = plan_add(p, EFI_FILES[i], node.size, 0, 1);
    }
    kfree(list);
    return why;
}

void install_plan_free(install_plan_t *p) {
    if (!p) return;
    if (p->items) kfree(p->items);
    *p = (install_plan_t){ 0 };
}

/* ============ The new disk ============ */

typedef struct {
    install_disk_t disk;
    ahci_block_dev_t *efi, *system;
    int efi_mounted, system_mounted;
    uint8_t *a, *b;                     /* CHUNK bytes each */
    install_progress_fn progress;
    void *ctx;
    const char *what;
    uint64_t done, total;
} job_t;

/* Formatting is the first five percent, copying and checking the rest */
static void step(job_t *j, const char *what, uint64_t bytes) {
    j->what = what ? what : j->what;
    j->done += bytes;
    if (j->done > j->total) j->done = j->total;
    if (what) say(what, "");
    if (j->progress) j->progress(j->ctx, j->what, j->total ? (int)(5 + j->done * 94 / j->total) : 0);
}

/* The only raw access; everything else goes through a partition of this disk */
static int on_disk(const job_t *j, uint64_t lba, uint32_t n) {
    return n && lba < j->disk.sectors && n <= j->disk.sectors - lba;
}
static int disk_read(void *ctx, uint64_t lba, uint32_t n, void *buf) {
    job_t *j = ctx;
    return on_disk(j, lba, n) ? ahci_read(j->disk.port, lba, n, buf) : -1;
}
static int disk_write(void *ctx, uint64_t lba, uint32_t n, const void *buf) {
    job_t *j = ctx;
    return on_disk(j, lba, n) ? ahci_write(j->disk.port, lba, n, buf) : -1;
}
static int disk_flush(void *ctx) {
    return ahci_flush(((job_t *)ctx)->disk.port);
}

static const char *make_volumes(job_t *j, int *erased) {
    static const uint8_t efi_type[] = GPT_TYPE_EFI_SYSTEM_BYTES, system_type[] = GPT_TYPE_NEOLYX_SYSTEM_BYTES;
    gpt_disk_t raw = { disk_read, disk_write, disk_flush, j };
    gpt_new_partition_t part[2] = {
        { .first_lba = NEOLYX_ESP_FIRST_LBA, .last_lba = NEOLYX_ESP_FIRST_LBA + NEOLYX_ESP_SECTORS - 1, .name = "EFI System" },
        { .first_lba = system_first(), .last_lba = gpt_last_usable(j->disk.sectors), .name = "NeolyxOS" },
    };
    uint8_t guid[3][GPT_GUID_SIZE];
    if (random_get_bytes_wait(guid, sizeof(guid)) != 0) {
        return "This computer could not make the random numbers a new disk needs. Try again.";
    }
    for (int i = 0; i < 3; i++) gpt_make_guid(guid[i]);
    for (uint32_t i = 0; i < GPT_GUID_SIZE; i++) {
        part[0].type[i] = efi_type[i];
        part[1].type[i] = system_type[i];
        part[0].guid[i] = guid[0][i];
        part[1].guid[i] = guid[1][i];
    }
    _Static_assert(GPT_WORK_BYTES <= CHUNK, "the buffer holds both tables");

    j->efi = ahci_block_open_partition(j->disk.port, part[0].first_lba, NEOLYX_ESP_SECTORS);
    j->system = ahci_block_open_partition(j->disk.port, part[1].first_lba, part[1].last_lba - part[1].first_lba + 1);
    if (!j->efi || !j->system) return "The new disk cannot be used.";

    /* From here on the old contents are gone. No table and no volume first,
     * so that an earlier system on this disk cannot start half erased. The
     * table comes back only when both volumes are empty. */
    *erased = 1;
    if (gpt_wipe(&raw, j->disk.sectors, j->a) != GPT_OK) return NOT_WRITABLE;
    if (fat_format(j->efi, NEOLYX_ESP_SECTORS, "NEOLYXOS") != 0) return NOT_WRITABLE;
    if (nxfs_format(j->system, j->system->block_count, "NeolyxOS", 0, 0) != 0) return NOT_WRITABLE;
    if (disk_flush(j) != 0) return NOT_WRITABLE;
    if (gpt_write(&raw, j->disk.sectors, guid[2], part, 2, j->a) != GPT_OK) return NOT_WRITABLE;

    /* Read it the way the kernel will at the next start */
    gpt_table_t *t = kzalloc(sizeof(*t));
    if (!t) return NO_MEMORY;
    int good = gpt_read(disk_read, j, j->disk.sectors, t) == GPT_OK && !t->from_backup && t->count == 2 &&
               gpt_find(t, part[0].guid) && gpt_find(t, part[1].guid);
    kfree(t);
    return good ? 0 : NOT_THE_SAME;
}

static const char *mount_new(job_t *j) {
    if (vfs_mount(EFI_MOUNT, j->efi, "fat32", 0) != VFS_OK) return NOT_THE_SAME;
    j->efi_mounted = 1;
    if (vfs_mount(SYSTEM_MOUNT, j->system, "nxfs", 0) != VFS_OK) return NOT_THE_SAME;
    j->system_mounted = 1;
    return 0;
}

/* Everything on the media, the drive's own cache included? */
static int sync_one(const char *path) {
    vfs_node_t *root = vfs_resolve(path);
    int rc = root ? vfs_sync_node(root) : VFS_ERR_IO;
    vfs_node_put(root);
    return rc;
}

static const char *unmount_new(job_t *j) {
    const char *why = 0;
    if (j->efi_mounted && sync_one(EFI_MOUNT) != VFS_OK) why = NOT_WRITABLE;
    if (j->system_mounted && sync_one(SYSTEM_MOUNT) != VFS_OK) why = NOT_WRITABLE;
    if (j->efi_mounted && vfs_unmount(EFI_MOUNT) != VFS_OK) why = NOT_WRITABLE;
    if (j->system_mounted && vfs_unmount(SYSTEM_MOUNT) != VFS_OK) why = NOT_WRITABLE;
    j->efi_mounted = j->system_mounted = 0;
    return why;
}

/* ============ Copying ============ */

/* Where an item goes; the loader waits under another name */
static int target_path(const install_item_t *it, int final, char out[INSTALL_PATH_MAX + 16]) {
    const char *path = !final && it->efi && equal(it->path, LOADER) ? LOADER_WAITING : it->path;
    return join(out, INSTALL_PATH_MAX + 16, it->efi ? EFI_MOUNT : SYSTEM_MOUNT, path);
}

static int read_full(vfs_file_t *f, uint8_t *buf, uint64_t n) {
    for (uint64_t at = 0; at < n; ) {
        int64_t r = vfs_read(f, buf + at, n - at);
        if (r <= 0 || (uint64_t)r > n - at) return -1;
        at += (uint64_t)r;
    }
    return 0;
}

/* A short write means that the disk refused something. Trying again might work,
 * but a new disk that does so is not one to install on. */
static int write_full(vfs_file_t *f, const uint8_t *buf, uint64_t n) {
    return vfs_write(f, buf, n) == (int64_t)n ? 0 : -1;
}

/* One file from the install disk to @to, or with @check the comparison of the
 * two. With @data that is the content, and no file is read. */
static const char *one_file(job_t *j, const char *from, const uint8_t *data, uint64_t size, const char *to, int check) {
    vfs_file_t *in = data ? 0 : vfs_open(from, VFS_O_RDONLY);
    if (!data && !in) { say("ERROR: cannot open ", from); return NOT_READABLE; }
    vfs_file_t *out = vfs_open(to, check ? VFS_O_RDONLY : VFS_O_WRONLY | VFS_O_CREATE | VFS_O_EXCL);
    const char *why = out ? 0 : check ? NOT_THE_SAME : NOT_WRITABLE;

    /* A file that is not as long as it was when it was listed was changed */
    if (!why && in && in->node->size != size) why = NOT_READABLE;
    if (!why && check && out->node->size != size) why = NOT_THE_SAME;
    for (uint64_t at = 0; !why && at < size; ) {
        uint32_t n = size - at < CHUNK ? (uint32_t)(size - at) : CHUNK;
        const uint8_t *part = data ? data + at : j->a;
        if (in && read_full(in, j->a, n) != 0) why = NOT_READABLE;
        else if (!check && write_full(out, part, n) != 0) why = NOT_WRITABLE;
        else if (check) {
            if (read_full(out, j->b, n) != 0) why = NOT_THE_SAME;
            for (uint32_t i = 0; !why && i < n; i++) if (part[i] != j->b[i]) why = NOT_THE_SAME;
        }
        at += n;
        step(j, 0, n);
    }
    if (out && vfs_close(out) != VFS_OK && !why) why = NOT_WRITABLE;
    if (in) (void)vfs_close(in);
    if (why) say(check ? "ERROR: check failed: " : "ERROR: copying failed: ", from);
    return why;
}

/* Files that are made and not copied */
static const char *own_files(job_t *j, int check) {
    static const char text[] = MARKER_TEXT;
    const char *why = one_file(j, MARKER, (const uint8_t *)text, sizeof(text) - 1, EFI_MOUNT MARKER, check);
    if (why) return why;
    /* The kernel overwrites this file in place and never makes it */
    _Static_assert(BOOT_LOG_BYTES <= CHUNK, "the boot log fits in the buffer");
    for (uint32_t i = 0; i < BOOT_LOG_BYTES; i++) j->a[i] = i == BOOT_LOG_BYTES - 1 ? '\n' : ' ';
    return one_file(j, BOOT_LOG, j->a, BOOT_LOG_BYTES, EFI_MOUNT BOOT_LOG, check);
}

static const char *copy_all(job_t *j, const install_plan_t *p) {
    char to[INSTALL_PATH_MAX + 16];
    int own = 0;
    for (uint32_t i = 0; i < p->count; i++) {
        const install_item_t *it = &p->items[i];
        const char *why = 0;
        if (target_path(it, 0, to) != 0) return NOT_READABLE;
        if (it->dir) {
            if (vfs_create(to, VFS_DIRECTORY, 0755) != VFS_OK) {
                say("ERROR: cannot make the folder ", it->path);
                return NOT_WRITABLE;
            }
            continue;
        }
        if (it->efi && !own) { own = 1; why = own_files(j, 0); }    /* their folders exist now */
        if (!why) why = one_file(j, it->path, 0, it->size, to, 0);
        if (why) return why;
    }
    return 0;
}

static const char *check_all(job_t *j, const install_plan_t *p) {
    char to[INSTALL_PATH_MAX + 16];
    for (uint32_t i = 0; i < p->count; i++) {
        const install_item_t *it = &p->items[i];
        if (target_path(it, 0, to) != 0) return NOT_READABLE;
        if (it->dir) {
            vfs_node_t node;
            if (vfs_stat(to, &node) != VFS_OK || node.type != VFS_DIRECTORY) {
                say("ERROR: check failed: ", it->path);
                return NOT_THE_SAME;
            }
            continue;
        }
        const char *why = one_file(j, it->path, 0, it->size, to, 1);
        if (why) return why;
    }
    return own_files(j, 1);
}

/* ============ Installing ============ */

static const char *plan_fits(const install_plan_t *p, const install_disk_t *d) {
    if (!p || !p->items || p->count == 0 || p->count > MAX_ITEMS) return INVALID;
    const install_item_t *last = &p->items[p->count - 1];
    if (last->dir || !last->efi || !equal(last->path, LOADER)) return INVALID;
    /* A tenth for the tables of a volume, and as much again to work in */
    uint64_t efi = NEOLYX_ESP_SECTORS * GPT_SECTOR_SIZE;
    uint64_t system = (gpt_last_usable(d->sectors) + 1 - system_first()) * GPT_SECTOR_SIZE;
    if (p->efi_bytes > efi / 10 * 8 || p->system_bytes > system / 10 * 8) return "NeolyxOS does not fit on this disk.";
    return 0;
}

static const char *run(job_t *j, const install_plan_t *p, int *erased) {
    const install_item_t *loader = &p->items[p->count - 1];
    char to[INSTALL_PATH_MAX + 16];
    if (target_path(loader, 1, to) != 0) return INVALID;

    if (j->progress) j->progress(j->ctx, "Preparing the disk", 0);
    say("Erasing the disk: ", j->disk.model);
    const char *why = make_volumes(j, erased);
    if (!why) why = mount_new(j);
    if (why) return why;

    step(j, "Copying NeolyxOS", 0);
    why = copy_all(j, p);
    if (!why) why = unmount_new(j);
    /* Mounted anew, so that it is read from the disk and not from memory */
    if (!why) why = mount_new(j);
    if (why) return why;
    step(j, "Checking the new disk", 0);
    why = check_all(j, p);
    if (why) return why;

    /* From here on the disk starts */
    step(j, "Finishing", 0);
    if (vfs_rename(EFI_MOUNT LOADER_WAITING, to) != VFS_OK) why = NOT_WRITABLE;
    if (!why) why = unmount_new(j);
    if (!why) why = mount_new(j);
    if (!why) why = one_file(j, loader->path, 0, loader->size, to, 1);
    if (!why) why = unmount_new(j);
    if (why) {
        /* The user is told that it failed, so it must not start */
        gpt_disk_t raw = { disk_read, disk_write, disk_flush, j };
        (void)unmount_new(j);
        if (gpt_wipe(&raw, j->disk.sectors, j->a) != GPT_OK) say("ERROR: the failed disk could not be cleared", "");
    }
    return why;
}

const char *install_run(const install_disk_t *disk, const install_plan_t *plan,
                        install_progress_fn progress, void *ctx, int *erased) {
    int ignored;
    if (!erased) erased = &ignored;
    *erased = 0;
    const char *why = install_refusal(disk);
    if (!why) why = plan_fits(plan, disk);
    if (why) return why;

    job_t j = { .disk = *disk, .progress = progress, .ctx = ctx };
    install_disk_t now;
    if (identify(disk->port, &now) != 0 || now.sectors != disk->sectors || !equal(now.model, disk->model) ||
        !equal(now.serial, disk->serial)) return "The disk that was chosen is not there any more.";

    for (uint32_t i = 0; i < plan->count; i++) j.total += 2 * plan->items[i].size;
    j.total += 2 * (BOOT_LOG_BYTES + sizeof(MARKER_TEXT) - 1) + plan->items[plan->count - 1].size;
    j.a = kmalloc(CHUNK);
    j.b = kmalloc(CHUNK);
    why = j.a && j.b ? run(&j, plan, erased) : NO_MEMORY;

    if (unmount_new(&j) && !why) why = NOT_WRITABLE;
    ahci_block_close(j.efi);
    ahci_block_close(j.system);
    if (j.a) kfree(j.a);
    if (j.b) kfree(j.b);
    say(why ? "ERROR: failed: " : "Installed and checked", why ? why : "");
    if (!why && progress) progress(ctx, "Finishing", 100);
    return why;
}
