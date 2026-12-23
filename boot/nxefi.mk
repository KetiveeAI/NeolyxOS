# NeolyxOS - rules for UEFI programs built from our own code
#
# Set NXEFI_BOOT (path of boot/) and include this file. It needs GCC and
# binutils only. A program is linked like this:
#
#   $(NXEFI_BUILD)/hello.elf: $(NXEFI_BUILD)/hello.o $(NXEFI_LIB_OBJS) $(NXEFI_LDSCRIPT)
#   	$(NXEFI_LINK)
#   $(NXEFI_BUILD)/hello.efi: $(NXEFI_BUILD)/hello.elf $(ELF2PE)
#   	$(ELF2PE) $< $@
#
# Design: docs/kernel/proposals/beta-loader-without-gnu-efi.md

# make predefines CC as cc
ifeq ($(origin CC),default)
CC := gcc
endif
HOSTCC ?= gcc

NXEFI_BUILD    ?= $(NXEFI_BOOT)/build
NXEFI_LDSCRIPT := $(NXEFI_BOOT)/nxefi.ld
ELF2PE_SRC     := $(NXEFI_BOOT)/../tools/elf2pe/elf2pe.c
ELF2PE         := $(NXEFI_BUILD)/elf2pe

NXEFI_CFLAGS := -std=gnu11 -I$(NXEFI_BOOT)/include -ffreestanding -fpie -fshort-wchar \
                -mno-red-zone -fno-stack-protector -fno-asynchronous-unwind-tables -Wall -Wextra

# No build ID and no timestamps: the same source gives the same file.
NXEFI_LDFLAGS := -nostdlib -pie --no-dynamic-linker --no-undefined --orphan-handling=error \
                 --build-id=none -z noexecstack -z norelro -z nopack-relative-relocs \
                 -T $(NXEFI_LDSCRIPT)

NXEFI_HEADERS  := $(wildcard $(NXEFI_BOOT)/include/nxefi/*.h)
NXEFI_LIB_OBJS := $(addprefix $(NXEFI_BUILD)/lib/,nx_init.o nx_print.o nx_mem.o nx_devpath.o)

NXEFI_LINK = $(LD) $(NXEFI_LDFLAGS) -Map=$(@:.elf=.map) -o $@ $(filter %.o,$^)

$(NXEFI_BUILD)/lib/%.o: $(NXEFI_BOOT)/lib/%.c $(NXEFI_HEADERS) $(NXEFI_BOOT)/nxefi.mk
	@mkdir -p $(@D)
	$(CC) $(NXEFI_CFLAGS) -c $< -o $@

$(ELF2PE): $(ELF2PE_SRC)
	@mkdir -p $(@D)
	$(HOSTCC) -std=c11 -O1 -Wall -Wextra $< -o $@
