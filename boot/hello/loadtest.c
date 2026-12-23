/*
 * NeolyxOS - load test for our own PE images (runs under OVMF)
 *
 * Starts \hello.efi from the boot volume at different addresses:
 *   1. at its preferred address, which must be free;
 *   2. with the preferred range allocated first, so the firmware has to
 *      load it somewhere else and relocate it;
 *   3. a second copy while another one is loaded.
 * hello.efi checks its own relocations each time. Ends with one
 * "[LOADTEST] RESULT:" line and switches the machine off.
 * See scripts/qemu_efi_hello_test.sh.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include <nxefi/nxefi.h>

#define MAX_FILE (1024 * 1024)

static EFI_HANDLE self;

static EFI_STATUS read_hello(VOID **data, UINTN *size) {
    EFI_LOADED_IMAGE_PROTOCOL *image = NULL;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs = NULL;
    EFI_FILE_PROTOCOL *root = NULL, *file = NULL;

    EFI_STATUS status = nx_bs->HandleProtocol(self, &nx_guid_loaded_image, (VOID **)&image);
    if (EFI_ERROR(status)) return status;
    status = nx_bs->HandleProtocol(image->DeviceHandle, &nx_guid_simple_file_system, (VOID **)&fs);
    if (EFI_ERROR(status)) return status;
    status = fs->OpenVolume(fs, &root);
    if (EFI_ERROR(status)) return status;
    status = root->Open(root, &file, L"\\hello.efi", EFI_FILE_MODE_READ, 0);
    if (!EFI_ERROR(status)) {
        *size = MAX_FILE;
        status = nx_bs->AllocatePool(EfiLoaderData, *size, data);
        if (!EFI_ERROR(status)) status = file->Read(file, size, *data);
        file->Close(file);
    }
    root->Close(root);
    return status;
}

/* Preferred address and size, from the PE header elf2pe wrote */
static BOOLEAN read_preferred(const UINT8 *pe, UINTN size, UINT64 *base, UINT32 *image_size) {
    UINT32 header;
    if (size < 512 || pe[0] != 'M' || pe[1] != 'Z') return FALSE;
    nx_memcpy(&header, pe + 60, sizeof(header));
    if (header > 128) return FALSE;
    nx_memcpy(base, pe + header + 24 + 24, sizeof(*base));
    nx_memcpy(image_size, pe + header + 24 + 56, sizeof(*image_size));
    return TRUE;
}

static BOOLEAN run(const CHAR16 *name, VOID *data, UINTN size, EFI_HANDLE *handle, UINT64 *address) {
    EFI_LOADED_IMAGE_PROTOCOL *image = NULL;

    nx_print(L"[LOADTEST] %s\n", name);
    EFI_STATUS status = nx_bs->LoadImage(FALSE, self, NULL, data, size, handle);
    if (EFI_ERROR(status)) {
        nx_print(L"[LOADTEST] LoadImage: %r\n", status);
        return FALSE;
    }
    status = nx_bs->HandleProtocol(*handle, &nx_guid_loaded_image, (VOID **)&image);
    if (EFI_ERROR(status)) return FALSE;
    *address = (UINT64)image->ImageBase;
    /* An application is unloaded when it returns */
    status = nx_bs->StartImage(*handle, NULL, NULL);
    if (EFI_ERROR(status)) nx_print(L"[LOADTEST] hello returned: %r\n", status);
    return !EFI_ERROR(status);
}

static BOOLEAN test(void) {
    VOID *data = NULL;
    UINTN size = 0;
    UINT64 base = 0, at = 0, other = 0;
    UINT32 image_size = 0;
    EFI_HANDLE first, second;
    EFI_LOADED_IMAGE_PROTOCOL *image = NULL;

    EFI_STATUS status = read_hello(&data, &size);
    if (EFI_ERROR(status) || !read_preferred(data, size, &base, &image_size)) {
        nx_print(L"[LOADTEST] cannot read hello.efi: %r\n", status);
        return FALSE;
    }
    nx_print(L"[LOADTEST] preferred address 0x%lx, %u bytes\n", base, image_size);

    if (!run(L"1: preferred range free", data, size, &first, &at)) return FALSE;
    if (at != base) {
        nx_print(L"[LOADTEST] expected the preferred address, got 0x%lx\n", at);
        return FALSE;
    }

    EFI_PHYSICAL_ADDRESS range = base;
    UINTN pages = (image_size + 4095) / 4096;
    status = nx_bs->AllocatePages(AllocateAddress, EfiLoaderData, pages, &range);
    if (EFI_ERROR(status)) {
        nx_print(L"[LOADTEST] cannot allocate the preferred range: %r\n", status);
        return FALSE;
    }
    if (!run(L"2: preferred range in use", data, size, &first, &at)) return FALSE;
    if (at == base) {
        nx_print(L"[LOADTEST] the image was not moved\n");
        return FALSE;
    }

    /* Keep one copy loaded, so the next one needs yet another address */
    status = nx_bs->LoadImage(FALSE, self, NULL, data, size, &first);
    if (EFI_ERROR(status)) return FALSE;
    status = nx_bs->HandleProtocol(first, &nx_guid_loaded_image, (VOID **)&image);
    if (EFI_ERROR(status)) return FALSE;
    if (!run(L"3: second copy", data, size, &second, &other)) return FALSE;
    if (other == (UINT64)image->ImageBase || other == base) return FALSE;
    nx_bs->UnloadImage(first);
    nx_bs->FreePages(range, pages);
    nx_bs->FreePool(data);
    return TRUE;
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE image_handle, EFI_SYSTEM_TABLE *system_table) {
    EFI_STATUS status = nx_efi_init(system_table);
    if (EFI_ERROR(status)) return status;
    self = image_handle;
    nx_print(L"[LOADTEST] RESULT: %a\n", test() ? "PASS" : "FAIL");
    nx_rt->ResetSystem(EfiResetShutdown, EFI_SUCCESS, 0, NULL);
    return EFI_ABORTED;
}
