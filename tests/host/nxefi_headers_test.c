/*
 * NeolyxOS host test: the UEFI headers in boot/include/nxefi/
 *
 * Checks the size of every table and the offset of every member against the
 * UEFI Specification 2.10 (x86-64: pointers and UINTN are 8 bytes). A wrong
 * offset would make the loader call the wrong firmware function.
 *
 * gcc -std=gnu11 -O1 -Wall -Wextra -fshort-wchar -Iboot/include \
 *     tests/host/nxefi_headers_test.c -o /tmp/nxefi_headers_test && /tmp/nxefi_headers_test
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include <nxefi/nxefi.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

static int failures, checks;

static void check(const char *what, size_t got, size_t want) {
    checks++;
    if (got != want) {
        printf("FAIL %s: %zu, specification says %zu\n", what, got, want);
        failures++;
    }
}

#define SIZE(type, want)           check("sizeof " #type, sizeof(type), want)
#define OFFSET(type, member, want) check(#type "." #member, offsetof(type, member), want)

static void check_types(void) {
    SIZE(UINTN, 8); SIZE(INTN, 8); SIZE(BOOLEAN, 1); SIZE(CHAR16, 2); SIZE(EFI_STATUS, 8);
    SIZE(EFI_HANDLE, 8); SIZE(EFI_EVENT, 8); SIZE(EFI_TPL, 8); SIZE(EFI_GUID, 16);
    SIZE(EFI_PHYSICAL_ADDRESS, 8);
    SIZE(EFI_TABLE_HEADER, 24);
    OFFSET(EFI_TABLE_HEADER, Signature, 0); OFFSET(EFI_TABLE_HEADER, Revision, 8);
    OFFSET(EFI_TABLE_HEADER, HeaderSize, 12); OFFSET(EFI_TABLE_HEADER, CRC32, 16);
    /* Enumerations are passed and stored as 32-bit values */
    SIZE(EFI_ALLOCATE_TYPE, 4); SIZE(EFI_MEMORY_TYPE, 4); SIZE(EFI_TIMER_DELAY, 4);
    SIZE(EFI_LOCATE_SEARCH_TYPE, 4); SIZE(EFI_RESET_TYPE, 4); SIZE(EFI_GRAPHICS_PIXEL_FORMAT, 4);
}

static void check_system_table(void) {
    SIZE(EFI_SYSTEM_TABLE, 120);
    OFFSET(EFI_SYSTEM_TABLE, FirmwareVendor, 24);
    OFFSET(EFI_SYSTEM_TABLE, FirmwareRevision, 32);
    OFFSET(EFI_SYSTEM_TABLE, ConsoleInHandle, 40);
    OFFSET(EFI_SYSTEM_TABLE, ConIn, 48);
    OFFSET(EFI_SYSTEM_TABLE, ConsoleOutHandle, 56);
    OFFSET(EFI_SYSTEM_TABLE, ConOut, 64);
    OFFSET(EFI_SYSTEM_TABLE, StandardErrorHandle, 72);
    OFFSET(EFI_SYSTEM_TABLE, StdErr, 80);
    OFFSET(EFI_SYSTEM_TABLE, RuntimeServices, 88);
    OFFSET(EFI_SYSTEM_TABLE, BootServices, 96);
    OFFSET(EFI_SYSTEM_TABLE, NumberOfTableEntries, 104);
    OFFSET(EFI_SYSTEM_TABLE, ConfigurationTable, 112);
    SIZE(EFI_CONFIGURATION_TABLE, 24);
    OFFSET(EFI_CONFIGURATION_TABLE, VendorTable, 16);
}

