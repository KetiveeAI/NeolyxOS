/*
 * NeolyxOS - elf2pe: turn a linked ELF into a UEFI application (PE32+)
 *
 * Host tool of the loader build (boot/nxefi.mk). Input: a static
 * position-independent x86-64 ELF linked with boot/nxefi.ld. Output: a PE32+
 * image with the same sections and a real .reloc section, so the firmware
 * relocates it like any other PE image and it needs no start-up code.
 *
 * Usage: elf2pe [--image-base ADDRESS] input.elf output.efi
 *   --image-base  preferred load address, a multiple of 64 KB. The default,
 *                 0, lets the firmware choose the place.
 *
 * The input is not trusted: every offset and size is checked, and anything
 * the tool does not fully understand is refused with a message. It writes no
 * date and no path, so the same input always gives the same file.
 *
 * Written from the ELF-64 and System V x86-64 ABI documents and the
 * Microsoft PE/COFF specification. No third-party code.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============ ELF ============ */

#define ELF_HEADER_SIZE     64
#define ELF_SECTION_SIZE    64
#define ELF_RELA_SIZE       24

#define ELF_TYPE_DYN        3
#define ELF_MACHINE_X86_64  62

#define SECTION_PROGBITS    1
#define SECTION_STRTAB      3
#define SECTION_RELA        4
#define SECTION_HASH        5
#define SECTION_DYNAMIC     6
#define SECTION_NOBITS      8
#define SECTION_DYNSYM      11
#define SECTION_GNU_HASH    0x6FFFFFF6u

#define FLAG_WRITE          0x1u
#define FLAG_ALLOC          0x2u
#define FLAG_EXEC           0x4u
#define FLAG_TLS            0x400u

#define RELOC_RELATIVE      8      /* R_X86_64_RELATIVE */

/* ============ PE ============ */

#define PAGE                0x1000u
#define FILE_ALIGN          0x200u
#define DOS_HEADER_SIZE     64u
#define COFF_HEADER_SIZE    24u    /* with the "PE\0\0" signature */
#define OPT_HEADER_SIZE     240u   /* PE32+ with 16 data directories */
#define PE_SECTION_SIZE     40u
#define PE_DIR_RELOC        5u     /* index of the base relocation directory */

#define PE_CODE             0x60000020u   /* code, execute, read */
#define PE_RODATA           0x40000040u   /* initialised data, read */
#define PE_DATA             0xC0000040u   /* initialised data, read, write */
#define PE_BSS              0xC0000080u   /* uninitialised data, read, write */
#define PE_RELOC            0x42000040u   /* initialised data, discardable, read */

#define PE_REL_DIR64        10u

#define MAX_SECTIONS        16
#define MAX_IMAGE           0x40000000u   /* 1 GB: far above any loader */
#define MAX_INPUT           (256u * 1024 * 1024)

typedef struct {
    char           name[9];
    uint32_t       rva;
    uint32_t       size;       /* in memory */
    uint32_t       file_size;  /* 0 for .bss */
    const uint8_t *data;
    uint32_t       flags;      /* PE characteristics */
    uint32_t       raw;        /* offset in the PE file */
} section_t;

typedef struct {
    uint32_t rva;
    uint64_t target;           /* address in the image the 8 bytes must hold */
} reloc_t;

typedef struct {
    char  *text;
    size_t size;
} error_t;

static bool refuse(error_t *err, const char *format, ...) {
    va_list args;
    va_start(args, format);
    vsnprintf(err->text, err->size, format, args);
    va_end(args);
    return false;
}

/* Little-endian access; the file may be unaligned */
static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)get16(p) | (uint32_t)get16(p + 2) << 16; }
static uint64_t get64(const uint8_t *p) { return (uint64_t)get32(p) | (uint64_t)get32(p + 4) << 32; }
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, v & 0xFFFF); put16(p + 2, v >> 16); }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }

static uint32_t align_up(uint32_t v, uint32_t to) { return (v + to - 1) & ~(to - 1); }

