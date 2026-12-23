/*
 * NeolyxOS UEFI loader library - start-up and GUID objects
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include <nxefi/nxefi.h>

EFI_SYSTEM_TABLE     *nx_st = NULL;
EFI_BOOT_SERVICES    *nx_bs = NULL;
EFI_RUNTIME_SERVICES *nx_rt = NULL;

EFI_GUID nx_guid_loaded_image       = EFI_LOADED_IMAGE_PROTOCOL_GUID;
EFI_GUID nx_guid_device_path        = EFI_DEVICE_PATH_PROTOCOL_GUID;
EFI_GUID nx_guid_simple_file_system = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
EFI_GUID nx_guid_file_info          = EFI_FILE_INFO_ID;
EFI_GUID nx_guid_graphics_output    = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;

EFI_STATUS nx_efi_init(EFI_SYSTEM_TABLE *system_table) {
    if (!system_table || !system_table->BootServices || !system_table->RuntimeServices) {
        return EFI_INVALID_PARAMETER;
    }
    if (system_table->Hdr.Signature != EFI_SYSTEM_TABLE_SIGNATURE ||
        system_table->BootServices->Hdr.Signature != EFI_BOOT_SERVICES_SIGNATURE ||
        system_table->RuntimeServices->Hdr.Signature != EFI_RUNTIME_SERVICES_SIGNATURE) {
        return EFI_INCOMPATIBLE_VERSION;
    }
    nx_st = system_table;
    nx_bs = system_table->BootServices;
    nx_rt = system_table->RuntimeServices;
    return EFI_SUCCESS;
}
