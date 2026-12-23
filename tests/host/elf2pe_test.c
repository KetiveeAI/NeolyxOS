/*
 * NeolyxOS host test: tools/elf2pe (ELF to UEFI PE32+)
 *
 * Builds small ELF files in memory, converts them and reads the PE back:
 * headers, section table, entry point, SizeOfImage and every relocation.
 * Then changes one thing at a time and expects a refusal that names it.
 * Last, every byte of the headers is damaged in turn: the tool must refuse
 * or convert, never read outside the file (AddressSanitizer watches).
 *
 * With arguments ELF PE [ELF PE ...] it also checks that real pairs, made by
 * the build, agree section by section and relocation by relocation.
 *
 * gcc -std=c11 -O1 -Wall -Wextra -fsanitize=address,undefined tests/host/elf2pe_test.c \
 *     -o /tmp/elf2pe_test && /tmp/elf2pe_test
 *
 * Copyright (c) 2026 KetiveeAI
 */

#define ELF2PE_NO_MAIN
#include "../../tools/elf2pe/elf2pe.c"

static int failures, checks;

#define CHECK(condition) do { \
    checks++; \
    if (!(condition)) { printf("FAIL line %d: %s\n", __LINE__, #condition); failures++; } \
} while (0)

/* ============ A known ELF ============ */

#define FILE_SIZE   0x5000
#define SHDRS       0x4000
#define NAMES       0x4800
#define RELAS       0x3800
#define N_SECTIONS  8
#define N_RELOCS    4

/* Sections by index: 0 null, then */
enum { S_TEXT = 1, S_RODATA, S_DATA, S_BSS, S_RELA, S_DYNAMIC, S_NAMES };

static const char names[] = "\0.text\0.rodata\0.data\0.bss\0.rela.dyn\0.dynamic\0.shstrtab";

static uint8_t *shdr(uint8_t *f, int i) { return f + SHDRS + i * ELF_SECTION_SIZE; }

static void set_section(uint8_t *f, int i, const char *name, uint32_t type, uint64_t flags,
                        uint64_t addr, uint64_t offset, uint64_t size, uint64_t entsize) {
    uint8_t *h = shdr(f, i);
    uint32_t n = 0;
    while (strcmp(names + n, name) != 0) n++;
    put32(h, n);
    put32(h + 4, type);
    put64(h + 8, flags);
    put64(h + 16, addr);
    put64(h + 24, offset);
    put64(h + 32, size);
    put64(h + 56, entsize);
}

static void set_reloc(uint8_t *f, int i, uint64_t offset, uint64_t info, uint64_t addend) {
    uint8_t *r = f + RELAS + i * ELF_RELA_SIZE;
    put64(r, offset);
    put64(r + 8, info);
    put64(r + 16, addend);
}

/* .text 0x1000, .rodata 0x2000, .data 0x3000 (two pages), .bss 0x5000 */
static uint8_t *make_elf(void) {
    uint8_t *f = calloc(1, FILE_SIZE);
    if (!f) exit(2);
    memcpy(f, "\177ELF\2\1\1", 7);
    put16(f + 16, ELF_TYPE_DYN);
    put16(f + 18, ELF_MACHINE_X86_64);
    put64(f + 24, 0x1010);          /* entry */
    put64(f + 40, SHDRS);
    put16(f + 58, ELF_SECTION_SIZE);
    put16(f + 60, N_SECTIONS);
    put16(f + 62, S_NAMES);
    memset(f + 0x1000, 0x90, 0x123);
    memset(f + 0x1200, 'r', 0x50);
    memset(f + 0x1300, 'd', 0x1100);
    memcpy(f + NAMES, names, sizeof(names));
    set_section(f, S_TEXT, ".text", SECTION_PROGBITS, FLAG_ALLOC | FLAG_EXEC, 0x1000, 0x1000, 0x123, 0);
    set_section(f, S_RODATA, ".rodata", SECTION_PROGBITS, FLAG_ALLOC, 0x2000, 0x1200, 0x50, 0);
    set_section(f, S_DATA, ".data", SECTION_PROGBITS, FLAG_ALLOC | FLAG_WRITE, 0x3000, 0x1300, 0x1100, 0);
    set_section(f, S_BSS, ".bss", SECTION_NOBITS, FLAG_ALLOC | FLAG_WRITE, 0x5000, 0x2400, 0x2345, 0);
    set_section(f, S_RELA, ".rela.dyn", SECTION_RELA, FLAG_ALLOC, 0x8000, RELAS,
                N_RELOCS * ELF_RELA_SIZE, ELF_RELA_SIZE);
    set_section(f, S_DYNAMIC, ".dynamic", SECTION_DYNAMIC, FLAG_ALLOC, 0x8100, 0x2500, 0x80, 16);
    set_section(f, S_NAMES, ".shstrtab", SECTION_STRTAB, 0, 0, NAMES, sizeof(names), 0);
    /* Not in address order, on two pages, an odd count on the first */
    set_reloc(f, 0, 0x4008, RELOC_RELATIVE, 0x1010);
    set_reloc(f, 1, 0x3000, RELOC_RELATIVE, 0x2004);
    set_reloc(f, 2, 0x3FF8, RELOC_RELATIVE, 0x7345);   /* the end of .bss */
    set_reloc(f, 3, 0x3010, RELOC_RELATIVE, 0x5000);
    return f;
}

static char message[256];

static bool convert(const uint8_t *elf, size_t size, uint64_t base, uint8_t **pe, size_t *pe_size) {
    message[0] = 0;
    return elf2pe_convert(elf, size, base, pe, pe_size, message, sizeof(message));
}

/* ============ Reading a PE back ============ */

typedef struct {
    const uint8_t *file, *opt, *sections;
    unsigned       count;
} pe_t;

static pe_t parse(const uint8_t *file) {
    pe_t pe = { file, NULL, NULL, 0 };
    const uint8_t *coff = file + get32(file + 60);
    pe.opt = coff + 24;
    pe.sections = pe.opt + get16(coff + 20);
    pe.count = get16(coff + 6);
    return pe;
}

/* File bytes at an address in the image, or NULL */
static const uint8_t *at_rva(const pe_t *pe, uint32_t rva) {
    for (unsigned i = 0; i < pe->count; i++) {
        const uint8_t *s = pe->sections + i * 40;
        if (rva >= get32(s + 12) && rva - get32(s + 12) < get32(s + 16)) {
            return pe->file + get32(s + 20) + (rva - get32(s + 12));
        }
    }
    return NULL;
}

/* Relocation addresses in order; returns how many, checks the block layout */
static unsigned read_blocks(const pe_t *pe, uint32_t *rvas, unsigned max) {
    uint32_t left = get32(pe->opt + 112 + 5 * 8 + 4);
    const uint8_t *p = at_rva(pe, get32(pe->opt + 112 + 5 * 8));
    unsigned n = 0;
    while (left >= 8) {
        uint32_t page = get32(p), size = get32(p + 4);
        CHECK(page % 0x1000 == 0 && size >= 8 && size % 4 == 0 && size <= left);
        if (size < 8 || size > left) break;
        for (uint32_t i = 8; i < size; i += 2) {
            uint16_t entry = get16(p + i);
            CHECK(entry >> 12 == 10 || entry == 0);
            if (entry >> 12 == 10 && n < max) rvas[n++] = page + (entry & 0xFFF);
        }
        p += size;
        left -= size;
    }
    CHECK(left == 0);
    return n;
}

/* ============ Tests ============ */

static void test_convert(void) {
    uint8_t *elf = make_elf(), *file = NULL, *again = NULL;
    size_t size = 0, size2 = 0;

    CHECK(convert(elf, FILE_SIZE, 0, &file, &size));
    if (!file) { printf("     %s\n", message); return; }

    CHECK(file[0] == 'M' && file[1] == 'Z' && get32(file + 60) == 64);
    const uint8_t *coff = file + 64;
    CHECK(memcmp(coff, "PE\0\0", 4) == 0);
    CHECK(get16(coff + 4) == 0x8664);
    CHECK(get32(coff + 8) == 0);                        /* no time stamp */
    CHECK(get16(coff + 20) == 240);
    CHECK((get16(coff + 22) & 0x0003) == 0x0002);       /* executable, relocatable */

    pe_t pe = parse(file);
    CHECK(get16(pe.opt) == 0x20B);
    CHECK(get32(pe.opt + 16) == 0x1010);                /* entry */
    CHECK(get32(pe.opt + 20) == 0x1000);                /* code */
    CHECK(get64(pe.opt + 24) == 0);                     /* image base */
    CHECK(get32(pe.opt + 32) == 0x1000 && get32(pe.opt + 36) == 0x200);
    CHECK(get32(pe.opt + 56) == 0x9000);                /* SizeOfImage */
    CHECK(get32(pe.opt + 60) == 0x400);                 /* SizeOfHeaders */
    CHECK(get16(pe.opt + 68) == 10);                    /* EFI application */
    CHECK(get16(pe.opt + 70) == 0);
    CHECK(get32(pe.opt + 108) == 16);
    CHECK(size % 0x200 == 0);

    static const struct { const char *name; uint32_t size, rva, raw, flags; } want[] = {
        { ".text",   0x123,  0x1000, 0x200,  0x60000020 },
        { ".rodata", 0x50,   0x2000, 0x200,  0x40000040 },
        { ".data",   0x1100, 0x3000, 0x1200, 0xC0000040 },
        { ".bss",    0x2345, 0x5000, 0,      0xC0000080 },
        { ".reloc",  28,     0x8000, 0x200,  0x42000040 },
    };
    CHECK(pe.count == 5);
    uint32_t next = 0x400;
    for (unsigned i = 0; i < 5 && i < pe.count; i++) {
        const uint8_t *s = pe.sections + i * 40;
        CHECK(strncmp((const char *)s, want[i].name, 8) == 0);
        CHECK(get32(s + 8) == want[i].size && get32(s + 12) == want[i].rva);
        CHECK(get32(s + 16) == want[i].raw && get32(s + 36) == want[i].flags);
        CHECK(get32(s + 20) == (want[i].raw ? next : 0));
        next += want[i].raw;
    }
    CHECK(size == next);
    CHECK(memcmp(at_rva(&pe, 0x1000), elf + 0x1000, 0x123) == 0);
    CHECK(memcmp(at_rva(&pe, 0x2000), elf + 0x1200, 0x50) == 0);

    /* Every relocation, sorted, with the address in the section data */
    static const struct { uint32_t rva; uint64_t value; } rel[] = {
        { 0x3000, 0x2004 }, { 0x3010, 0x5000 }, { 0x3FF8, 0x7345 }, { 0x4008, 0x1010 },
    };
    uint32_t rvas[16];
    CHECK(get32(pe.opt + 152) == 0x8000 && get32(pe.opt + 156) == 28);
    CHECK(read_blocks(&pe, rvas, 16) == 4);
    for (int i = 0; i < 4; i++) {
        CHECK(rvas[i] == rel[i].rva);
        CHECK(get64(at_rva(&pe, rel[i].rva)) == rel[i].value);
    }
    CHECK(*at_rva(&pe, 0x3008) == 'd');                 /* the bytes between are kept */

    /* The same input gives the same file */
    CHECK(convert(elf, FILE_SIZE, 0, &again, &size2));
    CHECK(size2 == size && memcmp(file, again, size) == 0);
    free(again);

    /* With a preferred base, the stored addresses include it */
    CHECK(convert(elf, FILE_SIZE, 0x10000000, &again, &size2));
    pe = parse(again);
    CHECK(get64(pe.opt + 24) == 0x10000000);
    CHECK(get64(at_rva(&pe, 0x3000)) == 0x10002004);
    free(again);
    free(file);
    free(elf);
}

static void test_no_relocations(void) {
    uint8_t *elf = make_elf(), *file = NULL;
    size_t size = 0;
    uint32_t rvas[4];
    put64(shdr(elf, S_RELA) + 32, 0);
    CHECK(convert(elf, FILE_SIZE, 0, &file, &size));
    if (file) {
        pe_t pe = parse(file);
        CHECK(get32(pe.opt + 156) == 12);
        CHECK(read_blocks(&pe, rvas, 4) == 0);
    }
    free(file);
    free(elf);
}

/* Convert a changed copy and expect a refusal whose message holds 'why' */
static void expect_refusal(int line, uint8_t *elf, size_t size, uint64_t base, const char *why) {
    uint8_t *pe = NULL;
    size_t pe_size = 0;
    /* A copy of the exact size, so ASan sees a read past the end */
    uint8_t *exact = malloc(size ? size : 1);
    if (!exact) exit(2);
    memcpy(exact, elf, size);
    bool ok = convert(exact, size, base, &pe, &pe_size);
    checks++;
    if (ok || pe || !strstr(message, why)) {
        printf("FAIL line %d: expected a refusal with '%s', got %s '%s'\n", line, why,
               ok ? "success" : "refusal", message);
        failures++;
    }
    free(pe);
    free(exact);
    free(elf);
}

#define REFUSE(why, change) do { \
    uint8_t *f = make_elf(); \
    change; \
    expect_refusal(__LINE__, f, FILE_SIZE, 0, why); \
} while (0)

