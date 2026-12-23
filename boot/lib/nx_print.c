/*
 * NeolyxOS UEFI loader library - formatted text output
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include <nxefi/nxefi.h>

typedef __builtin_va_list nx_va_list;

/* Where formatted characters go: a buffer, or ConOut in chunks */
typedef struct {
    CHAR16    *buffer;
    UINTN      capacity;   /* characters, with the final 0 */
    UINTN      used;       /* characters now in the buffer */
    UINTN      total;      /* characters of the full text */
    BOOLEAN    console;    /* flush to ConOut when full; "\n" becomes CR LF */
    EFI_STATUS status;     /* first ConOut error */
} nx_out;

static VOID out_flush(nx_out *out) {
    if (out->used == 0) return;
    out->buffer[out->used] = 0;
    EFI_STATUS status = nx_st->ConOut->OutputString(nx_st->ConOut, out->buffer);
    if (EFI_ERROR(status) && !EFI_ERROR(out->status)) out->status = status;
    out->used = 0;
}

static VOID out_raw(nx_out *out, CHAR16 c) {
    out->total++;
    if (out->console && out->used + 1 >= out->capacity) out_flush(out);
    if (out->used + 1 < out->capacity) out->buffer[out->used++] = c;
}

static VOID out_char(nx_out *out, CHAR16 c) {
    if (out->console && c == CHAR_LINEFEED) out_raw(out, CHAR_CARRIAGE_RETURN);
    out_raw(out, c);
}

static VOID out_pad(nx_out *out, UINTN length, UINTN width, CHAR16 pad) {
    for (; length < width; length++) out_char(out, pad);
}

static VOID out_string(nx_out *out, const CHAR16 *s, UINTN width) {
    if (!s) s = L"(null)";
    out_pad(out, nx_strlen16(s), width, L' ');
    while (*s) out_char(out, *s++);
}

static VOID out_ascii(nx_out *out, const CHAR8 *s, UINTN width) {
    UINTN n = 0;
    if (!s) s = "(null)";
    while (s[n]) n++;
    out_pad(out, n, width, L' ');
    while (*s) out_char(out, (CHAR16)(UINT8)*s++);
}

static VOID out_number(nx_out *out, UINT64 value, UINT32 base, BOOLEAN negative,
                       UINTN width, BOOLEAN zero_pad) {
    CHAR16 digits[20];   /* 2^64 - 1 has 20 decimal digits */
    UINTN n = 0;
    do {
        UINT32 digit = (UINT32)(value % base);
        digits[n++] = (CHAR16)(digit < 10 ? L'0' + digit : L'A' + digit - 10);
        value /= base;
    } while (value);

    UINTN length = n + (negative ? 1 : 0);
    if (!zero_pad) out_pad(out, length, width, L' ');
    if (negative) out_char(out, L'-');
    if (zero_pad) out_pad(out, length, width, L'0');
    while (n) out_char(out, digits[--n]);
}

const CHAR16 *nx_status_name(EFI_STATUS status) {
    switch (status) {
        case EFI_SUCCESS:              return L"Success";
        case EFI_LOAD_ERROR:           return L"Load Error";
        case EFI_INVALID_PARAMETER:    return L"Invalid Parameter";
        case EFI_UNSUPPORTED:          return L"Unsupported";
        case EFI_BAD_BUFFER_SIZE:      return L"Bad Buffer Size";
        case EFI_BUFFER_TOO_SMALL:     return L"Buffer Too Small";
        case EFI_NOT_READY:            return L"Not Ready";
        case EFI_DEVICE_ERROR:         return L"Device Error";
        case EFI_WRITE_PROTECTED:      return L"Write Protected";
        case EFI_OUT_OF_RESOURCES:     return L"Out of Resources";
        case EFI_VOLUME_CORRUPTED:     return L"Volume Corrupt";
        case EFI_VOLUME_FULL:          return L"Volume Full";
        case EFI_NO_MEDIA:             return L"No Media";
        case EFI_MEDIA_CHANGED:        return L"Media Changed";
        case EFI_NOT_FOUND:            return L"Not Found";
        case EFI_ACCESS_DENIED:        return L"Access Denied";
        case EFI_NO_RESPONSE:          return L"No Response";
        case EFI_NO_MAPPING:           return L"No Mapping";
        case EFI_TIMEOUT:              return L"Time Out";
        case EFI_NOT_STARTED:          return L"Not Started";
        case EFI_ALREADY_STARTED:      return L"Already Started";
        case EFI_ABORTED:              return L"Aborted";
        case EFI_INCOMPATIBLE_VERSION: return L"Incompatible Version";
        case EFI_SECURITY_VIOLATION:   return L"Security Violation";
        case EFI_CRC_ERROR:            return L"CRC Error";
        case EFI_END_OF_FILE:          return L"End of File";
        case EFI_COMPROMISED_DATA:     return L"Compromised Data";
        default:                       return NULL;
    }
}

