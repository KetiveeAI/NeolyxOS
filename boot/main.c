/*
 * NeolyxOS UEFI Bootloader v8.0 - Production Ready
 * 
 * Professional bootloader with:
 * - Secure ELF validation
 * - Proper boot info handoff to kernel
 * - Memory map passing
 * - Framebuffer info passing
 * - Robust error handling
 * 
 * Copyright (c) 2025 KetiveeAI
 */

#include <nxefi/nxefi.h>
#include "graphics.h"
#include "boot_menu.h"

/* ============ Version ============ */
#define BOOTLOADER_VERSION L"8.0"
#define BOOTLOADER_NAME    L"NeolyxOS UEFI Firmware"

/* ============ ELF Structures ============ */

#define ELF_MAGIC 0x464C457F

typedef struct {
    UINT8  e_ident[16];
    UINT16 e_type;
    UINT16 e_machine;
    UINT32 e_version;
    UINT64 e_entry;
    UINT64 e_phoff;
    UINT64 e_shoff;
    UINT32 e_flags;
    UINT16 e_ehsize;
    UINT16 e_phentsize;
    UINT16 e_phnum;
    UINT16 e_shentsize;
    UINT16 e_shnum;
    UINT16 e_shstrndx;
} Elf64_Ehdr;

typedef struct {
    UINT32 p_type;
    UINT32 p_flags;
    UINT64 p_offset;
    UINT64 p_vaddr;
    UINT64 p_paddr;
    UINT64 p_filesz;
    UINT64 p_memsz;
    UINT64 p_align;
} Elf64_Phdr;

#define PT_LOAD      1
#define ELF_CLASS64  2
#define ELF_MACHINE_X86_64 0x3E

/* ============ Boot Info Structure (passed to kernel) ============ */

typedef struct {
    UINT32 magic;                /* 0x4E454F58 "NEOX" */
    UINT32 version;
    
    /* Memory map */
    UINT64 memory_map_addr;
    UINT64 memory_map_size;
    UINT64 memory_map_desc_size;
    UINT32 memory_map_desc_version;
    
    /* Framebuffer */
    UINT64 framebuffer_addr;
    UINT32 framebuffer_width;
    UINT32 framebuffer_height;
    UINT32 framebuffer_pitch;
    UINT32 framebuffer_bpp;
    
    /* Kernel info */
    UINT64 kernel_physical_base;
    UINT64 kernel_size;
    
    /* ACPI */
    UINT64 acpi_rsdp;
    
    /* Reserved for future use */
    UINT64 reserved[8];
} NeolyxBootInfo;

#define NEOLYX_BOOT_MAGIC   0x4E454F58
#define NEOLYX_BOOT_VERSION 1

/* ============ Global Variables ============ */

static EFI_HANDLE gNeoImageHandle;
static EFI_SYSTEM_TABLE *gNeoST;
static EFI_BOOT_SERVICES *gNeoBS;
static BOOLEAN gGraphicsMode = FALSE;
static EFI_GRAPHICS_OUTPUT_PROTOCOL *gGOP = NULL;

/* Boot info to pass to kernel */
static NeolyxBootInfo gBootInfo;

/* ============ Kernel Entry Type (with boot info) ============ */

typedef void (*KernelEntry)(NeolyxBootInfo *boot_info);

/* ============ Helper Functions ============ */

static void update_progress(CHAR16 *message, UINT32 percent) {
    if (gGraphicsMode) {
        UINT32 width = graphics_get_width();
        UINT32 height = graphics_get_height();
        UINT32 bar_x = (width - 300) / 2;
        UINT32 bar_y = (height / 2) + 90;
        graphics_draw_progress_bar(bar_x, bar_y, 300, 16, percent,
                                   COLOR_DARK_GRAY, COLOR_NEOLYX_CYAN);
    }
    nx_print(L"    [%3d%%] %s\n", percent, message);
}

static void show_error(CHAR16 *error) {
    if (gGraphicsMode) {
        UINT32 width = graphics_get_width();
        UINT32 height = graphics_get_height();
        graphics_fill_rect((width - 400) / 2, (height / 2) + 150, 400, 30, COLOR_RED);
    }
    gNeoST->ConOut->SetAttribute(gNeoST->ConOut, EFI_LIGHTRED);
    nx_print(L"\n    ✗ ERROR: %s\n", error);
    gNeoST->ConOut->SetAttribute(gNeoST->ConOut, EFI_WHITE);
}

static void show_fatal_error(CHAR16 *error, EFI_STATUS status) {
    show_error(error);
    nx_print(L"    Status code: 0x%lx\n", status);
    nx_print(L"\n    System cannot continue. Please restart.\n");
    while (1) { __asm__ volatile("hlt"); }
}

/* ============ ELF Validation ============ */

static EFI_STATUS validate_elf(void *buffer, UINTN size, Elf64_Ehdr **out_header) {
    if (size < sizeof(Elf64_Ehdr)) {
        return EFI_COMPROMISED_DATA;
    }
    
    Elf64_Ehdr *elf = (Elf64_Ehdr*)buffer;
    
    /* Check magic */
    if (*(UINT32*)elf->e_ident != ELF_MAGIC) {
        return EFI_COMPROMISED_DATA;
    }
    
    /* Check 64-bit */
    if (elf->e_ident[4] != ELF_CLASS64) {
        return EFI_UNSUPPORTED;
    }
    
    /* Check x86-64 */
    if (elf->e_machine != ELF_MACHINE_X86_64) {
        return EFI_UNSUPPORTED;
    }
    
    /* Validate program header offset and size */
    if (elf->e_phoff == 0 || elf->e_phnum == 0) {
        return EFI_COMPROMISED_DATA;
    }
    
    UINT64 phdr_end = elf->e_phoff + ((UINT64)elf->e_phnum * elf->e_phentsize);
    if (phdr_end > size) {
        return EFI_COMPROMISED_DATA;
    }
    
    /* Validate entry point is reasonable */
    if (elf->e_entry == 0 || elf->e_entry < 0x100000) {
        return EFI_COMPROMISED_DATA;
    }
    
    *out_header = elf;
    return EFI_SUCCESS;
}

