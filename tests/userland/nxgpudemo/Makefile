# nxgpudemo - a spinning, lit, textured cube drawn by the NXGPU software backend
#
# A NeolyxOS userland program (phase G2 of docs/desktop/proposals/nxgpu-architecture.md).
# It links nxlibc (the C library), libnxwindow (the window client) and the
# NXGPU software backend sources from sdk/nxgpu. Install it on the boot disk as
# /apps/nxgpudemo (config/image-apps.list) and launch it from the app drawer.
#
# Copyright (c) 2025-2026 KetiveeAI
# SPDX-License-Identifier: MIT

ROOT := $(abspath ../../..)
include $(ROOT)/sdk/libc/nxlibc.mk

NXGPU_DIR    := $(ROOT)/sdk/nxgpu
NXWINDOW_DIR := $(ROOT)/sdk/nxwindow
NXWINDOW_LIB := $(NXWINDOW_DIR)/libnxwindow.a

TARGET := nxgpudemo
OBJS   := nxgpudemo.o nxir_validate.o nxgpu_soft.o nxgpu_exec.o

# -ffp-contract=off keeps float results identical on every CPU (see sdk/nxgpu/Makefile)
CFLAGS := $(NXLIBC_CFLAGS) -O2 -Wall -Wextra -ffp-contract=off \
          -Werror=implicit-function-declaration -Werror=implicit-int \
          -Werror=int-conversion -Werror=incompatible-pointer-types \
          -I$(NXGPU_DIR) -I$(NXGPU_DIR)/soft -I$(NXWINDOW_DIR) \
          -I$(ROOT)/desktop/include -I$(ROOT)/kernel/include/core

vpath %.c $(NXGPU_DIR) $(NXGPU_DIR)/soft

.PHONY: all clean libc nxwindow

all: $(TARGET)

libc:
	@$(MAKE) --no-print-directory -C $(NXLIBC_DIR)

# Always ask the library's own Makefile, so header changes are picked up
nxwindow:
	@$(MAKE) --no-print-directory -C $(NXWINDOW_DIR)

$(TARGET): $(OBJS) libc nxwindow
	$(LD) $(NXLIBC_LDFLAGS) -o $@ $(NXLIBC_CRT0) $(OBJS) $(NXWINDOW_LIB) $(NXLIBC_LIB)
	@echo "Built: $(TARGET)"

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET)
