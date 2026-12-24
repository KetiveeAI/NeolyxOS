/*
 * NeolyxOS UEFI loader library - device paths: of a file, and the partition in one
 *
 * A device path (UEFI 2.10, section 10) is a list of nodes, each with a
 * 4-byte header, closed by an end node. LoadImage wants the path of the
 * device followed by one file path node with the file name.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include <nxefi/nxefi.h>

#define NODE_HEADER_SIZE   4
#define MAX_DEVICE_PATH    4096   /* longer means damaged firmware data */

/* Length of the path without its end node, or 0 when it is not valid */
static UINTN device_path_length(const EFI_DEVICE_PATH_PROTOCOL *path, BOOLEAN *ok) {
    const UINT8 *p = (const UINT8 *)path;
    UINTN length = 0;

    *ok = FALSE;
    while (length < MAX_DEVICE_PATH) {
        UINT8 type = p[length];
        UINT8 subtype = p[length + 1];
        UINTN node = (UINTN)p[length + 2] | ((UINTN)p[length + 3] << 8);

        if (node < NODE_HEADER_SIZE) return 0;
        if (type == END_HARDWARE_DEVICE_PATH) {
            /* Anything but "end entire" would start a second path */
            if (subtype != END_ENTIRE_DEVICE_PATH_SUBTYPE) return 0;
            *ok = TRUE;
            return length;
        }
        length += node;
    }
    return 0;
}

EFI_STATUS nx_file_device_path(EFI_HANDLE device, const CHAR16 *path,
                               EFI_DEVICE_PATH_PROTOCOL **out) {
    EFI_DEVICE_PATH_PROTOCOL *device_path = NULL;
    EFI_STATUS status;
    UINT8 *buffer = NULL;
    BOOLEAN ok;

    if (!out) return EFI_INVALID_PARAMETER;
    *out = NULL;
    if (!device || !path || !path[0]) return EFI_INVALID_PARAMETER;
    if (!nx_bs) return EFI_NOT_READY;

    status = nx_bs->HandleProtocol(device, &nx_guid_device_path, (VOID **)&device_path);
    if (EFI_ERROR(status)) return status;
    if (!device_path) return EFI_NOT_FOUND;

    UINTN device_length = device_path_length(device_path, &ok);
    if (!ok) return EFI_COMPROMISED_DATA;

    UINTN name_size = (nx_strlen16(path) + 1) * sizeof(CHAR16);
    if (name_size > 0xFFFF - NODE_HEADER_SIZE) return EFI_INVALID_PARAMETER;
    UINTN node_size = NODE_HEADER_SIZE + name_size;

    status = nx_bs->AllocatePool(EfiLoaderData, device_length + node_size + NODE_HEADER_SIZE,
                                 (VOID **)&buffer);
    if (EFI_ERROR(status)) return status;
    if (!buffer) return EFI_OUT_OF_RESOURCES;

    nx_memcpy(buffer, device_path, device_length);

    UINT8 *node = buffer + device_length;
    node[0] = MEDIA_DEVICE_PATH;
    node[1] = MEDIA_FILEPATH_DP;
    node[2] = (UINT8)(node_size & 0xFF);
    node[3] = (UINT8)(node_size >> 8);
    nx_memcpy(node + NODE_HEADER_SIZE, path, name_size);

    node += node_size;
    node[0] = END_HARDWARE_DEVICE_PATH;
    node[1] = END_ENTIRE_DEVICE_PATH_SUBTYPE;
    node[2] = NODE_HEADER_SIZE;
    node[3] = 0;

    *out = (EFI_DEVICE_PATH_PROTOCOL *)buffer;
    return EFI_SUCCESS;
}

EFI_STATUS nx_partition_guid(EFI_HANDLE device, UINT8 guid[16]) {
    EFI_DEVICE_PATH_PROTOCOL *device_path = NULL;
    EFI_STATUS status;
    BOOLEAN ok;

    if (!guid) return EFI_INVALID_PARAMETER;
    nx_memset(guid, 0, 16);
    if (!device) return EFI_INVALID_PARAMETER;
    if (!nx_bs) return EFI_NOT_READY;

    status = nx_bs->HandleProtocol(device, &nx_guid_device_path, (VOID **)&device_path);
    if (EFI_ERROR(status)) return status;
    if (!device_path) return EFI_NOT_FOUND;

    UINTN length = device_path_length(device_path, &ok);
    if (!ok) return EFI_COMPROMISED_DATA;

    const UINT8 *p = (const UINT8 *)device_path;
    const UINT8 *drive = NULL;
    for (UINTN at = 0; at < length; at += (UINTN)p[at + 2] | ((UINTN)p[at + 3] << 8)) {
        if (p[at] == MEDIA_DEVICE_PATH && p[at + 1] == MEDIA_HARDDRIVE_DP) drive = p + at;
    }
    if (!drive) return EFI_NOT_FOUND;
    if (((UINTN)drive[2] | ((UINTN)drive[3] << 8)) != HARDDRIVE_DP_SIZE) return EFI_COMPROMISED_DATA;
    if (drive[HARDDRIVE_DP_SIGNATURE_TYPE] != SIGNATURE_TYPE_GUID) return EFI_NOT_FOUND;

    nx_memcpy(guid, drive + HARDDRIVE_DP_SIGNATURE, 16);
    return EFI_SUCCESS;
}
