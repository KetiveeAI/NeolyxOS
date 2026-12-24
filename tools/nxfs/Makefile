# Host tool for NXFS volumes, built from the kernel's own driver (nxfs.c).
# Usage: make -C tools/nxfs      -> tools/nxfs/build/nxfs
#
# Copyright (c) 2026 KetiveeAI
ROOT := ../..
FS   := $(ROOT)/kernel/src/fs
INC  := $(ROOT)/kernel/include

build/nxfs: nxfs.c $(FS)/nxfs.c $(FS)/vfs.c $(wildcard $(INC)/fs/*.h)
	mkdir -p build
	$(CC) -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter $(CFLAGS_EXTRA) -idirafter $(INC) \
	    -o $@.tmp nxfs.c $(FS)/nxfs.c $(FS)/vfs.c
	mv $@.tmp $@

clean:
	rm -rf build
.PHONY: clean
