# ptytest - in-QEMU test of pipe, spawn_ex, wait_ex, PTY and nxsh
#
#   make        builds ./ptytest (installed as /apps/ptytest)
#   make clean
#
# Copyright (c) 2025 KetiveeAI
# SPDX-License-Identifier: MIT

NXLIBC_DIR := $(abspath ../../../sdk/libc)
include $(NXLIBC_DIR)/nxlibc.mk

TARGET := ptytest
OBJS   := ptytest.o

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

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET)
