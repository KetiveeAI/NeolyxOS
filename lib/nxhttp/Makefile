# nxhttp - NeolyxOS HTTP/1.1 client library (over TCP and lib/nxtls)
#
#   make           build/libnxhttp.a for NeolyxOS (x86_64). Link it before
#                  lib/nxtls/build/libnxtls.a, lib/nxcrypto/build/libnxcrypto.a
#                  and sdk/libc/build/libnxc.a.
#   make test      build and run the host test (tests/host/nxhttp_test.c)
#   make clean
#
# url.c and http.c are freestanding like nxtls: no C library, no
# allocation, general-purpose registers only, and no compiler-generated
# memset/memcpy calls ("make test" checks). neolyx.c is the NeolyxOS
# platform and is built against the nxlibc headers.
#
# Copyright (c) 2025 KetiveeAI
# SPDX-License-Identifier: MIT

CC      ?= gcc
AR      ?= ar
HOSTCC  ?= gcc

ROOT    = ../..
NXTLS   = ../nxtls
CRYPTO  = ../nxcrypto
include $(ROOT)/sdk/libc/nxlibc.mk

CORE_SRCS = src/url.c src/http.c
STRICT  = -Werror=implicit-function-declaration -Werror=implicit-int \
          -Werror=int-conversion -Werror=incompatible-pointer-types
INCS    = -Iinclude -I$(NXTLS)/include -I$(CRYPTO)/include

CFLAGS_CORE = -std=c11 -O2 -Wall -Wextra $(STRICT) $(INCS) \
              -ffreestanding -fno-builtin -fno-stack-protector -nostdlib \
              -fno-pie -m64 -mno-red-zone -mgeneral-regs-only \
              -fno-tree-loop-distribute-patterns
CFLAGS_OS   = $(NXLIBC_CFLAGS) -O2 -Wall -Wextra $(STRICT) $(INCS) -mgeneral-regs-only

OBJDIR  = build
OBJS    = $(OBJDIR)/url.o $(OBJDIR)/http.o $(OBJDIR)/neolyx.o
LIB     = $(OBJDIR)/libnxhttp.a
HDRS    = include/nxhttp/*.h src/*.h $(NXTLS)/include/nxtls/*.h

TESTDIR = $(ROOT)/tests/host
TLS_SRCS    = $(wildcard $(NXTLS)/src/*.c)
CRYPTO_SRCS = $(wildcard $(CRYPTO)/src/*.c)

.PHONY: all test clean

all: $(LIB)

$(OBJDIR)/url.o $(OBJDIR)/http.o: $(OBJDIR)/%.o: src/%.c $(HDRS)
	@mkdir -p $(OBJDIR)
	$(CC) $(CFLAGS_CORE) -c $< -o $@

$(OBJDIR)/neolyx.o: src/neolyx.c $(HDRS)
	@mkdir -p $(OBJDIR)
	$(CC) $(CFLAGS_OS) -c $< -o $@

$(LIB): $(OBJS)
	$(AR) rcs $@ $^
	@echo "Built: $@"

$(OBJDIR)/host/nxhttp_test: $(TESTDIR)/nxhttp_test.c $(CORE_SRCS) $(HDRS)
	@mkdir -p $(OBJDIR)/host
	$(HOSTCC) -std=c11 -O1 -g -Wall -Wextra $(STRICT) $(INCS) -DNXH_TESTING \
	    -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -o $@ $< $(CORE_SRCS) $(TLS_SRCS) $(CRYPTO_SRCS)

test: $(LIB) $(OBJDIR)/host/nxhttp_test
	@if nm $(LIB) | grep -q nxh__test; then \
	    echo "ERROR: test hooks were built into $(LIB)"; exit 1; fi
	@if nm -u $(OBJDIR)/url.o $(OBJDIR)/http.o | grep -Eq ' (memset|memcpy|memmove|memcmp|strlen)$$'; then \
	    echo "ERROR: the freestanding core calls C library functions"; exit 1; fi
	$(OBJDIR)/host/nxhttp_test

clean:
	rm -rf $(OBJDIR)