static void check_boot_services(void) {
    SIZE(EFI_BOOT_SERVICES, 376);
    OFFSET(EFI_BOOT_SERVICES, RaiseTPL, 24);
    OFFSET(EFI_BOOT_SERVICES, RestoreTPL, 32);
    OFFSET(EFI_BOOT_SERVICES, AllocatePages, 40);
    OFFSET(EFI_BOOT_SERVICES, FreePages, 48);
    OFFSET(EFI_BOOT_SERVICES, GetMemoryMap, 56);
    OFFSET(EFI_BOOT_SERVICES, AllocatePool, 64);
    OFFSET(EFI_BOOT_SERVICES, FreePool, 72);
    OFFSET(EFI_BOOT_SERVICES, CreateEvent, 80);
    OFFSET(EFI_BOOT_SERVICES, SetTimer, 88);
    OFFSET(EFI_BOOT_SERVICES, WaitForEvent, 96);
    OFFSET(EFI_BOOT_SERVICES, SignalEvent, 104);
    OFFSET(EFI_BOOT_SERVICES, CloseEvent, 112);
    OFFSET(EFI_BOOT_SERVICES, CheckEvent, 120);
    OFFSET(EFI_BOOT_SERVICES, InstallProtocolInterface, 128);
    OFFSET(EFI_BOOT_SERVICES, ReinstallProtocolInterface, 136);
    OFFSET(EFI_BOOT_SERVICES, UninstallProtocolInterface, 144);
    OFFSET(EFI_BOOT_SERVICES, HandleProtocol, 152);
    OFFSET(EFI_BOOT_SERVICES, Reserved, 160);
    OFFSET(EFI_BOOT_SERVICES, RegisterProtocolNotify, 168);
    OFFSET(EFI_BOOT_SERVICES, LocateHandle, 176);
    OFFSET(EFI_BOOT_SERVICES, LocateDevicePath, 184);
    OFFSET(EFI_BOOT_SERVICES, InstallConfigurationTable, 192);
    OFFSET(EFI_BOOT_SERVICES, LoadImage, 200);
    OFFSET(EFI_BOOT_SERVICES, StartImage, 208);
    OFFSET(EFI_BOOT_SERVICES, Exit, 216);
    OFFSET(EFI_BOOT_SERVICES, UnloadImage, 224);
    OFFSET(EFI_BOOT_SERVICES, ExitBootServices, 232);
    OFFSET(EFI_BOOT_SERVICES, GetNextMonotonicCount, 240);
    OFFSET(EFI_BOOT_SERVICES, Stall, 248);
    OFFSET(EFI_BOOT_SERVICES, SetWatchdogTimer, 256);
    OFFSET(EFI_BOOT_SERVICES, ConnectController, 264);
    OFFSET(EFI_BOOT_SERVICES, DisconnectController, 272);
    OFFSET(EFI_BOOT_SERVICES, OpenProtocol, 280);
    OFFSET(EFI_BOOT_SERVICES, CloseProtocol, 288);
    OFFSET(EFI_BOOT_SERVICES, OpenProtocolInformation, 296);
    OFFSET(EFI_BOOT_SERVICES, ProtocolsPerHandle, 304);
    OFFSET(EFI_BOOT_SERVICES, LocateHandleBuffer, 312);
    OFFSET(EFI_BOOT_SERVICES, LocateProtocol, 320);
    OFFSET(EFI_BOOT_SERVICES, InstallMultipleProtocolInterfaces, 328);
    OFFSET(EFI_BOOT_SERVICES, UninstallMultipleProtocolInterfaces, 336);
    OFFSET(EFI_BOOT_SERVICES, CalculateCrc32, 344);
    OFFSET(EFI_BOOT_SERVICES, CopyMem, 352);
    OFFSET(EFI_BOOT_SERVICES, SetMem, 360);
    OFFSET(EFI_BOOT_SERVICES, CreateEventEx, 368);
    SIZE(EFI_MEMORY_DESCRIPTOR, 40);
    OFFSET(EFI_MEMORY_DESCRIPTOR, PhysicalStart, 8);
    OFFSET(EFI_MEMORY_DESCRIPTOR, VirtualStart, 16);
    OFFSET(EFI_MEMORY_DESCRIPTOR, NumberOfPages, 24);
    OFFSET(EFI_MEMORY_DESCRIPTOR, Attribute, 32);
}

static void check_runtime_services(void) {
    SIZE(EFI_RUNTIME_SERVICES, 136);
    OFFSET(EFI_RUNTIME_SERVICES, GetTime, 24);
    OFFSET(EFI_RUNTIME_SERVICES, SetTime, 32);
    OFFSET(EFI_RUNTIME_SERVICES, GetWakeupTime, 40);
    OFFSET(EFI_RUNTIME_SERVICES, SetWakeupTime, 48);
    OFFSET(EFI_RUNTIME_SERVICES, SetVirtualAddressMap, 56);
    OFFSET(EFI_RUNTIME_SERVICES, ConvertPointer, 64);
    OFFSET(EFI_RUNTIME_SERVICES, GetVariable, 72);
    OFFSET(EFI_RUNTIME_SERVICES, GetNextVariableName, 80);
    OFFSET(EFI_RUNTIME_SERVICES, SetVariable, 88);
    OFFSET(EFI_RUNTIME_SERVICES, GetNextHighMonotonicCount, 96);
    OFFSET(EFI_RUNTIME_SERVICES, ResetSystem, 104);
    OFFSET(EFI_RUNTIME_SERVICES, UpdateCapsule, 112);
    OFFSET(EFI_RUNTIME_SERVICES, QueryCapsuleCapabilities, 120);
    OFFSET(EFI_RUNTIME_SERVICES, QueryVariableInfo, 128);
}

