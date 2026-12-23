# NeolyxOS - UEFI test programs built with our own headers, library and elf2pe
# Run them in QEMU with scripts/qemu_efi_hello_test.sh

NXEFI_BOOT := ..
include $(NXEFI_BOOT)/nxefi.mk
.DEFAULT_GOAL := all

PROGRAMS := $(NXEFI_BUILD)/hello/hello.efi $(NXEFI_BUILD)/hello/loadtest.efi

all: $(PROGRAMS)

# A preferred address (256 MB), so the test can see the image being moved.
# The loader itself has none.
$(NXEFI_BUILD)/hello/hello.efi: ELF2PE_FLAGS := --image-base 0x10000000

$(NXEFI_BUILD)/hello/%.o: %.c $(NXEFI_HEADERS) $(NXEFI_BOOT)/nxefi.mk
	@mkdir -p $(@D)
	$(CC) $(NXEFI_CFLAGS) -c $< -o $@

$(NXEFI_BUILD)/hello/%.elf: $(NXEFI_BUILD)/hello/%.o $(NXEFI_LIB_OBJS) $(NXEFI_LDSCRIPT)
	$(NXEFI_LINK)

$(NXEFI_BUILD)/hello/%.efi: $(NXEFI_BUILD)/hello/%.elf $(ELF2PE)
	$(ELF2PE) $(ELF2PE_FLAGS) $< $@

clean:
	rm -rf $(NXEFI_BUILD)/hello

.PHONY: all clean
.SECONDARY:
