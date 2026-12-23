/*
 * NeolyxOS - linker script for UEFI programs (the loader and its test tools)
 *
 * Four sections, each on its own 4 KB pages, so the firmware can protect
 * them separately. Addresses are offsets from the start of the image; the
 * first page is kept for the PE headers that tools/elf2pe writes.
 *
 * Copyright (c) 2026 KetiveeAI
 */

ENTRY(efi_main)

/*
 * The first segment holds the ELF headers and so starts at address 0. ld
 * marks a -pie file that starts anywhere else as fixed-address (ET_EXEC),
 * which elf2pe refuses.
 */
PHDRS
{
    text    PT_LOAD FILEHDR PHDRS FLAGS(5);
    rodata  PT_LOAD FLAGS(4);
    data    PT_LOAD FLAGS(6);
    link    PT_LOAD FLAGS(4);
    dynamic PT_DYNAMIC FLAGS(4);
}

SECTIONS
{
    . = 0x1000;

    .text ALIGN(0x1000) : { *(.text .text.*) } :text

    .rodata ALIGN(0x1000) : { *(.rodata .rodata.*) } :rodata

    /* .data.rel.ro: constants that hold addresses, which need relocation */
    .data ALIGN(0x1000) : { *(.data .data.*) *(.got .got.plt) } :data

    .bss ALIGN(0x1000) (NOLOAD) : { *(.bss .bss.*) *(.dynbss) *(COMMON) } :data

    /*
     * Input for elf2pe only. It turns .rela.dyn into the PE .reloc section
     * and leaves the others out of the image.
     */
    .rela.dyn ALIGN(0x1000) : { *(.rela .rela.*) } :link
    .dynamic : { *(.dynamic) } :link :dynamic
    .dynsym : { *(.dynsym) } :link
    .dynstr : { *(.dynstr) }
    .hash : { *(.hash) }
    .gnu.hash : { *(.gnu.hash) }
    .gnu.version : { *(.gnu.version .gnu.version_d .gnu.version_r) }
    /* Always empty here; elf2pe refuses the file if a symbol ever needs it */
    .plt : { *(.plt .plt.got .plt.sec) }

    /DISCARD/ : { *(.comment) *(.note .note.*) *(.eh_frame .eh_frame_hdr .sframe) *(.interp) }
}
