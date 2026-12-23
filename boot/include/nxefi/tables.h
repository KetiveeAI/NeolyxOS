/*
 * NeolyxOS UEFI headers - System Table, Boot Services, Runtime Services
 *
 * Written from the UEFI Specification 2.10 (section 4 "EFI System Table",
 * section 7 "Services - Boot Services", section 8 "Services - Runtime
 * Services"). No third-party code.
 *
 * The tables keep the full field order of the specification, so every
 * offset is right; tests/host/nxefi_headers_test.c checks each one. Members
 * the loader never calls are plain pointers and cannot be called by mistake.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#ifndef NXEFI_TABLES_H
#define NXEFI_TABLES_H

#include "types.h"
#include "protocols.h"

/* Table signatures, as stored in EFI_TABLE_HEADER.Signature */
#define EFI_SYSTEM_TABLE_SIGNATURE     0x5453595320494249ULL   /* "IBI SYST" */
#define EFI_BOOT_SERVICES_SIGNATURE    0x56524553544F4F42ULL   /* "BOOTSERV" */
#define EFI_RUNTIME_SERVICES_SIGNATURE 0x56524553544E5552ULL   /* "RUNTSERV" */

/* ============ Memory services (7.2) ============ */

typedef enum {
    AllocateAnyPages   = 0,
    AllocateMaxAddress = 1,
    AllocateAddress    = 2,
    MaxAllocateType    = 3
} EFI_ALLOCATE_TYPE;

typedef struct {
    UINT32               Type;
    /* 4 bytes of padding */
    EFI_PHYSICAL_ADDRESS PhysicalStart;
    EFI_VIRTUAL_ADDRESS  VirtualStart;
    UINT64               NumberOfPages;
    UINT64               Attribute;
} EFI_MEMORY_DESCRIPTOR;

/* ============ Event and timer services (7.1) ============ */

#define EVT_TIMER        0x80000000U
#define TPL_APPLICATION  ((EFI_TPL)4)

typedef enum {
    TimerCancel   = 0,
    TimerPeriodic = 1,
    TimerRelative = 2
} EFI_TIMER_DELAY;

/* ============ Protocol handler services (7.3) ============ */

typedef enum {
    AllHandles       = 0,
    ByRegisterNotify = 1,
    ByProtocol       = 2
} EFI_LOCATE_SEARCH_TYPE;

/* ============ Boot Services table (4.4) ============ */

