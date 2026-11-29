# NeolyxOS SDK - NXGPU (API header, NXIR validator, software backend)
#
# Builds
#   libnxgpu_ir.a    the freestanding NXIR validator (no libc at all)
#   libnxgpu_soft.a  the software backend (validator + soft/): needs only the
#                    libc functions listed in SOFT_LIBC below, all of which
#                    sdk/libc provides (`make check-soft` verifies the list)
# and checks that nxgpu.h compiles as C and as C++. The hardware backends
# (virtio-gpu, ...) arrive in later phases; see
# docs/desktop/proposals/nxgpu-architecture.md.
#
# Copyright (c) 2025-2026 KetiveeAI

CC ?= gcc
CXX ?= g++
AR ?= ar
NM ?= nm
LD ?= ld

EXTRA_CFLAGS ?=
# -ffp-contract=off keeps float results identical on CPUs with fused multiply-add
CFLAGS := -Wall -Wextra -Wpedantic -std=c11 -O2 -ffreestanding -fno-stack-protector \
          -mno-red-zone -fno-pie -m64 -fno-builtin -fno-tree-loop-distribute-patterns \
          -ffp-contract=off -U_FORTIFY_SOURCE $(EXTRA_CFLAGS) -I. -Isoft

LIB := libnxgpu_ir.a
SOFT := libnxgpu_soft.a
SOFT_LIBC := malloc calloc realloc free memcpy memmove memset strlen floorf sqrtf powf fabsf

.PHONY: all clean check check-soft
all: $(LIB) $(SOFT) check check-soft

nxir_validate.o: nxir_validate.c nxir.h
	$(CC) $(CFLAGS) -c $< -o $@

$(LIB): nxir_validate.o
	rm -f $@
	$(AR) rcs $@ $^

soft/nxgpu_soft.o: soft/nxgpu_soft.c soft/nxgpu_soft.h nxgpu.h nxir.h
	$(CC) $(CFLAGS) -c $< -o $@

soft/nxgpu_exec.o: soft/nxgpu_exec.c soft/nxgpu_soft.h nxgpu.h nxir.h
	$(CC) $(CFLAGS) -c $< -o $@

$(SOFT): nxir_validate.o soft/nxgpu_soft.o soft/nxgpu_exec.o
	rm -f $@
	$(AR) rcs $@ $^

# The validator library is self-contained (no libc symbols) and the header
# works from C and C++
check: $(LIB)
	@u="$$($(NM) -u $(LIB) | grep -v '^$$' | grep -v ':$$')"; \
	if [ -n "$$u" ]; then echo "libnxgpu_ir: undefined symbols:"; echo "$$u"; exit 1; fi; \
	echo "libnxgpu_ir: self-contained"
	@echo '#include "nxgpu.h"' | $(CC) -std=c11 -Wall -Wextra -Wpedantic -fsyntax-only -x c -I. - \
		&& echo "nxgpu.h: compiles as C"
	@echo '#include "nxgpu.h"' | $(CXX) -std=c++11 -Wall -Wextra -Wpedantic -fsyntax-only -x c++ -I. - \
		&& echo "nxgpu.h: compiles as C++"

# The software backend may use only the libc functions in SOFT_LIBC
check-soft: $(SOFT)
	@$(LD) -r -o soft_all.o nxir_validate.o soft/nxgpu_soft.o soft/nxgpu_exec.o
	@u="$$($(NM) -u soft_all.o | grep -v '^$$' | grep -v ':$$' | awk '{print $$2}' | sort -u)"; \
	bad=""; for s in $$u; do case " $(SOFT_LIBC) " in *" $$s "*) ;; *) bad="$$bad $$s";; esac; done; \
	if [ -n "$$bad" ]; then echo "libnxgpu_soft: unexpected undefined symbols:$$bad"; exit 1; fi; \
	echo "libnxgpu_soft: needs only: $(SOFT_LIBC)"

clean:
	rm -f nxir_validate.o soft/nxgpu_soft.o soft/nxgpu_exec.o soft_all.o $(LIB) $(SOFT)
