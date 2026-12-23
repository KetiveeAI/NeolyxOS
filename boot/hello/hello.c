/*
 * NeolyxOS - "hello" UEFI program: the smallest user of our own loader build
 *
 * Prints one line with every print format, checks that the firmware
 * relocated the image correctly for the address it was loaded at, and
 * returns to its caller. Test program only; it is not on the boot image.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include <nxefi/nxefi.h>

/* Data that holds addresses: each one needs a base relocation */
static const CHAR16 *const words[] = { L"alpha", L"beta", L"gamma", NULL };
static UINT32 number = 0x4E454F58;
static UINT32 *number_pointer = &number;
static EFI_STATUS (*function_pointer)(EFI_SYSTEM_TABLE *) = nx_efi_init;
static UINT8 zeroed[8192];

static BOOLEAN relocations_are_right(const EFI_LOADED_IMAGE_PROTOCOL *image) {
    /* RIP-relative addresses are right wherever the image runs */
    UINT64 start = (UINT64)image->ImageBase, end = start + image->ImageSize;

    if (number_pointer != &number || *number_pointer != 0x4E454F58) return FALSE;
    if (function_pointer != nx_efi_init) return FALSE;
    if ((UINT64)&number < start || (UINT64)&number >= end) return FALSE;
    for (UINTN i = 0; i < 3; i++) {
        if ((UINT64)words[i] < start || (UINT64)words[i] >= end) return FALSE;
    }
    if (nx_strcmp16(words[0], L"alpha") != 0 || nx_strcmp16(words[2], L"gamma") != 0) return FALSE;
    return words[3] == NULL;
}

static BOOLEAN bss_is_zero(void) {
    for (UINTN i = 0; i < sizeof(zeroed); i++) {
        if (zeroed[i] != 0) return FALSE;
    }
    return TRUE;
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE image_handle, EFI_SYSTEM_TABLE *system_table) {
    EFI_LOADED_IMAGE_PROTOCOL *image = NULL;

    EFI_STATUS status = nx_efi_init(system_table);
    if (EFI_ERROR(status)) return status;

    status = nx_bs->HandleProtocol(image_handle, &nx_guid_loaded_image, (VOID **)&image);
    if (EFI_ERROR(status) || !image) {
        nx_print(L"[HELLO] FAIL: no loaded image protocol: %r\n", status);
        return EFI_ERROR(status) ? status : EFI_NOT_FOUND;
    }

    nx_print(L"[HELLO] formats: %s %a %d %u %5d|%05u %x %lx %p %r %c %%\n", words[1], "ascii",
             -42, 4000000000U, -7, 42U, 0xBEEFU, 0x123456789ABCDEFULL, (VOID *)0x1000,
             EFI_NOT_FOUND, L'z');
    nx_print(L"[HELLO] image at 0x%lx, %lu bytes\n", (UINT64)image->ImageBase, image->ImageSize);

    if (!relocations_are_right(image)) {
        nx_print(L"[HELLO] FAIL: wrong relocation\n");
        return EFI_LOAD_ERROR;
    }
    if (!bss_is_zero()) {
        nx_print(L"[HELLO] FAIL: .bss is not zero\n");
        return EFI_LOAD_ERROR;
    }
    nx_print(L"[HELLO] PASS\n");
    return EFI_SUCCESS;
}
