/*
 * NeolyxOS boot volume. See include/storage/boot_volume.h.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include "storage/boot_volume.h"
#include "storage/ahci_block.h"
#include "storage/gpt.h"
#include "drivers/ahci.h"
#include "fs/nxfs.h"
#include "fs/vfs.h"

extern void serial_puts(const char *s);
extern void serial_putc(char c);

#define MAX_DISKS 32    /* ports of one AHCI controller */

static int g_port = -1;

/* Too large for the kernel stack. Mounting runs once, before any process. */
static gpt_table_t g_table;     /* the disk being looked at */
static gpt_table_t g_found;     /* the disk with the start partition */
static ahci_drive_t g_drives[MAX_DISKS];

static void log_port(int port) {
    if (port >= 10) serial_putc((char)('0' + port / 10));
    serial_putc((char)('0' + port % 10));
}

static void log_guid(const uint8_t *guid) {
    static const uint8_t order[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
    static const char hex[] = "0123456789ABCDEF";
    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) serial_putc('-');
        serial_putc(hex[guid[order[i]] >> 4]);
        serial_putc(hex[guid[order[i]] & 0xF]);
    }
}

static int refuse(const char *why) {
    serial_puts("[BOOTVOL] ERROR: nothing mounted at /: ");
    serial_puts(why);
    serial_puts("\n");
    return -1;
}

static int read_disk(void *ctx, uint64_t lba, uint32_t count, void *buffer) {
    return ahci_read(*(const int *)ctx, lba, count, buffer);
}

/* The driver for what the volume holds, whatever its partition type says; or 0 */
static const char *detect(const ahci_block_dev_t *dev) {
    uint8_t s[GPT_SECTOR_SIZE];
    uint64_t lba;
    if (ahci_block_locate(dev, 0, 1, &lba) != 0 || ahci_read(dev->port, lba, 1, s) != 0) return 0;
    uint32_t magic = (uint32_t)s[0] | (uint32_t)s[1] << 8 | (uint32_t)s[2] << 16 | (uint32_t)s[3] << 24;
    if (magic == NXFS_MAGIC) return "nxfs";
    if (s[510] == 0x55 && s[511] == 0xAA &&
        s[82] == 'F' && s[83] == 'A' && s[84] == 'T' && s[85] == '3' && s[86] == '2') return "fat32";
    return 0;
}

static ahci_block_dev_t *open_partition(int port, const gpt_partition_t *p) {
    return ahci_block_open_partition(port, p->first_lba, p->last_lba - p->first_lba + 1);
}

static int mount_root(int port, const gpt_partition_t *p) {
    ahci_block_dev_t *dev = open_partition(port, p);
    if (!dev) return refuse("the system partition cannot be opened");
    const char *fs = detect(dev);
    if (!fs) {
        ahci_block_close(dev);
        return refuse("the system partition holds no NXFS or FAT32 volume");
    }
    if (vfs_mount("/", dev, fs, 0) != VFS_OK) {
        ahci_block_close(dev);
        return refuse("the volume on the system partition cannot be mounted");
    }
    g_port = port;
    serial_puts("[BOOTVOL] Mounted the system partition at / (");
    serial_puts(fs);
    serial_puts(")\n");
    return 0;
}

/* One partition that holds everything, as on the USB test image. It must hold
 * the system: an EFI partition whose system partition is gone must not become /. */
static int mount_single(int port, const gpt_partition_t *start) {
    if (mount_root(port, start) != 0) return -1;
    vfs_node_t st;
    if (vfs_stat("/System", &st) == VFS_OK && st.type == VFS_DIRECTORY) return 0;
    g_port = -1;
    if (vfs_unmount("/") != VFS_OK) serial_puts("[BOOTVOL] WARNING: unmounting it again failed\n");
    return refuse("the disk has no system partition, and the start partition holds no system");
}

int boot_volume_mount(const uint8_t guid[16]) {
    if (!guid || gpt_guid_is_zero(guid)) return refuse("the loader passed an empty partition GUID");
    serial_puts("[BOOTVOL] Started from partition ");
    log_guid(guid);
    serial_puts("\n");
    
    for (int i = 0; i < MAX_DISKS; i++) g_drives[i].sectors = 0;    /* a drive that does not answer */
    int count = ahci_probe_drives(g_drives, MAX_DISKS);
    int port = -1;
    for (int i = 0; i < count; i++) {
        int at = g_drives[i].port;
        gpt_result_t rc = gpt_read(read_disk, &at, g_drives[i].sectors, &g_table);
        serial_puts("[BOOTVOL] Disk on port ");
        log_port(at);
        serial_puts(": ");
        serial_puts(gpt_result_text(rc));
        if (rc == GPT_OK && g_table.from_backup) serial_puts(" (main table damaged, using the backup)");
        const gpt_partition_t *p = rc == GPT_OK ? gpt_find(&g_table, guid) : 0;
        if (p) serial_puts(", has the start partition");
        serial_puts("\n");
        if (!p) continue;
        if (port >= 0) return refuse("two disks have the start partition (one is a copy); remove one");
        port = at;
        g_found = g_table;
    }
    if (port < 0) return refuse("no SATA disk has the start partition");
    
    static const uint8_t system_type[GPT_GUID_SIZE] = GPT_TYPE_NEOLYX_SYSTEM_BYTES;
    const gpt_partition_t *start = gpt_find(&g_found, guid);
    const gpt_partition_t *system = 0;
    if (!start) return refuse("internal error");
    for (uint32_t i = 0; i < g_found.count; i++) {
        const gpt_partition_t *p = &g_found.part[i];
        if (p == start || !gpt_guid_equal(p->type, system_type)) continue;
        if (system) return refuse("the disk has more than one system partition");
        system = p;
    }
    if (!system) return mount_single(port, start);
    if (mount_root(port, system) != 0) return -1;
    
    ahci_block_dev_t *esp = open_partition(port, start);
    if (!esp || vfs_mount("/EFI", esp, "fat32-efi", 0) != VFS_OK) {
        ahci_block_close(esp);
        serial_puts("[BOOTVOL] WARNING: the EFI partition cannot be mounted at /EFI\n");
    } else {
        serial_puts("[BOOTVOL] Mounted the EFI partition's EFI folder at /EFI\n");
    }
    return 0;
}

int boot_volume_mount_whole_disk(void) {
    ahci_block_dev_t *dev = ahci_block_open(0);
    if (!dev) return -1;
    if (vfs_mount("/", dev, "fat32", 0) != VFS_OK) {
        ahci_block_close(dev);
        serial_puts("[BOOTVOL] No FAT32 volume on the disk on port 0\n");
        return -1;
    }
    g_port = 0;
    serial_puts("[BOOTVOL] Mounted the disk on port 0 at / (no partitions)\n");
    return 0;
}

int boot_volume_port(void) {
    return g_port;
}