/* ============ Load ELF Segments ============ */

static EFI_STATUS load_elf_segments(void *buffer, UINTN size, Elf64_Ehdr *elf) {
    Elf64_Phdr *phdr = (Elf64_Phdr*)((UINT8*)buffer + elf->e_phoff);
    EFI_STATUS status;
    
    for (UINT16 i = 0; i < elf->e_phnum; i++) {
        if (phdr[i].p_type != PT_LOAD) continue;
        if (phdr[i].p_memsz == 0) continue;
        
        /* Validate segment bounds */
        if (phdr[i].p_offset + phdr[i].p_filesz > size) {
            show_error(L"ELF segment extends beyond file");
            return EFI_COMPROMISED_DATA;
        }
        
        /* Validate virtual address is in reasonable range */
        if (phdr[i].p_vaddr < 0x100000 || phdr[i].p_vaddr > 0xFFFFFFFF) {
            show_error(L"ELF segment has invalid virtual address");
            return EFI_COMPROMISED_DATA;
        }
        
        /* Allocate pages for this segment */
        UINTN pages = (phdr[i].p_memsz + 4095) / 4096;
        EFI_PHYSICAL_ADDRESS segment_addr = phdr[i].p_vaddr;
        
        status = gNeoBS->AllocatePages(AllocateAddress, EfiLoaderData, pages, &segment_addr);
        
        if (EFI_ERROR(status)) {
            /* Try any address if specific fails */
            segment_addr = 0;
            status = gNeoBS->AllocatePages(AllocateAnyPages, EfiLoaderData, pages, &segment_addr);
            if (EFI_ERROR(status)) {
                show_error(L"Failed to allocate memory for kernel segment");
                return status;
            }
        }
        
        /* Copy segment data */
        if (phdr[i].p_filesz > 0) {
            nx_memcpy((void*)segment_addr, 
                   (UINT8*)buffer + phdr[i].p_offset, 
                   phdr[i].p_filesz);
        }
        
        /* Zero remaining memory */
        if (phdr[i].p_memsz > phdr[i].p_filesz) {
            nx_memset((void*)(segment_addr + phdr[i].p_filesz), 0,
                  phdr[i].p_memsz - phdr[i].p_filesz);
        }
    }
    
    return EFI_SUCCESS;
}

/* ============ ACPI Discovery ============ */

static UINT64 find_acpi_rsdp(void) {
    EFI_GUID acpi20_guid = EFI_ACPI_20_TABLE_GUID;
    EFI_GUID acpi10_guid = ACPI_10_TABLE_GUID;
    
    for (UINTN i = 0; i < gNeoST->NumberOfTableEntries; i++) {
        EFI_CONFIGURATION_TABLE *table = &gNeoST->ConfigurationTable[i];
        
        /* Prefer ACPI 2.0+ */
        if (nx_memcmp(&table->VendorGuid, &acpi20_guid, sizeof(EFI_GUID)) == 0) {
            return (UINT64)table->VendorTable;
        }
    }
    
    /* Fallback to ACPI 1.0 */
    for (UINTN i = 0; i < gNeoST->NumberOfTableEntries; i++) {
        EFI_CONFIGURATION_TABLE *table = &gNeoST->ConfigurationTable[i];
        if (nx_memcmp(&table->VendorGuid, &acpi10_guid, sizeof(EFI_GUID)) == 0) {
            return (UINT64)table->VendorTable;
        }
    }
    
    return 0;
}

/* ============ Installation Marker Check ============ */

/* Magic value to indicate OS is installed: "INST" in little-endian */
#define NEOLYX_INSTALLED_MAGIC 0x54534E49

static BOOLEAN check_installed_marker(void) {
    EFI_STATUS status;
    EFI_LOADED_IMAGE_PROTOCOL *loaded_image;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs;
    EFI_FILE_PROTOCOL *root, *marker_file;
    
    /* Get protocols */
    status = gNeoBS->HandleProtocol(gNeoImageHandle, &nx_guid_loaded_image, (VOID**)&loaded_image);
    if (EFI_ERROR(status)) {
        return FALSE;
    }
    
    status = gNeoBS->HandleProtocol(loaded_image->DeviceHandle, &nx_guid_simple_file_system, (VOID**)&fs);
    if (EFI_ERROR(status)) {
        return FALSE;
    }
    
    status = fs->OpenVolume(fs, &root);
    if (EFI_ERROR(status)) {
        return FALSE;
    }
    
    /* Try to open the marker file */
    status = root->Open(root, &marker_file,
        L"\\EFI\\BOOT\\neolyx.installed", EFI_FILE_MODE_READ, 0);
    
    if (!EFI_ERROR(status)) {
        /* File exists - OS is installed */
        marker_file->Close(marker_file);
        root->Close(root);
        return TRUE;
    }
    
    root->Close(root);
    return FALSE;
}

/* ============ Kernel Loading ============ */

