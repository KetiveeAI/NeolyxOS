# nxsh - NeolyxOS userspace shell (/bin/nxsh), built on nxlibc
#
#   make        builds ./nxsh (static ELF, nxlibc layout)
#   make clean
#
# The parser (nxsh_parse.c) and the line editor (nxsh_edit.c) are also built
# for the host by scripts/run_host_tests.sh (tests/host/nxsh_parse_test.c,
# tests/host/nxsh_edit_test.c).
#
# Copyright (c) 2025 KetiveeAI
# SPDX-License-Identifier: MIT

NXLIBC_DIR := $(abspath ../../../sdk/libc)
include $(NXLIBC_DIR)/nxlibc.mk

TARGET := nxsh
OBJS   := nxsh.o nxsh_parse.o nxsh_edit.o

CFLAGS := $(NXLIBC_CFLAGS) -O2 -Wall -Wextra \
          -Werror=implicit-function-declaration -Werror=implicit-int \
          -Werror=int-conversion -Werror=incompatible-pointer-types

.PHONY: all clean libc

all: $(TARGET)

libc:
	@$(MAKE) --no-print-directory -C $(NXLIBC_DIR)

$(TARGET): $(OBJS) libc
	$(LD) $(NXLIBC_LDFLAGS) -o $@ $(NXLIBC_CRT0) $(OBJS) $(NXLIBC_LIB)
	@echo "Built: $(TARGET)"

%.o: %.c nxsh_parse.h nxsh_edit.h nxsh_sys.h
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET)
