# NeolyxOS C++ runtime - make include for C++20 programs
#
# Usage (from any Makefile):
#
#   include $(NEOLYX_ROOT)/sdk/cxx/nxcxx.mk
#
#   app: app.o nxcxx-libs
#   	$(LD) $(NXCXX_LDFLAGS) -o $@ $(NXCXX_CRT0) app.o $(NXCXX_LIBS)
#   %.o: %.cc
#   	$(CXX) $(NXCXX_CXXFLAGS) -O2 -c $< -o $@
#
# `nxcxx-libs` builds nxlibc and libnxcxx when they are out of date.
#
# Variables
#   NXCXX_DIR        this directory
#   NXCXX_CXXFLAGS   C++20, NeolyxOS target headers first, libstdc++ headers
#                    of the host GCC 15, nxlibc's C headers, no exceptions,
#                    no RTTI
#   NXCXX_CFLAGS     nxlibc's C flags (for C files in the same program)
#   NXCXX_LDFLAGS    static, no host libraries, nxapp.ld layout (0x1000000)
#   NXCXX_CRT0       the _start object (nxlibc); link it first
#   NXCXX_LIBS       libnxcxx, nxlibc and the compiler's libgcc, as a group
#
# The contract these flags implement is docs/ZEPRA_SUPPORT.md.
#
# Copyright (c) 2025-2026 KetiveeAI
# SPDX-License-Identifier: MIT

# := (not ?=): evaluated now, while this file is the last one read
ifndef NXCXX_DIR
NXCXX_DIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
endif
include $(NXCXX_DIR)/../libc/nxlibc.mk

ifeq ($(origin CXX),default)
CXX := g++
endif

NXCXX_GCC_MAJOR := $(shell $(CXX) -dumpversion 2>/dev/null | cut -d. -f1)
ifneq ($(NXCXX_GCC_MAJOR),15)
$(error nxcxx.mk: the NeolyxOS C++ SDK needs g++ 15 (sdk/cxx/include/bits/c++config.h targets libstdc++ 15); $(CXX) reports version '$(NXCXX_GCC_MAJOR)')
endif

# libstdc++'s header directories, from the compiler's own search list:
# the generic one (.../c++/15) and the target one (.../<triple>/c++/15)
NXCXX_SEARCH     := $(shell echo | $(CXX) -xc++ -E -Wp,-v - 2>&1 | grep '^ /.*/c++/$(NXCXX_GCC_MAJOR)$$')
NXCXX_TARGET_INC := $(filter %-gnu/c++/$(NXCXX_GCC_MAJOR),$(NXCXX_SEARCH))
NXCXX_STD_INC    := $(filter-out $(NXCXX_TARGET_INC),$(NXCXX_SEARCH))
ifeq ($(NXCXX_STD_INC),)
$(error nxcxx.mk: libstdc++ $(NXCXX_GCC_MAJOR) headers not found (install libstdc++-$(NXCXX_GCC_MAJOR)-dev))
endif

# Order matters: NeolyxOS target headers (bits/c++config.h, gthr, locale)
# replace the host's; libstdc++'s C wrappers (<cstdlib> ...) include_next
# into nxlibc; the compiler's freestanding headers come last.
NXCXX_CXXFLAGS := -std=c++20 -m64 -fno-pie -fno-stack-protector -mno-red-zone \
                  -fno-exceptions -fno-rtti -fno-asynchronous-unwind-tables \
                  -D__NEOLYXOS__=1 -nostdinc -nostdinc++ \
                  -isystem $(NXCXX_DIR)/include \
                  -isystem $(NXCXX_STD_INC) \
                  -isystem $(NXCXX_TARGET_INC) \
                  -isystem $(NXLIBC_DIR)/include \
                  -isystem $(NXLIBC_GCC_INCLUDE)

NXCXX_CFLAGS  := $(NXLIBC_CFLAGS)
NXCXX_LDFLAGS := $(NXLIBC_LDFLAGS)
NXCXX_CRT0    := $(NXLIBC_CRT0)
NXCXX_LIB     := $(NXCXX_DIR)/build/libnxcxx.a
NXCXX_LIBGCC  := $(shell $(CXX) -print-libgcc-file-name)
NXCXX_LIBS    := --start-group $(NXCXX_LIB) $(NXLIBC_LIB) $(NXCXX_LIBGCC) --end-group

# Defining a target here must not change the including Makefile's default goal
_nxcxx_saved_goal := $(.DEFAULT_GOAL)
.PHONY: nxcxx-libs
nxcxx-libs:
	@$(MAKE) --no-print-directory -C $(NXLIBC_DIR)
	@$(MAKE) --no-print-directory -C $(NXCXX_DIR)
.DEFAULT_GOAL := $(_nxcxx_saved_goal)
