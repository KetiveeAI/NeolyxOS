/*
 * NeolyxOS host test: the UEFI loader library in boot/lib/
 *
 * Runs the library on the host with a small fake firmware: print formats and
 * console chunks, memory and string functions, table checks at start-up and
 * the device path of a file, with failing and damaged firmware answers.
 *
 * gcc -std=gnu11 -O1 -Wall -Wextra -fshort-wchar -fsanitize=address,undefined -DNXEFI_HOST_TEST \
 *     -Iboot/include tests/host/nxefi_lib_test.c boot/lib/nx_init.c boot/lib/nx_print.c \
 *     boot/lib/nx_mem.c boot/lib/nx_devpath.c -o /tmp/nxefi_lib_test && /tmp/nxefi_lib_test
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include <nxefi/nxefi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;

#define CHECK(condition) do { \
    checks++; \
    if (!(condition)) { printf("FAIL line %d: %s\n", __LINE__, #condition); failures++; } \
} while (0)

/* ============ Fake firmware ============ */

static CHAR16 console[4096];
static UINTN console_length, console_calls, console_longest;
static EFI_STATUS console_status = EFI_SUCCESS;

static EFI_STATUS EFIAPI fake_output(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This, CHAR16 *s) {
    UINTN n = nx_strlen16(s);
    (void)This;
    console_calls++;
    if (n > console_longest) console_longest = n;
    for (UINTN i = 0; i < n && console_length < 4095; i++) console[console_length++] = s[i];
    console[console_length] = 0;
    return console_status;
}

static UINT8 fake_path[64];
static EFI_STATUS handle_status = EFI_SUCCESS, pool_status = EFI_SUCCESS;

static EFI_STATUS EFIAPI fake_handle_protocol(EFI_HANDLE handle, EFI_GUID *guid, VOID **interface) {
    (void)handle;
    if (EFI_ERROR(handle_status)) return handle_status;
    if (nx_memcmp(guid, &nx_guid_device_path, sizeof(*guid)) != 0) return EFI_UNSUPPORTED;
    *interface = fake_path;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI fake_allocate_pool(EFI_MEMORY_TYPE type, UINTN size, VOID **buffer) {
    (void)type;
    if (EFI_ERROR(pool_status)) return pool_status;
    *buffer = malloc(size);   /* exact size: ASan sees any overrun */
    return *buffer ? EFI_SUCCESS : EFI_OUT_OF_RESOURCES;
}

static EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL fake_con_out;
static EFI_BOOT_SERVICES fake_bs;
static EFI_RUNTIME_SERVICES fake_rt;
static EFI_SYSTEM_TABLE fake_st;

static void console_clear(void) { console_length = console_calls = console_longest = 0; console[0] = 0; }

/* ============ Tests ============ */

static void test_init(void) {
    CHECK(nx_print(L"too early") == EFI_NOT_READY);
    CHECK(nx_efi_init(NULL) == EFI_INVALID_PARAMETER);
    CHECK(nx_efi_init(&fake_st) == EFI_INVALID_PARAMETER);
    fake_st.BootServices = &fake_bs;
    fake_st.RuntimeServices = &fake_rt;
    fake_st.ConOut = &fake_con_out;
    CHECK(nx_efi_init(&fake_st) == EFI_INCOMPATIBLE_VERSION);
    fake_st.Hdr.Signature = EFI_SYSTEM_TABLE_SIGNATURE;
    fake_bs.Hdr.Signature = EFI_BOOT_SERVICES_SIGNATURE;
    CHECK(nx_efi_init(&fake_st) == EFI_INCOMPATIBLE_VERSION);
    CHECK(nx_st == NULL && nx_bs == NULL && nx_rt == NULL);
    fake_rt.Hdr.Signature = EFI_RUNTIME_SERVICES_SIGNATURE;
    CHECK(nx_efi_init(&fake_st) == EFI_SUCCESS);
    CHECK(nx_st == &fake_st && nx_bs == &fake_bs && nx_rt == &fake_rt);

    fake_con_out.OutputString = fake_output;
    fake_bs.HandleProtocol = fake_handle_protocol;
    fake_bs.AllocatePool = fake_allocate_pool;
}

#define FORMAT(want, ...) do { \
    CHAR16 text[256]; \
    UINTN n = nx_snprint(text, 256, __VA_ARGS__); \
    CHECK(nx_strcmp16(text, want) == 0); \
    CHECK(n == nx_strlen16(want)); \
} while (0)

