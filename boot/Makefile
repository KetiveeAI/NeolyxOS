# NeolyxOS UEFI loader: BOOTX64.EFI, from our own headers, library and elf2pe
#
#   make          build BOOTX64.EFI
#   make check    also check that no third-party code is linked in, and that
#                 a second build gives the same file
#   make clean    remove build/ (the committed BOOTX64.EFI stays)
#
# A failed build leaves BOOTX64.EFI as it was.

NXEFI_BOOT := .
include nxefi.mk
.DEFAULT_GOAL := all

LOADER_OBJS := $(addprefix $(NXEFI_BUILD)/,main.o graphics.o boot_menu.o)

# Always copied: a fresh checkout can make an older BOOTX64.EFI look new
all: $(NXEFI_BUILD)/BOOTX64.EFI
	cp $< BOOTX64.EFI
	@echo "✓ NeolyxOS GUI Bootloader built: BOOTX64.EFI"

$(NXEFI_BUILD)/main.o: graphics.h boot_menu.h
$(NXEFI_BUILD)/graphics.o: graphics.h logo.h
$(NXEFI_BUILD)/boot_menu.o: graphics.h boot_menu.h

$(NXEFI_BUILD)/%.o: %.c $(NXEFI_HEADERS) nxefi.mk Makefile
	@mkdir -p $(@D)
	$(CC) $(NXEFI_CFLAGS) -Wno-unused-parameter -Wno-unused-variable -Wno-override-init -c $< -o $@

$(NXEFI_BUILD)/BOOTX64.elf: $(LOADER_OBJS) $(NXEFI_LIB_OBJS) $(NXEFI_LDSCRIPT)
	$(NXEFI_LINK)

$(NXEFI_BUILD)/BOOTX64.EFI: $(NXEFI_BUILD)/BOOTX64.elf $(ELF2PE)
	$(ELF2PE) $< $@

# Names gnu-efi would bring in: its start-up code, self-relocation and library
GNU_EFI_NAMES := _start|_relocate|_entry|InitializeLib|Print|efi_call[0-9]*|ST|BS|RT|LibRuntime.*

check: all
	@if nm $(NXEFI_BUILD)/BOOTX64.elf | grep -E ' ($(GNU_EFI_NAMES))$$'; then \
	    echo "ERROR: gnu-efi symbols in the loader"; exit 1; fi
	@if grep -nE 'crt0|libefi|libgnuefi|/usr/lib|\.a\b' $(NXEFI_BUILD)/BOOTX64.map; then \
	    echo "ERROR: the loader links files from outside boot/"; exit 1; fi
	$(MAKE) --no-print-directory -B NXEFI_BUILD=$(NXEFI_BUILD)/again $(NXEFI_BUILD)/again/BOOTX64.EFI >/dev/null
	cmp $(NXEFI_BUILD)/BOOTX64.EFI $(NXEFI_BUILD)/again/BOOTX64.EFI
	@echo "✓ BOOTX64.EFI: own code only, and the build is reproducible"

clean:
	rm -rf $(NXEFI_BUILD)

install: BOOTX64.EFI
	@echo "Copy BOOTX64.EFI to EFI/BOOT/ on disk image"

.PHONY: all check clean install
.SECONDARY:
