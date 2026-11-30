# cxxhello - C++20 "hello window" for NeolyxOS (sdk/cxx reference app)
#
# Builds with the NeolyxOS C++ SDK (sdk/cxx/nxcxx.mk), libnxwindow and the
# C++ runtime self-test from tests/host/cxx_runtime_test.cc. Installed on the
# boot image as /apps/cxxhello (config/image-apps.list).
#
# Copyright (c) 2025-2026 KetiveeAI
# SPDX-License-Identifier: MIT

ROOT := $(abspath ../../../..)
include $(ROOT)/sdk/cxx/nxcxx.mk

NXWINDOW_DIR := $(ROOT)/sdk/nxwindow
NXWINDOW_LIB := $(NXWINDOW_DIR)/libnxwindow.a

TARGET := cxxhello
OBJS   := hello_window.o cxx_selftest.o

# -idirafter: kernel/include/core has its own syscall.h and memory.h, which
# must not hide the C library's headers of those names
CXXFLAGS := $(NXCXX_CXXFLAGS) -O2 -Wall -Wextra -Werror=return-type \
            -I$(NXWINDOW_DIR) -idirafter $(ROOT)/desktop/include -idirafter $(ROOT)/kernel/include/core

.PHONY: all clean nxwindow
.DEFAULT_GOAL := all

all: $(TARGET)

# Always ask the library's own Makefile, so header changes are picked up
nxwindow:
	@$(MAKE) --no-print-directory -C $(NXWINDOW_DIR)

$(TARGET): $(OBJS) nxcxx-libs nxwindow
	$(LD) $(NXCXX_LDFLAGS) -o $@ $(NXCXX_CRT0) $(OBJS) $(NXWINDOW_LIB) $(NXCXX_LIBS)
	@echo "Built: $(TARGET)"

hello_window.o: hello_window.cc $(NXWINDOW_DIR)/nxwindow.h nxcxx-libs
	$(CXX) $(CXXFLAGS) -c $< -o $@

cxx_selftest.o: $(ROOT)/tests/host/cxx_runtime_test.cc nxcxx-libs
	$(CXX) $(CXXFLAGS) -DCXX_SELFTEST_NO_MAIN -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET)