static EFI_STATUS load_kernel(UINT64 *entry_point, UINTN *kernel_size_out) {
    EFI_STATUS status;
    EFI_LOADED_IMAGE_PROTOCOL *loaded_image;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs;
    EFI_FILE_PROTOCOL *root, *kernel_file;
    
    update_progress(L"Initializing filesystem...", 15);
    
    /* Get protocols */
    status = gNeoBS->HandleProtocol(gNeoImageHandle, &nx_guid_loaded_image, (VOID**)&loaded_image);
    if (EFI_ERROR(status)) {
        show_error(L"Failed to get Loaded Image Protocol");
        return status;
    }
    
    status = gNeoBS->HandleProtocol(loaded_image->DeviceHandle, &nx_guid_simple_file_system, (VOID**)&fs);
    if (EFI_ERROR(status)) {
        show_error(L"Failed to get File System Protocol");
        return status;
    }
    
    status = fs->OpenVolume(fs, &root);
    if (EFI_ERROR(status)) {
        show_error(L"Failed to open root volume");
        return status;
    }
    
    update_progress(L"Searching for kernel...", 25);
    
    /* Search for kernel */
    CHAR16 *kernel_paths[] = {
        L"\\EFI\\BOOT\\kernel.bin",
        L"\\kernel.bin", 
        L"\\boot\\kernel.elf",
        L"\\System\\kernel.bin",
        NULL
    };
    
    kernel_file = NULL;
    for (int i = 0; kernel_paths[i]; i++) {
        status = root->Open(root, &kernel_file,
            kernel_paths[i], EFI_FILE_MODE_READ, 0);
        if (!EFI_ERROR(status)) {
            nx_print(L"    Found: %s\n", kernel_paths[i]);
            break;
        }
        kernel_file = NULL;
    }
    
    if (!kernel_file) {
        show_error(L"Kernel not found!");
        nx_print(L"\n    Expected at: \\EFI\\BOOT\\kernel.bin\n");
        root->Close(root);
        return EFI_NOT_FOUND;
    }
    
    update_progress(L"Reading kernel file...", 35);
    
    /* Get file size */
    UINT8 info_buffer[512];
    UINTN info_size = sizeof(info_buffer);
    status = kernel_file->GetInfo(kernel_file, &nx_guid_file_info, &info_size, info_buffer);
    if (EFI_ERROR(status)) {
        show_error(L"Failed to get kernel file info");
        kernel_file->Close(kernel_file);
        root->Close(root);
        return status;
    }
    
    EFI_FILE_INFO *file_info = (EFI_FILE_INFO*)info_buffer;
    UINTN kernel_size = file_info->FileSize;
    
    if (kernel_size == 0 || kernel_size > 64 * 1024 * 1024) {
        show_error(L"Invalid kernel size");
        kernel_file->Close(kernel_file);
        root->Close(root);
        return EFI_COMPROMISED_DATA;
    }
    
    nx_print(L"    Kernel size: %lu bytes\n", kernel_size);
    *kernel_size_out = kernel_size;
    
    update_progress(L"Allocating kernel memory...", 45);
    
    /*
     * Reserve the raw-kernel load window at 1 MB BEFORE the large file
     * buffer is allocated. Otherwise the firmware may place that buffer
     * inside [1 MB, 1 MB + kernel_size) and the later AllocateAddress at
     * 1 MB fails ("Failed to allocate memory at 1MB") once the kernel is
     * larger than a few MB. Prefer the whole window up to the 16 MB user
     * region so the kernel's .bss (not part of the file) is also kept free
     * of boot-services allocations such as the memory map; fall back to
     * the file size alone.
     */
    EFI_PHYSICAL_ADDRESS raw_addr = 0x100000;
    UINTN raw_pages = (0x1000000 - 0x100000) / 4096;
    BOOLEAN raw_reserved = FALSE;
    if (kernel_size <= raw_pages * 4096) {
        status = gNeoBS->AllocatePages(AllocateAddress, EfiLoaderData, raw_pages, &raw_addr);
        if (!EFI_ERROR(status)) raw_reserved = TRUE;
    }
    if (!raw_reserved) {
        raw_addr = 0x100000;
        raw_pages = (kernel_size + 4095) / 4096;
        status = gNeoBS->AllocatePages(AllocateAddress, EfiLoaderData, raw_pages, &raw_addr);
        if (!EFI_ERROR(status)) raw_reserved = TRUE;
    }
    if (!raw_reserved) nx_print(L"    Note: 1MB window busy; trying after read\n");
    
    /* Allocate kernel buffer */
    VOID *kernel_buffer;
    status = gNeoBS->AllocatePool(EfiLoaderData, kernel_size, &kernel_buffer);
    if (EFI_ERROR(status)) {
        show_error(L"Failed to allocate kernel memory");
        if (raw_reserved) gNeoBS->FreePages(raw_addr, raw_pages);
        kernel_file->Close(kernel_file);
        root->Close(root);
        return status;
    }
    
    update_progress(L"Loading kernel...", 55);
    
    /* Read kernel */
    UINTN read_size = kernel_size;
    status = kernel_file->Read(kernel_file, &read_size, kernel_buffer);
    
    kernel_file->Close(kernel_file);
    root->Close(root);
    
    if (EFI_ERROR(status) || read_size != kernel_size) {
        show_error(L"Failed to read kernel file");
        gNeoBS->FreePool(kernel_buffer);
        if (raw_reserved) gNeoBS->FreePages(raw_addr, raw_pages);
        return EFI_DEVICE_ERROR;
    }
    
    update_progress(L"Validating kernel...", 65);
    
    /* Check kernel format */
    UINT32 *magic = (UINT32*)kernel_buffer;
    
    if (*magic == ELF_MAGIC) {
        /* ELF kernel: segments are placed by their headers instead */
        if (raw_reserved) {
            gNeoBS->FreePages(raw_addr, raw_pages);
            raw_reserved = FALSE;
        }
        Elf64_Ehdr *elf;
        status = validate_elf(kernel_buffer, kernel_size, &elf);
        if (EFI_ERROR(status)) {
            show_error(L"Invalid or unsupported ELF format");
            gNeoBS->FreePool(kernel_buffer);
            return status;
        }
        
        update_progress(L"Loading ELF segments...", 75);
        
        status = load_elf_segments(kernel_buffer, kernel_size, elf);
        if (EFI_ERROR(status)) {
            gNeoBS->FreePool(kernel_buffer);
            return status;
        }
        
        *entry_point = elf->e_entry;
        gBootInfo.kernel_physical_base = 0x100000;
        
        nx_print(L"    ELF entry point: 0x%lx\n", *entry_point);
    } else {
        /* Raw binary - load at 1MB */
        update_progress(L"Loading raw binary...", 75);
        
        EFI_PHYSICAL_ADDRESS load_addr = 0x100000;
        UINTN pages = (kernel_size + 4095) / 4096;
        
        status = EFI_SUCCESS;
        if (!raw_reserved) {
            status = gNeoBS->AllocatePages(AllocateAddress, EfiLoaderData, pages, &load_addr);
        }
        if (EFI_ERROR(status)) {
            show_error(L"Failed to allocate memory at 1MB");
            gNeoBS->FreePool(kernel_buffer);
            return status;
        }
        
        nx_memcpy((void*)0x100000, kernel_buffer, kernel_size);
        *entry_point = 0x100000;
        gBootInfo.kernel_physical_base = 0x100000;
        
        nx_print(L"    Raw binary at: 0x100000\n");
    }
    
    gBootInfo.kernel_size = kernel_size;
    gNeoBS->FreePool(kernel_buffer);
    
    return EFI_SUCCESS;
}