/* True when [offset, offset + length) lies inside a file of 'size' bytes */
static bool in_file(uint64_t offset, uint64_t length, size_t size) {
    return offset <= size && length <= size - offset;
}

/* ============ Reading the ELF ============ */

typedef struct {
    const uint8_t *file;
    size_t         size;
    const uint8_t *headers;    /* section headers */
    unsigned       count;
    const char    *names;
    uint64_t       names_size;
    uint64_t       entry;

    section_t      sections[MAX_SECTIONS];
    unsigned       section_count;
    reloc_t       *relocs;
    size_t         reloc_count;
} image_t;

static bool read_header(image_t *img, error_t *err) {
    const uint8_t *f = img->file;

    if (img->size < ELF_HEADER_SIZE || memcmp(f, "\177ELF", 4) != 0) {
        return refuse(err, "not an ELF file");
    }
    if (f[4] != 2 || f[5] != 1 || f[6] != 1) {
        return refuse(err, "not a 64-bit little-endian ELF");
    }
    if (get16(f + 18) != ELF_MACHINE_X86_64) {
        return refuse(err, "machine %u is not x86-64", get16(f + 18));
    }
    if (get16(f + 16) != ELF_TYPE_DYN) {
        return refuse(err, "ELF type %u is not position-independent (link with -pie)", get16(f + 16));
    }
    img->entry = get64(f + 24);

    uint64_t offset = get64(f + 40);
    img->count = get16(f + 60);
    unsigned names_index = get16(f + 62);
    if (get16(f + 58) != ELF_SECTION_SIZE || img->count == 0 ||
        !in_file(offset, (uint64_t)img->count * ELF_SECTION_SIZE, img->size)) {
        return refuse(err, "bad section header table");
    }
    img->headers = f + offset;

    if (names_index >= img->count) return refuse(err, "bad section name table index");
    const uint8_t *names = img->headers + names_index * ELF_SECTION_SIZE;
    uint64_t names_offset = get64(names + 24);
    img->names_size = get64(names + 32);
    if (get32(names + 4) != SECTION_STRTAB || img->names_size == 0 ||
        !in_file(names_offset, img->names_size, img->size) ||
        f[names_offset + img->names_size - 1] != 0) {
        return refuse(err, "bad section name table");
    }
    img->names = (const char *)f + names_offset;
    return true;
}

static bool add_section(image_t *img, const char *name, const uint8_t *h, error_t *err) {
    uint32_t type = get32(h + 4);
    uint64_t flags = get64(h + 8), addr = get64(h + 16);
    uint64_t offset = get64(h + 24), size = get64(h + 32);
    bool write = flags & FLAG_WRITE, exec = flags & FLAG_EXEC;

    if (write && exec) return refuse(err, "section %s is writable and executable", name);
    if (flags & FLAG_TLS) return refuse(err, "section %s is thread-local", name);
    if (type == SECTION_NOBITS && !write) {
        return refuse(err, "section %s has no file data but is not writable", name);
    }
    if (strlen(name) == 0 || strlen(name) > 8) {
        return refuse(err, "section name '%s' does not fit in a PE header (1 to 8 characters)", name);
    }
    if (addr % PAGE != 0) return refuse(err, "section %s is not 4 KB aligned", name);
    if (addr < PAGE) return refuse(err, "section %s overlaps the page of the PE headers", name);
    if (addr > MAX_IMAGE || size > MAX_IMAGE - addr) {
        return refuse(err, "section %s ends beyond the 1 GB image limit", name);
    }
    if (type == SECTION_PROGBITS && !in_file(offset, size, img->size)) {
        return refuse(err, "section %s lies outside the file", name);
    }
    if (img->section_count == MAX_SECTIONS - 1) return refuse(err, "too many sections");
    if (img->section_count > 0) {
        const section_t *last = &img->sections[img->section_count - 1];
        if (addr < (uint64_t)last->rva + last->size) {
            return refuse(err, "section %s overlaps %s or comes before it", name, last->name);
        }
    }

    section_t *s = &img->sections[img->section_count++];
    memset(s, 0, sizeof(*s));
    memcpy(s->name, name, strlen(name));
    s->rva = (uint32_t)addr;
    s->size = (uint32_t)size;
    if (type == SECTION_PROGBITS) {
        s->file_size = (uint32_t)size;
        s->data = img->file + offset;
    }
    s->flags = exec ? PE_CODE : !write ? PE_RODATA : type == SECTION_NOBITS ? PE_BSS : PE_DATA;
    return true;
}