static void test_formats(void) {
    FORMAT(L"plain", L"plain");
    FORMAT(L"a b", L"a %s", L"b");
    FORMAT(L"ascii", L"%a", "ascii");
    FORMAT(L"(null) (null)", L"%s %a", NULL, NULL);
    FORMAT(L"0 -1 2147483647 -2147483648", L"%d %d %d %d", 0, -1, 2147483647, (-2147483647 - 1));
    FORMAT(L"4294967295", L"%u", 0xFFFFFFFFU);
    FORMAT(L"18446744073709551615", L"%lu", ~0ULL);
    FORMAT(L"-9223372036854775808", L"%ld", (INT64)(1ULL << 63));
    FORMAT(L"BEEF 123456789ABCDEF 0", L"%x %lx %x", 0xBEEFU, 0x123456789ABCDEFULL, 0U);
    FORMAT(L"0000000000001000", L"%p", (VOID *)0x1000);
    FORMAT(L"[  5%] [100%]", L"[%3d%%] [%3d%%]", 5, 100);
    FORMAT(L"00042 -0042    -42", L"%05d %05d %6d", 42, -42, -42);
    FORMAT(L"   ab", L"%5s", L"ab");
    FORMAT(L"Not Found", L"%r", EFI_NOT_FOUND);
    FORMAT(L"status 0x80000000000000FF", L"%r", NXEFI_ERROR_CODE(255));
    FORMAT(L"x", L"%c", L'x');
    /* Unknown and unfinished formats are shown, not followed */
    FORMAT(L"%q 1", L"%q %d", 1);
    FORMAT(L"end %", L"end %");
    FORMAT(L"end %5l", L"end %5l");
    CHECK(nx_status_name(NXEFI_ERROR_CODE(200)) == NULL);

    /* A width is limited to 256 characters */
    CHAR16 wide[400];
    CHECK(nx_snprint(wide, 400, L"%99999999999999999999d", 1) == 256);

    /* Cut to fit, always ended with 0, and the full length returned */
    CHAR16 small[5] = { 'z', 'z', 'z', 'z', 'z' };
    CHECK(nx_snprint(small, 5, L"%d", 1234567) == 7);
    CHECK(nx_strcmp16(small, L"1234") == 0);
    CHECK(nx_snprint(small, 1, L"abc") == 3 && small[0] == 0);
    CHECK(nx_snprint(small, 0, L"abc") == 0);
    CHECK(nx_snprint(NULL, 5, L"abc") == 0);
}

static void test_console(void) {
    console_clear();
    CHECK(nx_print(L"one\ntwo %d\n", 2) == EFI_SUCCESS);
    CHECK(nx_strcmp16(console, L"one\r\ntwo 2\r\n") == 0);
    CHECK(console_calls == 1);

    /* Longer than one chunk: nothing lost, no chunk above 127 characters */
    CHAR16 text[1001];
    for (int i = 0; i < 1000; i++) text[i] = (CHAR16)(L'a' + i % 26);
    text[1000] = 0;
    console_clear();
    CHECK(nx_print(L"%s", text) == EFI_SUCCESS);
    CHECK(nx_strcmp16(console, text) == 0);
    CHECK(console_longest == 127);

    console_clear();
    CHECK(nx_print(L"") == EFI_SUCCESS && console_calls == 0);
    CHECK(nx_print(NULL) == EFI_INVALID_PARAMETER);
    console_status = EFI_DEVICE_ERROR;
    CHECK(nx_print(L"x") == EFI_DEVICE_ERROR);
    console_status = EFI_SUCCESS;
}

static void test_memory(void) {
    UINT8 a[64], b[64];
    for (int i = 0; i < 64; i++) a[i] = (UINT8)i;
    CHECK(nx_memcpy(b, a, 64) == b && memcmp(a, b, 64) == 0);
    /* Overlap in both directions, against the C library */
    for (UINTN from = 0; from < 16; from++) {
        for (UINTN to = 0; to < 16; to++) {
            UINT8 mine[64], libc[64];
            memcpy(mine, a, 64);
            memcpy(libc, a, 64);
            nx_memcpy(mine + to, mine + from, 40);
            memmove(libc + to, libc + from, 40);
            CHECK(memcmp(mine, libc, 64) == 0);
        }
    }
    nx_memset(b, 0xAB, 63);
    CHECK(b[0] == 0xAB && b[62] == 0xAB && b[63] == 63);
    nx_memset(b, 0, 0);
    CHECK(b[0] == 0xAB);
    CHECK(nx_memcmp("abc", "abc", 3) == 0 && nx_memcmp("abc", "abd", 3) < 0);
    CHECK(nx_memcmp("\xff", "\x01", 1) > 0 && nx_memcmp("a", "b", 0) == 0);

    CHAR16 s[4];
    CHECK(nx_strcpy16(s, 4, L"abc") == TRUE && nx_strcmp16(s, L"abc") == 0);
    CHECK(nx_strcpy16(s, 4, L"abcd") == FALSE && nx_strcmp16(s, L"abc") == 0);
    CHECK(nx_strcpy16(s, 4, NULL) == FALSE && s[0] == 0);
    CHECK(nx_strcpy16(s, 0, L"a") == FALSE && nx_strcpy16(NULL, 4, L"a") == FALSE);
    CHECK(nx_strcmp16(L"a", L"b") < 0 && nx_strcmp16(L"ab", L"a") > 0);
    CHECK(nx_strlen16(L"") == 0 && nx_strlen16(NULL) == 0);
}