static VOID out_status(nx_out *out, EFI_STATUS status, UINTN width) {
    const CHAR16 *name = nx_status_name(status);
    if (name) {
        out_string(out, name, width);
    } else {
        out_string(out, L"status 0x", 0);
        out_number(out, status, 16, FALSE, 0, FALSE);
    }
}

#define NX_MAX_WIDTH 256   /* no field is wider, whatever the format says */

static VOID out_format(nx_out *out, const CHAR16 *format, nx_va_list args) {
    while (*format) {
        if (*format != L'%') {
            out_char(out, *format++);
            continue;
        }

        const CHAR16 *start = format++;
        BOOLEAN zero_pad = FALSE, is_long = FALSE;
        UINTN width = 0;
        if (*format == L'0') {
            zero_pad = TRUE;
            format++;
        }
        while (*format >= L'0' && *format <= L'9') {
            width = width * 10 + (UINTN)(*format++ - L'0');
            if (width > NX_MAX_WIDTH) width = NX_MAX_WIDTH;
        }
        if (*format == L'l') {
            is_long = TRUE;
            format++;
        }

        switch (*format) {
            case L'd': {
                INT64 v = is_long ? __builtin_va_arg(args, INT64) : __builtin_va_arg(args, INT32);
                /* 0 - (UINT64)v is also right for the smallest number */
                out_number(out, v < 0 ? 0 - (UINT64)v : (UINT64)v, 10, v < 0, width, zero_pad);
                break;
            }
            case L'u':
            case L'x': {
                UINT64 v = is_long ? __builtin_va_arg(args, UINT64) : __builtin_va_arg(args, UINT32);
                out_number(out, v, *format == L'x' ? 16 : 10, FALSE, width, zero_pad);
                break;
            }
            case L'p':
                out_number(out, (UINT64)__builtin_va_arg(args, VOID *), 16, FALSE, 16, TRUE);
                break;
            case L's':
                out_string(out, __builtin_va_arg(args, const CHAR16 *), width);
                break;
            case L'a':
                out_ascii(out, __builtin_va_arg(args, const CHAR8 *), width);
                break;
            case L'c':
                out_char(out, (CHAR16)__builtin_va_arg(args, int));
                break;
            case L'r':
                out_status(out, __builtin_va_arg(args, EFI_STATUS), width);
                break;
            case L'%':
                out_char(out, L'%');
                break;
            default:
                /* Unknown, or the text ends inside a format: show it as it is */
                while (start < format) out_char(out, *start++);
                if (*format == 0) return;
                out_char(out, *format);
                break;
        }
        format++;
    }
}

EFI_STATUS nx_print(const CHAR16 *format, ...) {
    CHAR16 chunk[128];
    nx_out out = { chunk, sizeof(chunk) / sizeof(chunk[0]), 0, 0, TRUE, EFI_SUCCESS };
    nx_va_list args;

    if (!format) return EFI_INVALID_PARAMETER;
    if (!nx_st || !nx_st->ConOut) return EFI_NOT_READY;

    __builtin_va_start(args, format);
    out_format(&out, format, args);
    __builtin_va_end(args);
    out_flush(&out);
    return out.status;
}

UINTN nx_snprint(CHAR16 *buffer, UINTN capacity, const CHAR16 *format, ...) {
    nx_out out = { buffer, capacity, 0, 0, FALSE, EFI_SUCCESS };
    nx_va_list args;

    if (!buffer || capacity == 0) return 0;
    buffer[0] = 0;
    if (!format) return 0;

    __builtin_va_start(args, format);
    out_format(&out, format, args);
    __builtin_va_end(args);
    buffer[out.used] = 0;
    return out.total;
}