typedef struct {
    EFI_TABLE_HEADER Hdr;

    /* Task priority */
    VOID *RaiseTPL;
    VOID *RestoreTPL;

    /* Memory */
    EFI_STATUS (EFIAPI *AllocatePages)(EFI_ALLOCATE_TYPE Type, EFI_MEMORY_TYPE MemoryType,
                                       UINTN Pages, EFI_PHYSICAL_ADDRESS *Memory);
    EFI_STATUS (EFIAPI *FreePages)(EFI_PHYSICAL_ADDRESS Memory, UINTN Pages);
    EFI_STATUS (EFIAPI *GetMemoryMap)(UINTN *MemoryMapSize, EFI_MEMORY_DESCRIPTOR *MemoryMap,
                                      UINTN *MapKey, UINTN *DescriptorSize,
                                      UINT32 *DescriptorVersion);
    EFI_STATUS (EFIAPI *AllocatePool)(EFI_MEMORY_TYPE PoolType, UINTN Size, VOID **Buffer);
    EFI_STATUS (EFIAPI *FreePool)(VOID *Buffer);

    /* Events and timers */
    EFI_STATUS (EFIAPI *CreateEvent)(UINT32 Type, EFI_TPL NotifyTpl, VOID *NotifyFunction,
                                     VOID *NotifyContext, EFI_EVENT *Event);
    EFI_STATUS (EFIAPI *SetTimer)(EFI_EVENT Event, EFI_TIMER_DELAY Type, UINT64 TriggerTime);
    EFI_STATUS (EFIAPI *WaitForEvent)(UINTN NumberOfEvents, EFI_EVENT *Event, UINTN *Index);
    VOID *SignalEvent;
    EFI_STATUS (EFIAPI *CloseEvent)(EFI_EVENT Event);
    VOID *CheckEvent;

    /* Protocol handlers */
    VOID *InstallProtocolInterface;
    VOID *ReinstallProtocolInterface;
    VOID *UninstallProtocolInterface;
    EFI_STATUS (EFIAPI *HandleProtocol)(EFI_HANDLE Handle, EFI_GUID *Protocol, VOID **Interface);
    VOID *Reserved;
    VOID *RegisterProtocolNotify;
    VOID *LocateHandle;
    VOID *LocateDevicePath;
    VOID *InstallConfigurationTable;

    /* Images */
    EFI_STATUS (EFIAPI *LoadImage)(BOOLEAN BootPolicy, EFI_HANDLE ParentImageHandle,
                                   EFI_DEVICE_PATH_PROTOCOL *DevicePath, VOID *SourceBuffer,
                                   UINTN SourceSize, EFI_HANDLE *ImageHandle);
    EFI_STATUS (EFIAPI *StartImage)(EFI_HANDLE ImageHandle, UINTN *ExitDataSize, CHAR16 **ExitData);
    VOID *Exit;
    EFI_STATUS (EFIAPI *UnloadImage)(EFI_HANDLE ImageHandle);
    EFI_STATUS (EFIAPI *ExitBootServices)(EFI_HANDLE ImageHandle, UINTN MapKey);

    /* Miscellaneous */
    VOID *GetNextMonotonicCount;
    EFI_STATUS (EFIAPI *Stall)(UINTN Microseconds);
    VOID *SetWatchdogTimer;

    /* Drivers */
    VOID *ConnectController;
    VOID *DisconnectController;

    /* Open and close protocols */
    VOID *OpenProtocol;
    VOID *CloseProtocol;
    VOID *OpenProtocolInformation;

    /* Library services */
    VOID *ProtocolsPerHandle;
    EFI_STATUS (EFIAPI *LocateHandleBuffer)(EFI_LOCATE_SEARCH_TYPE SearchType, EFI_GUID *Protocol,
                                            VOID *SearchKey, UINTN *NoHandles, EFI_HANDLE **Buffer);
    EFI_STATUS (EFIAPI *LocateProtocol)(EFI_GUID *Protocol, VOID *Registration, VOID **Interface);
    VOID *InstallMultipleProtocolInterfaces;
    VOID *UninstallMultipleProtocolInterfaces;

    /* 32-bit CRC and memory helpers */
    VOID *CalculateCrc32;
    VOID *CopyMem;
    VOID *SetMem;
    VOID *CreateEventEx;
} EFI_BOOT_SERVICES;

/* ============ Runtime Services table (4.5) ============ */

typedef enum {
    EfiResetCold             = 0,
    EfiResetWarm             = 1,
    EfiResetShutdown         = 2,
    EfiResetPlatformSpecific = 3
} EFI_RESET_TYPE;

typedef struct {
    EFI_TABLE_HEADER Hdr;

    /* Time */
    VOID *GetTime;
    VOID *SetTime;
    VOID *GetWakeupTime;
    VOID *SetWakeupTime;

    /* Virtual memory */
    VOID *SetVirtualAddressMap;
    VOID *ConvertPointer;

    /* Variables */
    VOID *GetVariable;
    VOID *GetNextVariableName;
    VOID *SetVariable;

    /* Miscellaneous */
    VOID *GetNextHighMonotonicCount;
    VOID (EFIAPI *ResetSystem)(EFI_RESET_TYPE ResetType, EFI_STATUS ResetStatus,
                               UINTN DataSize, VOID *ResetData);
    VOID *UpdateCapsule;
    VOID *QueryCapsuleCapabilities;
    VOID *QueryVariableInfo;
} EFI_RUNTIME_SERVICES;

/* ============ Configuration table and System Table (4.3, 4.6) ============ */

typedef struct {
    EFI_GUID VendorGuid;
    VOID    *VendorTable;
} EFI_CONFIGURATION_TABLE;

typedef struct EFI_SYSTEM_TABLE {
    EFI_TABLE_HEADER                 Hdr;
    CHAR16                          *FirmwareVendor;
    UINT32                           FirmwareRevision;
    /* 4 bytes of padding */
    EFI_HANDLE                       ConsoleInHandle;
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *ConIn;
    EFI_HANDLE                       ConsoleOutHandle;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *ConOut;
    EFI_HANDLE                       StandardErrorHandle;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *StdErr;
    EFI_RUNTIME_SERVICES            *RuntimeServices;
    EFI_BOOT_SERVICES               *BootServices;
    UINTN                            NumberOfTableEntries;
    EFI_CONFIGURATION_TABLE         *ConfigurationTable;
} EFI_SYSTEM_TABLE;

#endif /* NXEFI_TABLES_H */