/* ============ Desktop Image Loading ============ */

/*
 * The desktop shell is a separate userspace ELF on the boot volume, not part
 * of kernel.bin. The raw kernel must fit in the free memory at 1 MB, which
 * on OVMF ends at 8 MB (ACPI NVS follows), so the desktop is loaded here
 * into pages below 4 GB and outside the kernel's user window, and handed to
 * the kernel through boot info:
 *   reserved[1] = physical address, reserved[2] = size,
 *   reserved[3] = NEOLYX_DESKTOP_MAGIC (fields valid only when set).
 * A missing desktop is not fatal: the kernel reports it and enters safe mode.
 */
#define NEOLYX_DESKTOP_MAGIC     0x4B534544ULL   /* "DESK" */
#define NEOLYX_DESKTOP_MAX_SIZE  (64ULL * 1024 * 1024)
#define NEOLYX_USER_WINDOW_BASE  0x1000000ULL    /* Must match kernel addrspace.h */
#define NEOLYX_USER_WINDOW_END   0x10000000ULL

static EFI_STATUS load_desktop(void) {
    EFI_STATUS status;
    EFI_LOADED_IMAGE_PROTOCOL *loaded_image;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs;
    EFI_FILE_PROTOCOL *root, *file = NULL;
    
    gBootInfo.reserved[1] = 0;
    gBootInfo.reserved[2] = 0;
    gBootInfo.reserved[3] = 0;
    
    status = gNeoBS->HandleProtocol(gNeoImageHandle, &nx_guid_loaded_image, (VOID**)&loaded_image);
    if (EFI_ERROR(status)) return status;
    status = gNeoBS->HandleProtocol(loaded_image->DeviceHandle, &nx_guid_simple_file_system, (VOID**)&fs);
    if (EFI_ERROR(status)) return status;
    status = fs->OpenVolume(fs, &root);
    if (EFI_ERROR(status)) return status;
    
    status = root->Open(root, &file,
        L"\\EFI\\BOOT\\desktop.elf", EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR(status)) {
        nx_print(L"    WARNING: \\EFI\\BOOT\\desktop.elf not found\n");
        root->Close(root);
        return EFI_NOT_FOUND;
    }
    
    UINT8 info_buffer[512];
    UINTN info_size = sizeof(info_buffer);
    status = file->GetInfo(file, &nx_guid_file_info, &info_size, info_buffer);
    UINT64 size = EFI_ERROR(status) ? 0 : ((EFI_FILE_INFO*)info_buffer)->FileSize;
    if (size < 64 || size > NEOLYX_DESKTOP_MAX_SIZE) {
        nx_print(L"    WARNING: desktop.elf has invalid size %lu\n", size);
        file->Close(file);
        root->Close(root);
        return EFI_COMPROMISED_DATA;
    }
    
    /* Below 4 GB: the kernel reads it through its 0-4 GB identity map */
    UINTN pages = (size + 4095) / 4096;
    EFI_PHYSICAL_ADDRESS addr = 0xFFFFFFFFULL;
    status = gNeoBS->AllocatePages(AllocateMaxAddress, EfiLoaderData, pages, &addr);
    if (EFI_ERROR(status)) {
        nx_print(L"    WARNING: no memory for desktop.elf\n");
        file->Close(file);
        root->Close(root);
        return status;
    }
    if (addr < NEOLYX_USER_WINDOW_END && addr + pages * 4096 > NEOLYX_USER_WINDOW_BASE) {
        nx_print(L"    WARNING: desktop.elf landed in the user window (0x%lx)\n", addr);
        gNeoBS->FreePages(addr, pages);
        file->Close(file);
        root->Close(root);
        return EFI_OUT_OF_RESOURCES;
    }
    
    UINTN read_size = size;
    status = file->Read(file, &read_size, (VOID*)addr);
    file->Close(file);
    root->Close(root);
    if (EFI_ERROR(status) || read_size != size || *(UINT32*)addr != ELF_MAGIC) {
        nx_print(L"    WARNING: desktop.elf could not be read or is not an ELF\n");
        gNeoBS->FreePages(addr, pages);
        return EFI_ERROR(status) ? status : EFI_COMPROMISED_DATA;
    }
    
    gBootInfo.reserved[1] = addr;
    gBootInfo.reserved[2] = size;
    gBootInfo.reserved[3] = NEOLYX_DESKTOP_MAGIC;
    nx_print(L"    Desktop: %lu bytes at 0x%lx\n", size, addr);
    return EFI_SUCCESS;
}

/* ============ Hardware Diagnostics Mode ============ */

/*
 * Boot flags word in gBootInfo.reserved[4]. Must match
 * kernel/include/video/bootlog.h:
 *   bits 63..32 magic "FLGS", bits 15..8 GOP pixel format,
 *   bit 4 reserved[6..7] hold the GUID of the partition we started from,
 *   bit 3 do not use virtio-gpu (novirtiogpu.flg), bit 2 unused (the old
 *   virtiogpu.flg opt-in; never set since G3.4), bit 1 refuse all disk
 *   writes, bit 0 show the boot log on screen.
 * Always filled in, so the kernel knows the real pixel format.
 */
#define NEOLYX_BOOT_FLAGS_MAGIC        0x53474C46ULL   /* "FLGS" */
#define NEOLYX_BOOT_FLAG_VERBOSE       0x1ULL
#define NEOLYX_BOOT_FLAG_WRITE_PROTECT 0x2ULL
#define NEOLYX_BOOT_FLAG_NO_VIRTIO_GPU 0x8ULL
#define NEOLYX_BOOT_FLAG_ESP_GUID      0x10ULL

/*
 * Diagnostics mode is on when \EFI\BOOT\diagnose.flg exists on the boot
 * volume (the hardware smoke-test image ships it). It shows this machine's
 * firmware facts before the kernel starts, makes the kernel show its log on
 * screen, and makes every disk driver refuse writes, so a test boot on a
 * machine with other operating systems cannot change its disks.
 */
static BOOLEAN gDiagnostics = FALSE;

/*
 * virtio-gpu (NXGPU phase G3): since G3.4 the kernel uses the device by
 * default when it is present. \EFI\BOOT\novirtiogpu.flg on the boot volume
 * turns it off for this machine. See
 * docs/desktop/proposals/virtio-gpu-display.md.
 */
static BOOLEAN gNoVirtioGpu = FALSE;

/* Contiguous free memory from 1 MB, measured before the kernel is loaded
 * (the raw kernel is placed there; see load_kernel). 0 = not measured. */
static UINT64 gFreeFrom1MB = 0;
static BOOLEAN gFreeFrom1MBMeasured = FALSE;

static BOOLEAN boot_volume_has_file(CHAR16 *path) {
    EFI_LOADED_IMAGE_PROTOCOL *loaded_image;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs;
    EFI_FILE_PROTOCOL *root, *file;
    
    if (EFI_ERROR(gNeoBS->HandleProtocol(gNeoImageHandle, &nx_guid_loaded_image, (VOID**)&loaded_image))) {
        return FALSE;
    }
    if (EFI_ERROR(gNeoBS->HandleProtocol(loaded_image->DeviceHandle, &nx_guid_simple_file_system, (VOID**)&fs))) {
        return FALSE;
    }
    if (EFI_ERROR(fs->OpenVolume(fs, &root))) {
        return FALSE;
    }
    EFI_STATUS status = root->Open(root, &file, path, EFI_FILE_MODE_READ, 0);
    if (!EFI_ERROR(status)) {
        file->Close(file);
    }
    root->Close(root);
    return !EFI_ERROR(status);
}

static UINT32 gop_pixel_format(void) {
    if (!gGOP || !gGOP->Mode || !gGOP->Mode->Info) return PixelBltOnly;
    return (UINT32)gGOP->Mode->Info->PixelFormat;
}

/*
 * Tell the kernel which partition this loader was started from: its GPT GUID
 * in reserved[6..7], in on-disk byte order. The kernel then mounts the system
 * partition of that disk and no other (docs/kernel/proposals/installer.md).
 * Returns FALSE, with both words 0, when there is no GUID: a volume without a
 * GPT. The kernel then uses the disk on AHCI port 0.
 */
static BOOLEAN pass_partition_guid(void) {
    EFI_LOADED_IMAGE_PROTOCOL *loaded_image = NULL;
    UINT8 guid[16];
    
    gBootInfo.reserved[6] = 0;
    gBootInfo.reserved[7] = 0;
    EFI_STATUS status = gNeoBS->HandleProtocol(gNeoImageHandle, &nx_guid_loaded_image, (VOID**)&loaded_image);
    if (!EFI_ERROR(status) && loaded_image) status = nx_partition_guid(loaded_image->DeviceHandle, guid);
    if (EFI_ERROR(status) || !loaded_image) {
        if (status != EFI_NOT_FOUND) nx_print(L"    WARNING: cannot tell the start partition: %r\n", status);
        return FALSE;
    }
    nx_memcpy(&gBootInfo.reserved[6], guid, 8);
    nx_memcpy(&gBootInfo.reserved[7], guid + 8, 8);
    return TRUE;
}

static UINT64 boot_flags_word(void) {
    UINT64 word = NEOLYX_BOOT_FLAGS_MAGIC << 32;
    word |= ((UINT64)(gop_pixel_format() & 0xFF)) << 8;
    if (gDiagnostics) {
        word |= NEOLYX_BOOT_FLAG_VERBOSE | NEOLYX_BOOT_FLAG_WRITE_PROTECT;
    }
    if (gNoVirtioGpu) {
        word |= NEOLYX_BOOT_FLAG_NO_VIRTIO_GPU;
    }
    if (pass_partition_guid()) {
        word |= NEOLYX_BOOT_FLAG_ESP_GUID;
    }
    return word;
}

static CHAR16 *pixel_format_name(UINT32 fmt) {
    switch (fmt) {
        case PixelRedGreenBlueReserved8BitPerColor: return L"RGB 32-bit (colors will be swapped)";
        case PixelBlueGreenRedReserved8BitPerColor: return L"BGR 32-bit (expected)";
        case PixelBitMask:                          return L"bit mask (unsupported)";
        case PixelBltOnly:                          return L"Blt only, no framebuffer (unsupported)";
        default:                                    return L"unknown";
    }
}

/*
 * Print what this machine's firmware gives NeolyxOS, so a photo of the
 * screen is enough to diagnose a failed boot. Read-only: changes nothing.
 */
