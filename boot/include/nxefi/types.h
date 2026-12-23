/*
 * NeolyxOS UEFI headers - base types and status codes
 *
 * Written from the UEFI Specification 2.10 (section 2.3.1 "Data Types" and
 * appendix D "Status Codes"). No third-party code. x86-64 only.
 *
 * Every program that includes these headers must be compiled with
 * -fshort-wchar, so that L"text" is UCS-2, the UEFI string format.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#ifndef NXEFI_TYPES_H
#define NXEFI_TYPES_H

#if !defined(__x86_64__)
#error "nxefi supports x86-64 only"
#endif

_Static_assert(sizeof(__WCHAR_TYPE__) == 2, "compile with -fshort-wchar: UEFI strings are UCS-2");

typedef __UINT8_TYPE__   UINT8;
typedef __UINT16_TYPE__  UINT16;
typedef __UINT32_TYPE__  UINT32;
typedef __UINT64_TYPE__  UINT64;
typedef __INT8_TYPE__    INT8;
typedef __INT16_TYPE__   INT16;
typedef __INT32_TYPE__   INT32;
typedef __INT64_TYPE__   INT64;

/* Native width: 64 bits on x86-64 */
typedef UINT64           UINTN;
typedef INT64            INTN;

typedef UINT8            BOOLEAN;
typedef char             CHAR8;
typedef __WCHAR_TYPE__   CHAR16;
typedef void             VOID;

typedef UINTN            EFI_STATUS;
typedef VOID            *EFI_HANDLE;
typedef VOID            *EFI_EVENT;
typedef UINTN            EFI_TPL;
typedef UINT64           EFI_PHYSICAL_ADDRESS;
typedef UINT64           EFI_VIRTUAL_ADDRESS;

#ifndef NULL
#define NULL  ((VOID *)0)
#endif
#define TRUE  ((BOOLEAN)1)
#define FALSE ((BOOLEAN)0)

/*
 * UEFI on x86-64 uses the Microsoft x64 calling convention (section 2.3.4).
 * With this attribute on every firmware function pointer and on the entry
 * point, GCC emits that convention itself; no call wrapper is needed.
 */
#define EFIAPI __attribute__((ms_abi))

typedef struct {
    UINT32 Data1;
    UINT16 Data2;
    UINT16 Data3;
    UINT8  Data4[8];
} EFI_GUID;

/* ============ Status codes (appendix D) ============ */

/* Errors have the top bit set; warnings do not. */
#define NXEFI_ERROR_BIT        0x8000000000000000ULL
#define NXEFI_ERROR_CODE(n)    ((EFI_STATUS)(NXEFI_ERROR_BIT | (n)))
#define EFI_ERROR(status)      (((EFI_STATUS)(status) & NXEFI_ERROR_BIT) != 0)

#define EFI_SUCCESS                 ((EFI_STATUS)0)
#define EFI_LOAD_ERROR              NXEFI_ERROR_CODE(1)
#define EFI_INVALID_PARAMETER       NXEFI_ERROR_CODE(2)
#define EFI_UNSUPPORTED             NXEFI_ERROR_CODE(3)
#define EFI_BAD_BUFFER_SIZE         NXEFI_ERROR_CODE(4)
#define EFI_BUFFER_TOO_SMALL        NXEFI_ERROR_CODE(5)
#define EFI_NOT_READY               NXEFI_ERROR_CODE(6)
#define EFI_DEVICE_ERROR            NXEFI_ERROR_CODE(7)
#define EFI_WRITE_PROTECTED         NXEFI_ERROR_CODE(8)
#define EFI_OUT_OF_RESOURCES        NXEFI_ERROR_CODE(9)
#define EFI_VOLUME_CORRUPTED        NXEFI_ERROR_CODE(10)
#define EFI_VOLUME_FULL             NXEFI_ERROR_CODE(11)
#define EFI_NO_MEDIA                NXEFI_ERROR_CODE(12)
#define EFI_MEDIA_CHANGED           NXEFI_ERROR_CODE(13)
#define EFI_NOT_FOUND               NXEFI_ERROR_CODE(14)
#define EFI_ACCESS_DENIED           NXEFI_ERROR_CODE(15)
#define EFI_NO_RESPONSE             NXEFI_ERROR_CODE(16)
#define EFI_NO_MAPPING              NXEFI_ERROR_CODE(17)
#define EFI_TIMEOUT                 NXEFI_ERROR_CODE(18)
#define EFI_NOT_STARTED             NXEFI_ERROR_CODE(19)
#define EFI_ALREADY_STARTED         NXEFI_ERROR_CODE(20)
#define EFI_ABORTED                 NXEFI_ERROR_CODE(21)
#define EFI_INCOMPATIBLE_VERSION    NXEFI_ERROR_CODE(25)
#define EFI_SECURITY_VIOLATION      NXEFI_ERROR_CODE(26)
#define EFI_CRC_ERROR               NXEFI_ERROR_CODE(27)
#define EFI_END_OF_FILE             NXEFI_ERROR_CODE(31)
#define EFI_COMPROMISED_DATA        NXEFI_ERROR_CODE(33)

/* ============ Header at the start of every UEFI table (4.2) ============ */

typedef struct {
    UINT64 Signature;
    UINT32 Revision;
    UINT32 HeaderSize;
    UINT32 CRC32;
    UINT32 Reserved;
} EFI_TABLE_HEADER;

#endif /* NXEFI_TYPES_H */