static bool read_sections(image_t *img, error_t *err) {
    for (unsigned i = 0; i < img->count; i++) {
        const uint8_t *h = img->headers + i * ELF_SECTION_SIZE;
        uint32_t name_offset = get32(h), type = get32(h + 4);

        if (!(get64(h + 8) & FLAG_ALLOC) || get64(h + 32) == 0) continue;
        if (name_offset >= img->names_size) return refuse(err, "section %u has a bad name", i);
        const char *name = img->names + name_offset;

        switch (type) {
            case SECTION_PROGBITS:
            case SECTION_NOBITS:
                if (!add_section(img, name, h, err)) return false;
                break;
            case SECTION_RELA:      /* read_relocs */
            case SECTION_STRTAB:    /* for a dynamic linker; not needed in the image */
            case SECTION_HASH:
            case SECTION_DYNAMIC:
            case SECTION_DYNSYM:
            case SECTION_GNU_HASH:
                break;
            default:
                return refuse(err, "section %s has unsupported type 0x%" PRIx32, name, type);
        }
    }
    if (img->section_count == 0) return refuse(err, "no sections to load");

    for (unsigned i = 0; i < img->section_count; i++) {
        const section_t *s = &img->sections[i];
        if (strcmp(s->name, ".text") == 0 && s->flags == PE_CODE &&
            img->entry >= s->rva && img->entry - s->rva < s->size) {
            return true;
        }
    }
    return refuse(err, "entry point 0x%" PRIx64 " is outside .text", img->entry);
}

static int compare_relocs(const void *a, const void *b) {
    uint32_t x = ((const reloc_t *)a)->rva, y = ((const reloc_t *)b)->rva;
    return x < y ? -1 : x > y;
}

static bool add_reloc(image_t *img, const uint8_t *r, error_t *err) {
    uint64_t offset = get64(r), info = get64(r + 8), target = get64(r + 16);
    const section_t *last = &img->sections[img->section_count - 1];
    bool inside = false;

    if (info != RELOC_RELATIVE) {
        return refuse(err, "relocation at 0x%" PRIx64 " has type %" PRIu32 " (symbol %" PRIu32
                      "); only R_X86_64_RELATIVE is supported",
                      offset, (uint32_t)info, (uint32_t)(info >> 32));
    }
    for (unsigned i = 0; i < img->section_count && !inside; i++) {
        const section_t *s = &img->sections[i];
        inside = offset >= s->rva && offset - s->rva < s->file_size &&
                 s->file_size - (offset - s->rva) >= 8;
    }
    if (!inside) {
        return refuse(err, "relocation at 0x%" PRIx64 " is outside the section data", offset);
    }
    /* One past the end is a valid address (end-of-array pointers) */
    if (target < img->sections[0].rva || target > (uint64_t)last->rva + last->size) {
        return refuse(err, "relocation at 0x%" PRIx64 " points outside the image (0x%" PRIx64 ")",
                      offset, target);
    }
    img->relocs[img->reloc_count].rva = (uint32_t)offset;
    img->relocs[img->reloc_count].target = target;
    img->reloc_count++;
    return true;
}