static void test_refusals(void) {
    /* The three the design names */
    REFUSE("type 1 (symbol 3)", set_reloc(f, 1, 0x3000, 3ULL << 32 | 1, 0));   /* R_X86_64_64 */
    REFUSE("type 6 (symbol 1)", set_reloc(f, 1, 0x3000, 1ULL << 32 | 6, 0));   /* GLOB_DAT */
    REFUSE("type 0", set_reloc(f, 1, 0x3000, 0, 0));
    REFUSE("writable and executable", put64(shdr(f, S_TEXT) + 8, FLAG_ALLOC | FLAG_EXEC | FLAG_WRITE));
    REFUSE("entry point 0x2010 is outside .text", put64(f + 24, 0x2010));
    REFUSE("entry point 0x1123 is outside .text", put64(f + 24, 0x1123));
    REFUSE("entry point 0x0 is outside .text", put64(f + 24, 0));

    /* Not the right kind of file */
    REFUSE("not an ELF", f[0] = 0);
    REFUSE("64-bit little-endian", f[4] = 1);
    REFUSE("64-bit little-endian", f[5] = 2);
    REFUSE("not position-independent", put16(f + 16, 2));
    REFUSE("not x86-64", put16(f + 18, 3));
    expect_refusal(__LINE__, make_elf(), 0, 0, "not an ELF");
    expect_refusal(__LINE__, make_elf(), 63, 0, "not an ELF");
    expect_refusal(__LINE__, make_elf(), SHDRS + 10, 0, "section header table");
    expect_refusal(__LINE__, make_elf(), FILE_SIZE, 0x1000, "64 KB");

    /* Damaged tables */
    REFUSE("section header table", put64(f + 40, UINT64_MAX - 8));
    REFUSE("section header table", put16(f + 60, 0));
    REFUSE("section header table", put16(f + 58, 40));
    REFUSE("name table index", put16(f + 62, N_SECTIONS));
    REFUSE("section name table", put64(shdr(f, S_NAMES) + 24, UINT64_MAX));
    REFUSE("section name table", put64(shdr(f, S_NAMES) + 32, 8));     /* no final 0 */
    REFUSE("bad name", put32(shdr(f, S_DATA), 0xFFFFFFFF));
    REFUSE("does not fit", set_section(f, S_DATA, ".shstrtab", SECTION_PROGBITS, FLAG_ALLOC, 0x3000, 0x1300, 8, 0));

    /* Sections */
    REFUSE("unsupported type", put32(shdr(f, S_DATA) + 4, 9));         /* SHT_REL */
    REFUSE("unsupported type", put32(shdr(f, S_DATA) + 4, 19));        /* SHT_RELR */
    REFUSE("thread-local", put64(shdr(f, S_DATA) + 8, FLAG_ALLOC | FLAG_WRITE | FLAG_TLS));
    REFUSE("not writable", put64(shdr(f, S_BSS) + 8, FLAG_ALLOC));
    REFUSE("4 KB aligned", put64(shdr(f, S_DATA) + 16, 0x3010));
    REFUSE("PE headers", put64(shdr(f, S_TEXT) + 16, 0));
    REFUSE("overlaps .rodata", put64(shdr(f, S_DATA) + 16, 0x2000));
    REFUSE("overlaps .data", put64(shdr(f, S_BSS) + 16, 0x4000));
    REFUSE("1 GB", put64(shdr(f, S_BSS) + 32, UINT64_MAX - 0x5000));
    REFUSE("1 GB", put64(shdr(f, S_BSS) + 16, UINT64_MAX & ~0xFFFULL));
    REFUSE("outside the file", put64(shdr(f, S_DATA) + 24, FILE_SIZE - 0x10FF));
    REFUSE("outside the file", put64(shdr(f, S_DATA) + 24, UINT64_MAX - 0x10));

    /* Relocations */
    REFUSE("bad relocation section", put64(shdr(f, S_RELA) + 32, 25));
    REFUSE("bad relocation section", put64(shdr(f, S_RELA) + 56, 16));
    REFUSE("bad relocation section", put64(shdr(f, S_RELA) + 24, UINT64_MAX - 23));
    REFUSE("outside the section data", set_reloc(f, 1, 0x5000, RELOC_RELATIVE, 0x2000));  /* .bss */
    REFUSE("outside the section data", set_reloc(f, 1, 0x40F9, RELOC_RELATIVE, 0x2000));  /* last 7 bytes */
    REFUSE("outside the section data", set_reloc(f, 1, UINT64_MAX, RELOC_RELATIVE, 0x2000));
    REFUSE("points outside the image", set_reloc(f, 1, 0x3000, RELOC_RELATIVE, 0x7346));
    REFUSE("points outside the image", set_reloc(f, 1, 0x3000, RELOC_RELATIVE, 0xFFF));
    REFUSE("points outside the image", set_reloc(f, 1, 0x3000, RELOC_RELATIVE, UINT64_MAX));
    REFUSE("overlap at 0x3000", set_reloc(f, 3, 0x3000, RELOC_RELATIVE, 0x2000));
    REFUSE("overlap at 0x3007", set_reloc(f, 3, 0x3007, RELOC_RELATIVE, 0x2000));
}

