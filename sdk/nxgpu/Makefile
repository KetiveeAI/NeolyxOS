# NeolyxOS SDK - NXGPU (API header and NXIR validator)
#
# Builds libnxgpu_ir.a, the freestanding NXIR validator, and checks that
# nxgpu.h compiles as C and as C++. The backends (software, virtio-gpu, ...)
# arrive in later phases; see docs/desktop/proposals/nxgpu-architecture.md.
#
# Copyright (c) 2025-2026 KetiveeAI

CC ?= gcc
CXX ?= g++
AR ?= ar
NM ?= nm

EXTRA_CFLAGS ?=
CFLAGS := -Wall -Wextra -Wpedantic -std=c11 -O2 -ffreestanding -fno-stack-protector \
          -mno-red-zone -fno-pie -m64 -fno-builtin -fno-tree-loop-distribute-patterns \
          -U_FORTIFY_SOURCE $(EXTRA_CFLAGS) -I.

LIB := libnxgpu_ir.a

.PHONY: all clean check
all: $(LIB) check

nxir_validate.o: nxir_validate.c nxir.h
	$(CC) $(CFLAGS) -c $< -o $@

$(LIB): nxir_validate.o
	rm -f $@
	$(AR) rcs $@ $^

# Self-contained (no libc symbols) and the header works from C and C++
check: $(LIB)
	@u="$$($(NM) -u $(LIB) | grep -v '^$$' | grep -v ':$$')"; \
	if [ -n "$$u" ]; then echo "libnxgpu_ir: undefined symbols:"; echo "$$u"; exit 1; fi; \
	echo "libnxgpu_ir: self-contained"
	@echo '#include "nxgpu.h"' | $(CC) -std=c11 -Wall -Wextra -Wpedantic -fsyntax-only -x c -I. - \
		&& echo "nxgpu.h: compiles as C"
	@echo '#include "nxgpu.h"' | $(CXX) -std=c++11 -Wall -Wextra -Wpedantic -fsyntax-only -x c++ -I. - \
		&& echo "nxgpu.h: compiles as C++"

clean:
	rm -f nxir_validate.o $(LIB)
