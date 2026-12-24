/*
 * NeolyxOS UEFI loader library (boot/lib/)
 *
 * The few functions the loader needs around Boot Services. From scratch, no
 * third-party code.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#ifndef NXEFI_NXLIB_H
#define NXEFI_NXLIB_H

#include "types.h"
#include "tables.h"

/* ============ Start-up (nx_init.c) ============ */

/* Set by nx_efi_init(); NULL before. Not valid after ExitBootServices. */
extern EFI_SYSTEM_TABLE     *nx_st;
extern EFI_BOOT_SERVICES    *nx_bs;
extern EFI_RUNTIME_SERVICES *nx_rt;

/* The GUIDs in guids.h as objects. Not const: UEFI takes EFI_GUID *. */
extern EFI_GUID nx_guid_loaded_image;
extern EFI_GUID nx_guid_device_path;
extern EFI_GUID nx_guid_simple_file_system;
extern EFI_GUID nx_guid_file_info;
extern EFI_GUID nx_guid_graphics_output;

/*
 * Check the System Table the firmware passed to the entry point and store
 * it with its Boot and Runtime Services in the globals above. Call it first.
 * Returns EFI_INVALID_PARAMETER for a missing table and
 * EFI_INCOMPATIBLE_VERSION for a wrong table signature.
 */
EFI_STATUS nx_efi_init(EFI_SYSTEM_TABLE *system_table);

/* ============ Text output (nx_print.c) ============ */

/*
 * Formatted output to ConOut. "\n" is written as CR LF. Formats:
 *   %s  UCS-2 string    %a  ASCII string    %c  one character
 *   %d  signed   %u  unsigned   %x  hexadecimal (upper case)
 *   %p  pointer (16 hexadecimal digits)
 *   %r  EFI_STATUS by name    %%  a percent sign
 * An 'l' before d, u or x takes a 64-bit argument (32-bit without it). A
 * width pads on the left with spaces, or with zeros when it starts with 0
 * (%3d, %016lx). An unknown format is printed as it stands.
 */
EFI_STATUS nx_print(const CHAR16 *format, ...);

/*
 * The same into a buffer of 'capacity' characters. Always ends the text with
 * 0 and cuts it to fit; returns the length the full text needs (without the
 * 0). "\n" stays "\n" here.
 */
UINTN nx_snprint(CHAR16 *buffer, UINTN capacity, const CHAR16 *format, ...);

/* Name of a status code, or NULL when it has none here */
const CHAR16 *nx_status_name(EFI_STATUS status);

/* ============ Memory and strings (nx_mem.c) ============ */

/* Copy 'size' bytes; the areas may overlap */
VOID *nx_memcpy(VOID *dest, const VOID *src, UINTN size);
VOID *nx_memset(VOID *dest, UINT8 value, UINTN size);
/* 0 when equal, else the difference of the first two bytes that differ */
INTN  nx_memcmp(const VOID *a, const VOID *b, UINTN size);

UINTN nx_strlen16(const CHAR16 *s);
INTN  nx_strcmp16(const CHAR16 *a, const CHAR16 *b);
/*
 * Copy a string into a buffer of 'capacity' characters. Returns FALSE, with
 * the text cut to fit and ended with 0, when it is too long.
 */
BOOLEAN nx_strcpy16(CHAR16 *dest, UINTN capacity, const CHAR16 *src);

/* ============ Device paths (nx_devpath.c) ============ */

/*
 * Build the device path of the file 'path' on 'device', for LoadImage.
 * The caller frees *out with nx_bs->FreePool.
 */
EFI_STATUS nx_file_device_path(EFI_HANDLE device, const CHAR16 *path,
                               EFI_DEVICE_PATH_PROTOCOL **out);

/*
 * The GUID of the GPT partition 'device' is, 16 bytes in on-disk order.
 * EFI_NOT_FOUND when the device is not a GPT partition (a whole disk, or an
 * MBR partition). On any error 'guid' is all zeros.
 */
EFI_STATUS nx_partition_guid(EFI_HANDLE device, UINT8 guid[16]);

#endif /* NXEFI_NXLIB_H */
