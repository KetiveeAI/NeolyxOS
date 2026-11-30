# NeolyxOS C++ runtime (libnxcxx)
#
#   make              build/libnxcxx.a
#   make check        the archive needs nothing outside nxlibc and libgcc
#   make flags        print the compile and link settings (for CMake or other build systems)
#   make clean
#
# Copyright (c) 2025-2026 KetiveeAI
# SPDX-License-Identifier: MIT

NXCXX_DIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
.DEFAULT_GOAL := all
include $(NXCXX_DIR)/nxcxx.mk

AR ?= ar
NM ?= nm
BUILD := build
SHELL := /bin/bash
export LC_ALL := C

LIB_CXXFLAGS := $(NXCXX_CXXFLAGS) -O2 -Wall -Wextra -Wshadow -Werror=return-type

SRCS := src/log.cc src/new.cc src/cxxabi.cc src/functexcept.cc src/hashtable.cc \
        src/chrono.cc src/thread.cc src/tree.cc src/misc.cc
OBJS := $(SRCS:src/%.cc=$(BUILD)/obj/%.o)
HDRS := $(wildcard include/*.h include/bits/*.h) src/nxcxx_internal.h src/primes.inc

.PHONY: all clean check flags

all: $(NXCXX_LIB)

$(NXCXX_LIB): $(OBJS)
	@mkdir -p $(dir $@)
	@rm -f $@
	$(AR) rcs $@ $(OBJS)
	@echo "Built: $@"

$(BUILD)/obj/%.o: src/%.cc $(HDRS)
	@mkdir -p $(dir $@)
	@echo "  CXX     $<"
	@$(CXX) $(LIB_CXXFLAGS) -c $< -o $@

# Every undefined symbol must be defined by libnxcxx, nxlibc or libgcc
check: $(NXCXX_LIB)
	@$(MAKE) --no-print-directory -C $(NXLIBC_DIR)
	@undef="$$($(NM) -u $(NXCXX_LIB) | awk 'NF==2 {print $$2}' | sort -u)"; \
	have="$$($(NM) --defined-only $(NXCXX_LIB) $(NXLIBC_LIB) $(NXCXX_LIBGCC) 2>/dev/null | awk 'NF==3 {print $$3}' | sort -u)"; \
	missing="$$(comm -23 <(echo "$$undef") <(echo "$$have"))"; \
	if [ -n "$$missing" ]; then echo "libnxcxx: unresolved symbols:"; echo "$$missing"; exit 1; fi; \
	echo "libnxcxx: every symbol resolves against nxlibc and libgcc"

flags:
	@echo "CXX=$(CXX)"
	@echo "CXXFLAGS=$(NXCXX_CXXFLAGS)"
	@echo "CFLAGS=$(NXCXX_CFLAGS)"
	@echo "LDFLAGS=$(NXCXX_LDFLAGS)"
	@echo "CRT0=$(NXCXX_CRT0)"
	@echo "LIBS=$(NXCXX_LIBS)"

clean:
	rm -rf $(BUILD)