static bool read_relocs(image_t *img, error_t *err) {
    uint64_t total = 0;

    for (unsigned i = 0; i < img->count; i++) {
        const uint8_t *h = img->headers + i * ELF_SECTION_SIZE;
        if (get32(h + 4) != SECTION_RELA || !(get64(h + 8) & FLAG_ALLOC)) continue;
        uint64_t size = get64(h + 32);
        if (size == 0) continue;
        if (get64(h + 56) != ELF_RELA_SIZE || size % ELF_RELA_SIZE != 0 ||
            !in_file(get64(h + 24), size, img->size)) {
            return refuse(err, "bad relocation section");
        }
        total += size / ELF_RELA_SIZE;
    }
    if (total == 0) return true;
    /* Two headers may name the same bytes, so bound the sum as well */
    if (total > MAX_INPUT / ELF_RELA_SIZE) return refuse(err, "too many relocations");

    img->relocs = calloc((size_t)total, sizeof(reloc_t));
    if (!img->relocs) return refuse(err, "out of memory");

    for (unsigned i = 0; i < img->count; i++) {
        const uint8_t *h = img->headers + i * ELF_SECTION_SIZE;
        if (get32(h + 4) != SECTION_RELA || !(get64(h + 8) & FLAG_ALLOC)) continue;
        const uint8_t *r = img->file + get64(h + 24);
        for (uint64_t n = get64(h + 32) / ELF_RELA_SIZE; n > 0; n--, r += ELF_RELA_SIZE) {
            if (!add_reloc(img, r, err)) return false;
        }
    }

    qsort(img->relocs, img->reloc_count, sizeof(reloc_t), compare_relocs);
    for (size_t i = 1; i < img->reloc_count; i++) {
        if (img->relocs[i].rva - img->relocs[i - 1].rva < 8) {
            return refuse(err, "two relocations overlap at 0x%" PRIx32, img->relocs[i].rva);
        }
    }
    return true;
}

/* ============ Writing the PE ============ */

/*
 * Write the .reloc data into 'out', or only count its bytes when 'out' is
 * NULL. One block per 4 KB page: page address, block size, then one 16-bit
 * entry per relocation, padded to 4 bytes with an entry that does nothing.
 */
static uint32_t write_reloc_blocks(const image_t *img, uint8_t *out) {
    uint32_t pos = 0;

    if (img->reloc_count == 0) {
        /* Two do-nothing entries: an empty table reads as "cannot be moved" */
        if (out) {
            memset(out, 0, 12);
            put32(out, img->sections[0].rva);
            put32(out + 4, 12);
        }
        return 12;
    }
    for (size_t i = 0; i < img->reloc_count; ) {
        uint32_t page = img->relocs[i].rva & ~(PAGE - 1);
        uint32_t start = pos;
        pos += 8;
        for (; i < img->reloc_count && (img->relocs[i].rva & ~(PAGE - 1)) == page; i++) {
            if (out) put16(out + pos, PE_REL_DIR64 << 12 | (img->relocs[i].rva & (PAGE - 1)));
            pos += 2;
        }
        if (pos % 4 != 0) {
            if (out) put16(out + pos, 0);
            pos += 2;
        }
        if (out) {
            put32(out + start, page);
            put32(out + start + 4, pos - start);
        }
    }
    return pos;
}