static void test_partition_guid(void) {
    UINT8 guid[16], zero[16] = {0};
    EFI_HANDLE device = &fake_path;
    /* A controller node, the hard drive node, the end node */
    UINT8 path[6 + 42 + 4] = { 1, 1, 6, 0, 0x11, 0x22, 4, 1, 42, 0 };
    UINT8 *drive = path + 6;
    for (int i = 0; i < 16; i++) drive[24 + i] = (UINT8)(0xA0 + i);
    drive[40] = 2;
    drive[41] = 2;
    memcpy(path + 48, "\x7F\xFF\x04\x00", 4);

    memcpy(fake_path, path, sizeof(path));
    CHECK(nx_partition_guid(device, guid) == EFI_SUCCESS && memcmp(guid, drive + 24, 16) == 0);
    CHECK(nx_partition_guid(NULL, guid) == EFI_INVALID_PARAMETER && memcmp(guid, zero, 16) == 0);
    CHECK(nx_partition_guid(device, NULL) == EFI_INVALID_PARAMETER);

    fake_path[6 + 41] = 1;  /* an MBR partition: a 4-byte signature, not a GUID */
    CHECK(nx_partition_guid(device, guid) == EFI_NOT_FOUND && memcmp(guid, zero, 16) == 0);
    fake_path[6 + 41] = 2;
    fake_path[7] = 3;       /* a CD-ROM node, no hard drive */
    CHECK(nx_partition_guid(device, guid) == EFI_NOT_FOUND);

    /* A hard drive node too short to hold a GUID */
    static const UINT8 cut[] = { 4, 1, 8, 0, 0, 0, 0, 0, 0x7F, 0xFF, 4, 0 };
    memcpy(fake_path, cut, sizeof(cut));
    CHECK(nx_partition_guid(device, guid) == EFI_COMPROMISED_DATA && memcmp(guid, zero, 16) == 0);
    memset(fake_path, 0, sizeof(fake_path));    /* node length 0 */
    CHECK(nx_partition_guid(device, guid) == EFI_COMPROMISED_DATA);
    handle_status = EFI_UNSUPPORTED;
    CHECK(nx_partition_guid(device, guid) == EFI_UNSUPPORTED);
    handle_status = EFI_SUCCESS;
}

static void test_device_path(void) {
    /* A 6-byte node, then the end node */
    static const UINT8 good[] = { 1, 1, 6, 0, 0x11, 0x22, 0x7F, 0xFF, 4, 0 };
    static const UINT8 want[] = { 1, 1, 6, 0, 0x11, 0x22,
                                  4, 4, 10, 0, '\\', 0, 'a', 0, 0, 0,
                                  0x7F, 0xFF, 4, 0 };
    EFI_DEVICE_PATH_PROTOCOL *out = NULL;
    EFI_HANDLE device = &fake_path;

    memcpy(fake_path, good, sizeof(good));
    CHECK(nx_file_device_path(device, L"\\a", &out) == EFI_SUCCESS);
    CHECK(out && memcmp(out, want, sizeof(want)) == 0);
    free(out);

    CHECK(nx_file_device_path(NULL, L"\\a", &out) == EFI_INVALID_PARAMETER && out == NULL);
    CHECK(nx_file_device_path(device, L"", &out) == EFI_INVALID_PARAMETER);
    CHECK(nx_file_device_path(device, NULL, &out) == EFI_INVALID_PARAMETER);
    CHECK(nx_file_device_path(device, L"\\a", NULL) == EFI_INVALID_PARAMETER);
    handle_status = EFI_UNSUPPORTED;
    CHECK(nx_file_device_path(device, L"\\a", &out) == EFI_UNSUPPORTED);
    handle_status = EFI_SUCCESS;
    pool_status = EFI_OUT_OF_RESOURCES;
    CHECK(nx_file_device_path(device, L"\\a", &out) == EFI_OUT_OF_RESOURCES && out == NULL);
    pool_status = EFI_SUCCESS;

    fake_path[2] = 0;       /* node length 0 would loop for ever */
    CHECK(nx_file_device_path(device, L"\\a", &out) == EFI_COMPROMISED_DATA);
    memcpy(fake_path, good, sizeof(good));
    fake_path[7] = 0x01;    /* "end of this instance": a second path follows */
    CHECK(nx_file_device_path(device, L"\\a", &out) == EFI_COMPROMISED_DATA);
    memcpy(fake_path, good, sizeof(good));
    fake_path[3] = 0xFF;    /* a node longer than any real path */
    CHECK(nx_file_device_path(device, L"\\a", &out) == EFI_COMPROMISED_DATA);
}

int main(void) {
    test_init();
    test_formats();
    test_console();
    test_memory();
    test_device_path();
    test_partition_guid();
    printf("%d checks, %d failures\n", checks, failures);
    printf("RESULT: %s\n", failures ? "FAIL" : "PASS");
    return failures != 0;
}