static void show_diagnostics(void) {
    /* Text only from here: the graphical progress bar would cover it */
    gGraphicsMode = FALSE;
    gNeoST->ConOut->ClearScreen(gNeoST->ConOut);
    gNeoST->ConOut->SetAttribute(gNeoST->ConOut, EFI_YELLOW);
    nx_print(L"NeolyxOS hardware diagnostics (diagnose.flg found)\n");
    nx_print(L"Disk writes are disabled for this boot.\n\n");
    gNeoST->ConOut->SetAttribute(gNeoST->ConOut, EFI_WHITE);
    
    nx_print(L"Firmware: %s rev 0x%x, UEFI %d.%d\n",
          gNeoST->FirmwareVendor ? gNeoST->FirmwareVendor : L"(unknown)",
          gNeoST->FirmwareRevision,
          gNeoST->Hdr.Revision >> 16, gNeoST->Hdr.Revision & 0xFFFF);
    
    if (gGOP && gGOP->Mode && gGOP->Mode->Info) {
        EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = gGOP->Mode->Info;
        nx_print(L"Display: %dx%d (mode %d of %d), stride %d pixels\n",
              info->HorizontalResolution, info->VerticalResolution,
              gGOP->Mode->Mode, gGOP->Mode->MaxMode, info->PixelsPerScanLine);
        nx_print(L"Pixel format: %s\n", pixel_format_name((UINT32)info->PixelFormat));
        nx_print(L"Framebuffer: 0x%lx, %ld bytes%s\n",
              (UINT64)gGOP->Mode->FrameBufferBase, (UINT64)gGOP->Mode->FrameBufferSize,
              ((UINT64)gGOP->Mode->FrameBufferBase + gGOP->Mode->FrameBufferSize > 0x100000000ULL)
                  ? L"  ABOVE 4 GB (not supported yet)" : L"");
    } else {
        nx_print(L"Display: no Graphics Output Protocol (no framebuffer)\n");
    }
    
    /* Memory map summary */
    UINTN map_size = 0, map_key, desc_size;
    UINT32 desc_version;
    EFI_MEMORY_DESCRIPTOR *map = NULL;
    /* First call only sizes the map (EFI_BUFFER_TOO_SMALL is expected) */
    (void)gNeoBS->GetMemoryMap(&map_size, NULL, &map_key, &desc_size, &desc_version);
    map_size += 8 * (desc_size ? desc_size : sizeof(EFI_MEMORY_DESCRIPTOR));
    if (desc_size == 0 ||
        EFI_ERROR(gNeoBS->AllocatePool(EfiLoaderData, map_size, (VOID**)&map))) {
        nx_print(L"Memory map: unavailable\n");
    } else if (EFI_ERROR(gNeoBS->GetMemoryMap(&map_size, map, &map_key, &desc_size, &desc_version))) {
        nx_print(L"Memory map: unavailable\n");
        gNeoBS->FreePool(map);
    } else {
        UINT64 low_free = 0, high_free = 0, top = 0;
        UINTN entries = map_size / desc_size;
        for (UINTN i = 0; i < entries; i++) {
            EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)map + i * desc_size);
            UINT64 start = d->PhysicalStart;
            UINT64 end = start + d->NumberOfPages * 4096ULL;
            if (end > top) top = end;
            if (d->Type != EfiConventionalMemory) continue;
            if (end <= 0x100000000ULL) {
                low_free += end - start;
            } else if (start >= 0x100000000ULL) {
                high_free += end - start;
            } else {
                low_free += 0x100000000ULL - start;
                high_free += end - 0x100000000ULL;
            }
        }
        if (!gFreeFrom1MBMeasured) {
            /* Follow free descriptors upward from 1 MB (the map need not be sorted) */
            UINT64 cur = 0x100000ULL;
            for (UINTN pass = 0; pass < entries; pass++) {
                BOOLEAN advanced = FALSE;
                for (UINTN i = 0; i < entries; i++) {
                    EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)map + i * desc_size);
                    UINT64 start = d->PhysicalStart;
                    UINT64 end = start + d->NumberOfPages * 4096ULL;
                    if (d->Type == EfiConventionalMemory && start <= cur && end > cur) {
                        cur = end;
                        advanced = TRUE;
                    }
                }
                if (!advanced) break;
            }
            gFreeFrom1MB = cur - 0x100000ULL;
            gFreeFrom1MBMeasured = TRUE;
        }
        nx_print(L"Memory: %ld MB free below 4 GB, %ld MB free above 4 GB, top 0x%lx, %d entries\n",
              low_free >> 20, high_free >> 20, top, (UINT32)entries);
        nx_print(L"Free from 1 MB (where the kernel is loaded): %ld KB\n", gFreeFrom1MB >> 10);
        if (high_free > 0) {
            nx_print(L"Note: the kernel maps only the first 4 GB today\n");
        }
        gNeoBS->FreePool(map);
    }
    
    nx_print(L"ACPI RSDP: 0x%lx\n", find_acpi_rsdp());
    nx_print(L"\n");
}

/* ============ Exit Boot Services & Jump ============ */