static void write_headers(const image_t *img, uint8_t *pe, uint32_t headers_size,
                          uint32_t image_size, uint64_t image_base) {
    uint32_t code = 0, data = 0, bss = 0, code_rva = 0;

    for (unsigned i = 0; i < img->section_count; i++) {
        const section_t *s = &img->sections[i];
        if (s->flags == PE_CODE) {
            if (code == 0) code_rva = s->rva;
            code += align_up(s->file_size, FILE_ALIGN);
        } else if (s->flags == PE_BSS) {
            bss += align_up(s->size, FILE_ALIGN);
        } else {
            data += align_up(s->file_size, FILE_ALIGN);
        }
    }

    /* DOS header: only the magic and the offset of the PE header are used */
    pe[0] = 'M';
    pe[1] = 'Z';
    put32(pe + 60, DOS_HEADER_SIZE);

    uint8_t *coff = pe + DOS_HEADER_SIZE;
    memcpy(coff, "PE\0\0", 4);
    put16(coff + 4, 0x8664);                  /* machine: x86-64 */
    put16(coff + 6, img->section_count);
    put32(coff + 8, 0);                       /* time stamp: always 0 */
    put16(coff + 20, OPT_HEADER_SIZE);
    put16(coff + 22, 0x0022);                 /* executable, addresses above 2 GB */

    uint8_t *opt = coff + COFF_HEADER_SIZE;
    const section_t *reloc = &img->sections[img->section_count - 1];
    put16(opt, 0x020B);                       /* PE32+ */
    put32(opt + 4, code);
    put32(opt + 8, data);
    put32(opt + 12, bss);
    put32(opt + 16, (uint32_t)img->entry);
    put32(opt + 20, code_rva);
    put64(opt + 24, image_base);
    put32(opt + 32, PAGE);
    put32(opt + 36, FILE_ALIGN);
    put32(opt + 56, image_size);
    put32(opt + 60, headers_size);
    put32(opt + 64, 0);                       /* checksum: UEFI does not use it */
    put16(opt + 68, 10);                      /* subsystem: EFI application */
    /*
     * DllCharacteristics (opt + 70) stays 0. NX_COMPAT would promise that
     * the program never runs code from data memory, and the loader starts
     * the kernel from EfiLoaderData pages.
     */
    put32(opt + 108, 16);                     /* data directories */
    put32(opt + 112 + PE_DIR_RELOC * 8, reloc->rva);
    put32(opt + 112 + PE_DIR_RELOC * 8 + 4, reloc->size);

    for (unsigned i = 0; i < img->section_count; i++) {
        const section_t *s = &img->sections[i];
        uint8_t *h = opt + OPT_HEADER_SIZE + i * PE_SECTION_SIZE;
        memcpy(h, s->name, strlen(s->name));
        put32(h + 8, s->size);
        put32(h + 12, s->rva);
        put32(h + 16, align_up(s->file_size, FILE_ALIGN));
        put32(h + 20, s->raw);
        put32(h + 36, s->flags);
    }
}

static bool write_pe(image_t *img, uint64_t image_base, uint8_t **out, size_t *out_size, error_t *err) {
    /* The relocations go into one more section after the others */
    const section_t *last = &img->sections[img->section_count - 1];
    section_t *reloc = &img->sections[img->section_count];
    memset(reloc, 0, sizeof(*reloc));
    memcpy(reloc->name, ".reloc", 6);
    reloc->rva = align_up(last->rva + last->size, PAGE);
    reloc->size = write_reloc_blocks(img, NULL);
    reloc->file_size = reloc->size;
    reloc->flags = PE_RELOC;
    img->section_count++;

    uint32_t headers_size = align_up(DOS_HEADER_SIZE + COFF_HEADER_SIZE + OPT_HEADER_SIZE +
                                     img->section_count * PE_SECTION_SIZE, FILE_ALIGN);
    uint32_t pos = headers_size;
    for (unsigned i = 0; i < img->section_count; i++) {
        section_t *s = &img->sections[i];
        if (s->file_size == 0) continue;
        s->raw = pos;
        pos += align_up(s->file_size, FILE_ALIGN);
    }

    uint8_t *pe = calloc(1, pos);
    if (!pe) return refuse(err, "out of memory");

    write_headers(img, pe, headers_size, align_up(reloc->rva + reloc->size, PAGE), image_base);
    for (unsigned i = 0; i + 1 < img->section_count; i++) {
        const section_t *s = &img->sections[i];
        if (s->file_size) memcpy(pe + s->raw, s->data, s->file_size);
    }
    write_reloc_blocks(img, pe + reloc->raw);

    /*
     * The firmware adds (load address - image base) to every relocated
     * value, so the file must hold the address for the preferred base. The
     * ELF keeps it in the relocation entry, not in the section.
     */
    for (size_t r = 0; r < img->reloc_count; r++) {
        for (unsigned i = 0; i + 1 < img->section_count; i++) {
            const section_t *s = &img->sections[i];
            uint32_t rva = img->relocs[r].rva;
            if (rva >= s->rva && rva - s->rva < s->file_size) {
                put64(pe + s->raw + (rva - s->rva), image_base + img->relocs[r].target);
            }
        }
    }
    *out = pe;
    *out_size = pos;
    return true;
}

/*
 * Convert an ELF in memory. On success *out holds the PE file (free it). On
 * failure returns false with the reason in 'error'.
 */
static bool elf2pe_convert(const uint8_t *elf, size_t elf_size, uint64_t image_base,
                           uint8_t **out, size_t *out_size, char *error, size_t error_size) {
    error_t err = { error, error_size };
    image_t img;

    *out = NULL;
    *out_size = 0;
    if (elf_size > MAX_INPUT) return refuse(&err, "file is larger than 256 MB");
    if (image_base % 0x10000 != 0 || image_base > UINT64_MAX / 2) {
        return refuse(&err, "image base must be a multiple of 64 KB in the lower half");
    }
    memset(&img, 0, sizeof(img));
    img.file = elf;
    img.size = elf_size;
    bool ok = read_header(&img, &err) && read_sections(&img, &err) && read_relocs(&img, &err) &&
              write_pe(&img, image_base, out, out_size, &err);
    free(img.relocs);
    return ok;
}

/* ============ Command line ============ */

#ifndef ELF2PE_NO_MAIN

static uint8_t *read_file(const char *path, size_t *size) {
    uint8_t *data = NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    long length = -1;
    if (fseek(f, 0, SEEK_END) == 0) length = ftell(f);
    if (length > 0 && (unsigned long)length <= MAX_INPUT && fseek(f, 0, SEEK_SET) == 0) {
        data = malloc((size_t)length);
        if (data && fread(data, 1, (size_t)length, f) != (size_t)length) {
            free(data);
            data = NULL;
        }
    }
    fclose(f);
    *size = data ? (size_t)length : 0;
    return data;
}

/* Write next to the target and rename, so a failure keeps the old file */
static bool write_file(const char *path, const uint8_t *data, size_t size) {
    size_t length = strlen(path) + 5;
    char *temp = malloc(length);
    if (!temp) return false;
    snprintf(temp, length, "%s.new", path);

    FILE *f = fopen(temp, "wb");
    bool ok = f != NULL;
    if (f) {
        ok = fwrite(data, 1, size, f) == size;
        if (fclose(f) != 0) ok = false;
        if (ok) ok = rename(temp, path) == 0;
        if (!ok) remove(temp);
    }
    free(temp);
    return ok;
}

int main(int argc, char **argv) {
    uint64_t image_base = 0;
    int arg = 1;

    if (argc >= 3 && strcmp(argv[1], "--image-base") == 0) {
        char *end = NULL;
        image_base = strtoull(argv[2], &end, 0);
        if (argv[2][0] < '0' || argv[2][0] > '9' || *end != 0) {
            fprintf(stderr, "elf2pe: bad image base '%s'\n", argv[2]);
            return 2;
        }
        arg = 3;
    }
    if (argc - arg != 2) {
        fprintf(stderr, "usage: elf2pe [--image-base ADDRESS] input.elf output.efi\n");
        return 2;
    }

    const char *input = argv[arg], *output = argv[arg + 1];
    size_t elf_size = 0, pe_size = 0;
    uint8_t *pe = NULL;
    char error[256] = "";

    uint8_t *elf = read_file(input, &elf_size);
    if (!elf) {
        fprintf(stderr, "elf2pe: cannot read %s\n", input);
        return 1;
    }
    bool ok = elf2pe_convert(elf, elf_size, image_base, &pe, &pe_size, error, sizeof(error));
    free(elf);
    if (!ok) {
        fprintf(stderr, "elf2pe: %s: %s\n", input, error);
        return 1;
    }
    ok = write_file(output, pe, pe_size);
    free(pe);
    if (!ok) {
        fprintf(stderr, "elf2pe: cannot write %s\n", output);
        return 1;
    }
    return 0;
}

#endif /* ELF2PE_NO_MAIN */