static void check_protocols(void) {
    SIZE(EFI_INPUT_KEY, 4);
    OFFSET(EFI_INPUT_KEY, UnicodeChar, 2);
    SIZE(EFI_SIMPLE_TEXT_INPUT_PROTOCOL, 24);
    OFFSET(EFI_SIMPLE_TEXT_INPUT_PROTOCOL, ReadKeyStroke, 8);
    OFFSET(EFI_SIMPLE_TEXT_INPUT_PROTOCOL, WaitForKey, 16);

    SIZE(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL, 80);
    OFFSET(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL, OutputString, 8);
    OFFSET(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL, TestString, 16);
    OFFSET(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL, QueryMode, 24);
    OFFSET(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL, SetMode, 32);
    OFFSET(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL, SetAttribute, 40);
    OFFSET(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL, ClearScreen, 48);
    OFFSET(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL, SetCursorPosition, 56);
    OFFSET(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL, EnableCursor, 64);
    OFFSET(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL, Mode, 72);

    SIZE(EFI_GRAPHICS_OUTPUT_PROTOCOL, 32);
    OFFSET(EFI_GRAPHICS_OUTPUT_PROTOCOL, SetMode, 8);
    OFFSET(EFI_GRAPHICS_OUTPUT_PROTOCOL, Blt, 16);
    OFFSET(EFI_GRAPHICS_OUTPUT_PROTOCOL, Mode, 24);
    SIZE(EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE, 40);
    OFFSET(EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE, Mode, 4);
    OFFSET(EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE, Info, 8);
    OFFSET(EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE, SizeOfInfo, 16);
    OFFSET(EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE, FrameBufferBase, 24);
    OFFSET(EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE, FrameBufferSize, 32);
    SIZE(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION, 36);
    OFFSET(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION, HorizontalResolution, 4);
    OFFSET(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION, VerticalResolution, 8);
    OFFSET(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION, PixelFormat, 12);
    OFFSET(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION, PixelInformation, 16);
    OFFSET(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION, PixelsPerScanLine, 32);
    SIZE(EFI_GRAPHICS_OUTPUT_BLT_PIXEL, 4);
    OFFSET(EFI_GRAPHICS_OUTPUT_BLT_PIXEL, Green, 1);
    OFFSET(EFI_GRAPHICS_OUTPUT_BLT_PIXEL, Red, 2);

    SIZE(EFI_DEVICE_PATH_PROTOCOL, 4);
    SIZE(EFI_LOADED_IMAGE_PROTOCOL, 96);
    OFFSET(EFI_LOADED_IMAGE_PROTOCOL, ParentHandle, 8);
    OFFSET(EFI_LOADED_IMAGE_PROTOCOL, SystemTable, 16);
    OFFSET(EFI_LOADED_IMAGE_PROTOCOL, DeviceHandle, 24);
    OFFSET(EFI_LOADED_IMAGE_PROTOCOL, FilePath, 32);
    OFFSET(EFI_LOADED_IMAGE_PROTOCOL, LoadOptionsSize, 48);
    OFFSET(EFI_LOADED_IMAGE_PROTOCOL, LoadOptions, 56);
    OFFSET(EFI_LOADED_IMAGE_PROTOCOL, ImageBase, 64);
    OFFSET(EFI_LOADED_IMAGE_PROTOCOL, ImageSize, 72);
    OFFSET(EFI_LOADED_IMAGE_PROTOCOL, ImageCodeType, 80);
    OFFSET(EFI_LOADED_IMAGE_PROTOCOL, ImageDataType, 84);
    OFFSET(EFI_LOADED_IMAGE_PROTOCOL, Unload, 88);

    SIZE(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL, 16);
    OFFSET(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL, OpenVolume, 8);
    SIZE(EFI_FILE_PROTOCOL, 120);
    OFFSET(EFI_FILE_PROTOCOL, Open, 8);
    OFFSET(EFI_FILE_PROTOCOL, Close, 16);
    OFFSET(EFI_FILE_PROTOCOL, Delete, 24);
    OFFSET(EFI_FILE_PROTOCOL, Read, 32);
    OFFSET(EFI_FILE_PROTOCOL, Write, 40);
    OFFSET(EFI_FILE_PROTOCOL, GetPosition, 48);
    OFFSET(EFI_FILE_PROTOCOL, SetPosition, 56);
    OFFSET(EFI_FILE_PROTOCOL, GetInfo, 64);
    OFFSET(EFI_FILE_PROTOCOL, SetInfo, 72);
    OFFSET(EFI_FILE_PROTOCOL, Flush, 80);
    SIZE(EFI_TIME, 16);
    OFFSET(EFI_TIME, Nanosecond, 8);
    OFFSET(EFI_FILE_INFO, FileSize, 8);
    OFFSET(EFI_FILE_INFO, PhysicalSize, 16);
    OFFSET(EFI_FILE_INFO, CreateTime, 24);
    OFFSET(EFI_FILE_INFO, LastAccessTime, 40);
    OFFSET(EFI_FILE_INFO, ModificationTime, 56);
    OFFSET(EFI_FILE_INFO, Attribute, 72);
    OFFSET(EFI_FILE_INFO, FileName, 80);
}