static void damage(size_t from, size_t length) {
    static const uint8_t values[] = { 0x00, 0x01, 0x7F, 0x80, 0xFF };
    uint8_t *elf = make_elf();
    for (size_t i = from; i < from + length; i++) {
        uint8_t old = elf[i];
        for (size_t v = 0; v < sizeof(values); v++) {
            uint8_t *pe = NULL;
            size_t size = 0;
            elf[i] = values[v];
            bool ok = convert(elf, FILE_SIZE, 0, &pe, &size);
            CHECK(ok ? pe != NULL && size > 0x400 : pe == NULL && message[0] != 0);
            free(pe);
        }
        elf[i] = old;
    }
    free(elf);
}

/* ============ A real pair from the build ============ */

static uint8_t *load(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    uint8_t *data = malloc(MAX_INPUT / 16);
    if (!f || !data) { printf("FAIL cannot read %s\n", path); exit(1); }
    *size = fread(data, 1, MAX_INPUT / 16, f);
    fclose(f);
    return data;
}

static void test_pair(const char *elf_path, const char *pe_path) {
    size_t elf_size, pe_size;
    uint8_t *elf = load(elf_path, &elf_size), *file = load(pe_path, &pe_size);
    pe_t pe = parse(file);
    uint64_t base = get64(pe.opt + 24);
    unsigned sections = 0, relocs = 0, found = 0;
    static uint32_t rvas[65536];
    unsigned n = read_blocks(&pe, rvas, 65536);

    CHECK(get32(pe.opt + 16) == get64(elf + 24));
    for (unsigned i = 0; i < get16(elf + 60); i++) {
        const uint8_t *h = elf + get64(elf + 40) + i * 64;
        uint64_t size = get64(h + 32);
        if (!(get64(h + 8) & FLAG_ALLOC) || size == 0) continue;
        if (get32(h + 4) == SECTION_PROGBITS || get32(h + 4) == SECTION_NOBITS) {
            const uint8_t *s = pe.sections + sections++ * 40;
            CHECK(get32(s + 12) == get64(h + 16) && get32(s + 8) == size);
        } else if (get32(h + 4) == SECTION_RELA) {
            for (const uint8_t *r = elf + get64(h + 24); size >= 24; r += 24, size -= 24) {
                const uint8_t *where = at_rva(&pe, (uint32_t)get64(r));
                CHECK((uint32_t)get64(r + 8) == RELOC_RELATIVE);
                CHECK(where && get64(where) == base + get64(r + 16));
                for (unsigned k = 0; k < n; k++) found += rvas[k] == get64(r);
                relocs++;
            }
        }
    }
    CHECK(pe.count == sections + 1);
    CHECK(relocs == n && found == n);
    printf("%s: %u sections, %u relocations agree\n", pe_path, sections, relocs);
    free(elf);
    free(file);
}

int main(int argc, char **argv) {
    test_convert();
    test_no_relocations();
    test_refusals();
    damage(0, ELF_HEADER_SIZE);
    damage(SHDRS, N_SECTIONS * ELF_SECTION_SIZE);
    damage(RELAS, N_RELOCS * ELF_RELA_SIZE);
    for (int i = 1; i + 1 < argc; i += 2) test_pair(argv[i], argv[i + 1]);
    printf("%d checks, %d failures\n", checks, failures);
    printf("RESULT: %s\n", failures ? "FAIL" : "PASS");
    return failures != 0;
}
