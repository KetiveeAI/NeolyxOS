# File commands for the NeolyxOS shell: /bin/ls cat cp mv rm mkdir rmdir
#
#   make        builds bin/<command> (static ELFs on nxlibc)
#   make clean
#
# Each program is its command (nxf_cmds.c, only the wanted function is
# kept) plus the shared file operations (nxf_ops.c) and a tiny main. Both
# shared files are also built for the host by scripts/run_host_tests.sh
# (tests/host/nxfiles_test.c, over a simulated file system).
#
# Copyright (c) 2025 KetiveeAI
# SPDX-License-Identifier: MIT

NXLIBC_DIR := $(abspath ../../../sdk/libc)
include $(NXLIBC_DIR)/nxlibc.mk

CMDS := ls cat cp mv rm mkdir rmdir
BINS := $(addprefix bin/,$(CMDS))

CFLAGS := $(NXLIBC_CFLAGS) -O2 -Wall -Wextra -ffunction-sections -fdata-sections \
          -Werror=implicit-function-declaration -Werror=implicit-int \
          -Werror=int-conversion -Werror=incompatible-pointer-types

.PHONY: all clean libc

all: $(BINS)

libc:
	@$(MAKE) --no-print-directory -C $(NXLIBC_DIR)

obj/%.o: %.c nxf.h
	@mkdir -p obj
	$(CC) $(CFLAGS) -c $< -o $@

obj/main_%.o: main.c nxf.h
	@mkdir -p obj
	$(CC) $(CFLAGS) -DNXF_COMMAND=nxf_$* -c $< -o $@

bin/%: obj/main_%.o obj/nxf_cmds.o obj/nxf_ops.o libc
	@mkdir -p bin
	$(LD) $(NXLIBC_LDFLAGS) --gc-sections -o $@ $(NXLIBC_CRT0) $< obj/nxf_cmds.o obj/nxf_ops.o $(NXLIBC_LIB)
	@echo "Built: $@"

.SECONDARY:

clean:
	rm -rf obj bin