/* GUIDs as the specification prints them */
static void check_guid(const char *name, EFI_GUID g, const char *want) {
    char text[40];
    snprintf(text, sizeof(text), "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             g.Data1, g.Data2, g.Data3, g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
             g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
    checks++;
    if (strcmp(text, want) != 0) {
        printf("FAIL %s: %s, specification says %s\n", name, text, want);
        failures++;
    }
}

static void check_values(void) {
    check_guid("loaded image", (EFI_GUID)EFI_LOADED_IMAGE_PROTOCOL_GUID, "5b1b31a1-9562-11d2-8e3f-00a0c969723b");
    check_guid("device path", (EFI_GUID)EFI_DEVICE_PATH_PROTOCOL_GUID, "09576e91-6d3f-11d2-8e39-00a0c969723b");
    check_guid("file system", (EFI_GUID)EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID, "964e5b22-6459-11d2-8e39-00a0c969723b");
    check_guid("file info", (EFI_GUID)EFI_FILE_INFO_ID, "09576e92-6d3f-11d2-8e39-00a0c969723b");
    check_guid("graphics output", (EFI_GUID)EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID, "9042a9de-23dc-4a38-96fb-7aded080516a");
    check_guid("ACPI 2.0", (EFI_GUID)EFI_ACPI_20_TABLE_GUID, "8868e871-e4f1-11d3-bc22-0080c73c8881");
    check_guid("ACPI 1.0", (EFI_GUID)ACPI_10_TABLE_GUID, "eb9d2d30-2d88-11d3-9a16-0090273fc14d");

    check("EFI_COMPROMISED_DATA", EFI_COMPROMISED_DATA, 0x8000000000000021ULL);
    check("EFI_NOT_FOUND", EFI_NOT_FOUND, 0x800000000000000EULL);
    check("EFI_ERROR(success)", EFI_ERROR(EFI_SUCCESS), 0);
    check("EFI_ERROR(warning)", EFI_ERROR(1), 0);
    check("EFI_ERROR(error)", EFI_ERROR(EFI_NOT_FOUND), 1);
    check("EfiLoaderData", EfiLoaderData, 2);
    check("EfiConventionalMemory", EfiConventionalMemory, 7);
    check("AllocateAddress", AllocateAddress, 2);
    check("TimerRelative", TimerRelative, 2);
    check("ByProtocol", ByProtocol, 2);

    /* The signatures are the names in ASCII */
    check("system table signature", EFI_SYSTEM_TABLE_SIGNATURE, *(const UINT64 *)(const void *)"IBI SYST");
    check("boot services signature", EFI_BOOT_SERVICES_SIGNATURE, *(const UINT64 *)(const void *)"BOOTSERV");
    check("runtime services signature", EFI_RUNTIME_SERVICES_SIGNATURE, *(const UINT64 *)(const void *)"RUNTSERV");
}

int main(void) {
    check_types();
    check_system_table();
    check_boot_services();
    check_runtime_services();
    check_protocols();
    check_values();
    printf("%d checks, %d failures\n", checks, failures);
    printf("RESULT: %s\n", failures ? "FAIL" : "PASS");
    return failures != 0;
}