static void jump_to_kernel(UINT64 entry_point) {
    EFI_STATUS status;
    UINTN map_size = 0;
    UINTN map_key;
    UINTN desc_size;
    UINT32 desc_version;
    EFI_MEMORY_DESCRIPTOR *memory_map = NULL;
    
    update_progress(L"Getting memory map...", 85);
    
    /* Get memory map size */
    status = gNeoBS->GetMemoryMap(&map_size, NULL, &map_key, &desc_size, &desc_version);
    
    /* Allocate with extra space */
    map_size += 4 * desc_size;
    status = gNeoBS->AllocatePool(EfiLoaderData, map_size, (VOID**)&memory_map);
    if (EFI_ERROR(status)) {
        show_fatal_error(L"Failed to allocate memory map", status);
    }
    
    /* Get actual memory map */
    status = gNeoBS->GetMemoryMap(&map_size, memory_map, &map_key, &desc_size, &desc_version);
    if (EFI_ERROR(status)) {
        show_fatal_error(L"Failed to get memory map", status);
    }
    
    /* Populate boot info */
    gBootInfo.magic = NEOLYX_BOOT_MAGIC;
    gBootInfo.version = NEOLYX_BOOT_VERSION;
    gBootInfo.memory_map_addr = (UINT64)memory_map;
    gBootInfo.memory_map_size = map_size;
    gBootInfo.memory_map_desc_size = desc_size;
    gBootInfo.memory_map_desc_version = desc_version;
    gBootInfo.acpi_rsdp = find_acpi_rsdp();
    
    /* Framebuffer info */
    if (gGOP) {
        gBootInfo.framebuffer_addr = gGOP->Mode->FrameBufferBase;
        gBootInfo.framebuffer_width = gGOP->Mode->Info->HorizontalResolution;
        gBootInfo.framebuffer_height = gGOP->Mode->Info->VerticalResolution;
        gBootInfo.framebuffer_pitch = gGOP->Mode->Info->PixelsPerScanLine * 4;
        gBootInfo.framebuffer_bpp = 32;
    }
    
    /* Pixel format and diagnostics flags for the kernel */
    gBootInfo.reserved[4] = boot_flags_word();
    
    /* Check if NeolyxOS is already installed (Stage 4 per roadmap.pdf) */
    /* Pass installation status to kernel via reserved[0] */
    if (check_installed_marker()) {
        gBootInfo.reserved[0] = NEOLYX_INSTALLED_MAGIC;  /* "INST" = installed */
        nx_print(L"    [BOOT] Found neolyx.installed - Normal Boot\n");
    } else {
        gBootInfo.reserved[0] = 0;  /* Not installed - run installer */
        nx_print(L"    [BOOT] No neolyx.installed - Installer Mode\n");
    }
    
    update_progress(L"Exiting boot services...", 90);
    
    /* Note: No more nx_print() after ExitBootServices! */
    
    /* Exit boot services - with proper retry */
    status = gNeoBS->ExitBootServices(gNeoImageHandle, map_key);
    
    if (EFI_ERROR(status)) {
        /* Memory map changed, retry once */
        map_size = 0;
        gNeoBS->GetMemoryMap(&map_size, NULL, &map_key, &desc_size, &desc_version);
        map_size += 4 * desc_size;
        
        /* Must re-allocate with new size */
        gNeoBS->FreePool(memory_map);
        gNeoBS->AllocatePool(EfiLoaderData, map_size, (VOID**)&memory_map);
        gNeoBS->GetMemoryMap(&map_size, memory_map, &map_key, &desc_size, &desc_version);
        
        /* Update boot info */
        gBootInfo.memory_map_addr = (UINT64)memory_map;
        gBootInfo.memory_map_size = map_size;
        
        status = gNeoBS->ExitBootServices(gNeoImageHandle, map_key);
        
        if (EFI_ERROR(status)) {
            /* Fatal - cannot continue */
            while (1) { __asm__ volatile("cli; hlt"); }
        }
    }
    
    /* ================================================================
     * POINT OF NO RETURN
     * Boot services are now unavailable.
     * No more nx_print(), AllocatePool(), or any UEFI services.
     * ================================================================ */
    
    /* Jump to kernel with boot info */
    KernelEntry kernel = (KernelEntry)entry_point;
    kernel(&gBootInfo);
    
    /* Should never return */
    while (1) { __asm__ volatile("cli; hlt"); }
}

/* ============ Boot Sequences ============ */

static void graphical_boot_sequence(void) {
    UINT32 width = graphics_get_width();
    UINT32 height = graphics_get_height();
    
    graphics_clear(COLOR_DARK_BG);
    graphics_draw_logo();
    
    UINT32 text_x = (width - 200) / 2;
    UINT32 text_y = (height / 2) + 30;
    graphics_fill_rect(text_x, text_y, 200, 20, COLOR_CYAN);
    
    /* Initial animation */
    UINT32 bar_x = (width - 300) / 2;
    UINT32 bar_y = text_y + 60;
    for (UINT32 p = 0; p <= 10; p++) {
        graphics_draw_progress_bar(bar_x, bar_y, 300, 16, p,
                                   COLOR_DARK_GRAY, COLOR_NEOLYX_CYAN);
        gNeoST->BootServices->Stall(30000);
    }
}

static void text_boot_sequence(void) {
    gNeoST->ConOut->ClearScreen(gNeoST->ConOut);
    gNeoST->ConOut->SetAttribute(gNeoST->ConOut, EFI_CYAN);
    
    nx_print(L"\n\n");
    nx_print(L"    NeolyxOS UEFI Firmware v%s\n", BOOTLOADER_VERSION);
    nx_print(L"    Copyright (c) 2025 KetiveeAI\n\n");
    
    gNeoST->ConOut->SetAttribute(gNeoST->ConOut, EFI_WHITE);
}

/* ============ Main Entry Point ============ */

EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
    EFI_STATUS status;
    UINT64 kernel_entry = 0;
    UINTN kernel_size = 0;
    
    /* Initialize globals (FIXED: using correct variable names) */
    status = nx_efi_init(SystemTable);
    if (EFI_ERROR(status)) return status;  /* not a UEFI system table */
    gNeoImageHandle = ImageHandle;
    gNeoST = SystemTable;
    gNeoBS = SystemTable->BootServices;
    
    /* Clear boot info */
    nx_memset(&gBootInfo, 0, sizeof(gBootInfo));
    
    /* Try graphics */
    status = graphics_init(SystemTable);
    gGraphicsMode = !EFI_ERROR(status);
    
    if (gGraphicsMode) {
        /* Save GOP pointer for boot info */
        gNeoBS->LocateProtocol(&nx_guid_graphics_output, NULL, (VOID**)&gGOP);
        graphical_boot_sequence();
    } else {
        text_boot_sequence();
    }
    
    nx_print(L"\n");
    gNeoST->ConOut->SetAttribute(gNeoST->ConOut, EFI_LIGHTGREEN);
    nx_print(L"    ✓ %s v%s\n\n", BOOTLOADER_NAME, BOOTLOADER_VERSION);
    gNeoST->ConOut->SetAttribute(gNeoST->ConOut, EFI_WHITE);
    
    /* ============ Boot Menu Logic ============ */
    {
        BootMenu boot_menu;
        boot_menu_init(&boot_menu);
        
        /* Check if OS is installed for fast boot path */
        BOOLEAN is_installed = check_installed_marker();
        
        if (is_installed) {
            /* Fast boot: 200ms F2 window for installed systems */
            nx_print(L"    NeolyxOS detected - Fast boot (F2 for menu)...\n");
            boot_menu.menu_triggered = boot_menu_check_f2_quick(gNeoST);
        } else {
            /* Fresh install: 500ms F2 window */
            nx_print(L"    Press F2 for boot menu...\n");
            boot_menu.menu_triggered = boot_menu_check_f2(gNeoST);
        }
        
        /* Scan for other boot options */
        boot_menu_scan(&boot_menu, ImageHandle, gNeoST);
        
        /* Show menu if needed */
        if (boot_menu_should_show(&boot_menu)) {
            nx_print(L"    Boot menu activated\n");
            boot_menu_run(&boot_menu, gNeoST);
            
            /* If user selected non-NeolyxOS option, chain-load it */
            if (!boot_menu.options[boot_menu.selected].is_neolyx) {
                status = boot_menu_launch(&boot_menu, ImageHandle, gNeoST);
                /* If chain-load returns, there was an error */
                if (EFI_ERROR(status)) {
                    nx_print(L"    Chain-load failed, continuing with NeolyxOS...\n");
                }
            }
        } else {
            if (is_installed) {
                nx_print(L"    Direct boot to NeolyxOS...\n");
            } else {
                nx_print(L"    No other OS detected, booting NeolyxOS directly\n");
            }
        }
    }
    
    /* Hardware diagnostics (smoke-test image) */
    gDiagnostics = boot_volume_has_file(L"\\EFI\\BOOT\\diagnose.flg");
    if (gDiagnostics) {
        show_diagnostics();
    }
    gNoVirtioGpu = boot_volume_has_file(L"\\EFI\\BOOT\\novirtiogpu.flg");
    if (gNoVirtioGpu) {
        nx_print(L"    novirtiogpu.flg found: the kernel will not use virtio-gpu\n");
    }
    if (boot_volume_has_file(L"\\EFI\\BOOT\\virtiogpu.flg")) {
        nx_print(L"    virtiogpu.flg is no longer needed (virtio-gpu is on by default)\n");
    }
    
    /* Load kernel */
    status = load_kernel(&kernel_entry, &kernel_size);
    if (EFI_ERROR(status)) {
        show_error(L"Kernel loading failed!");
        nx_print(L"\n    Press any key to restart...\n");
        
        UINTN index;
        EFI_INPUT_KEY key;
        gNeoBS->WaitForEvent(1, &gNeoST->ConIn->WaitForKey, &index);
        gNeoST->ConIn->ReadKeyStroke(gNeoST->ConIn, &key);
        
        /* Attempt to restart */
        gNeoST->RuntimeServices->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
        
        while (1) { __asm__ volatile("hlt"); }
    }
    
    /* Desktop shell image (not fatal if missing; the kernel reports it) */
    (void)load_desktop();
    
    update_progress(L"Kernel ready...", 80);
    
    if (gGraphicsMode) {
        UINT32 w = graphics_get_width();
        UINT32 h = graphics_get_height();
        graphics_fill_rect((w - 250) / 2, (h / 2) + 120, 250, 30, COLOR_GREEN);
    }
    
    gNeoST->ConOut->SetAttribute(gNeoST->ConOut, EFI_LIGHTGREEN);
    nx_print(L"\n    ✓ Kernel loaded: %lu bytes\n", kernel_size);
    nx_print(L"    ✓ Entry point: 0x%lx\n", kernel_entry);
    nx_print(L"    ✓ Boot info at: 0x%lx\n\n", (UINT64)&gBootInfo);
    gNeoST->ConOut->SetAttribute(gNeoST->ConOut, EFI_WHITE);
    
    if (gDiagnostics) {
        /* Redraw the facts on a clean screen, then what was loaded */
        show_diagnostics();
        nx_print(L"Kernel: %ld bytes at 0x%lx, entry 0x%lx%s\n",
              (UINT64)kernel_size, gBootInfo.kernel_physical_base, kernel_entry,
              ((UINT64)kernel_size > gFreeFrom1MB) ? L"  (larger than the free space at 1 MB!)" : L"");
        if (gBootInfo.reserved[3] == NEOLYX_DESKTOP_MAGIC) {
            nx_print(L"Desktop: %ld bytes at 0x%lx\n", gBootInfo.reserved[2], gBootInfo.reserved[1]);
        } else {
            nx_print(L"Desktop: NOT loaded (\\EFI\\BOOT\\desktop.elf missing or invalid)\n");
        }
        nx_print(L"\n");
        /* Time to photograph the diagnostics before the kernel takes over */
        gNeoST->ConOut->SetAttribute(gNeoST->ConOut, EFI_YELLOW);
        nx_print(L"    Take a photo of this screen. Starting the kernel in 20 seconds...\n");
        gNeoST->ConOut->SetAttribute(gNeoST->ConOut, EFI_WHITE);
        gNeoBS->Stall(20000000);
    } else {
        /* Brief delay */
        gNeoBS->Stall(500000);
    }
    
    /* Jump to kernel - no return */
    jump_to_kernel(kernel_entry);
    
    /* Never reached */
    return EFI_SUCCESS;
}