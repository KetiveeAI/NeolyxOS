# nxtls - NeolyxOS TLS 1.3 client library (X.509, key schedule, records)
#
#   make           build build/libnxtls.a for NeolyxOS (freestanding, x86_64);
#                  link it together with lib/nxcrypto/build/libnxcrypto.a
#   make test      build the host tests and run them against the published
#                  vectors (downloads them once, see
#                  tests/host/crypto_fetch_vectors.sh)
#   make clean
#
# Freestanding like nxcrypto: no libc, no allocation, general-purpose
# registers only. -Werror on the warnings GCC 15 turns into errors.
#
# Copyright (c) 2025 KetiveeAI
# SPDX-License-Identifier: MIT

CC      ?= gcc
AR      ?= ar
HOSTCC  ?= gcc

CRYPTO  = ../nxcrypto
SRCS    = src/der.c src/names.c src/x509.c src/x509_verify.c \
          src/tls13_keys.c src/tls13_record.c src/tls_client.c src/roots.c
CRYPTO_SRCS = $(wildcard $(CRYPTO)/src/*.c)

STRICT  = -Werror=implicit-function-declaration -Werror=implicit-int \
          -Werror=int-conversion -Werror=incompatible-pointer-types

INCS    = -Iinclude -I$(CRYPTO)/include

CFLAGS_TARGET = -std=c11 -O2 -Wall -Wextra $(STRICT) $(INCS) \
                -ffreestanding -fno-builtin -fno-stack-protector -nostdlib \
                -fno-pie -m64 -mno-red-zone -mgeneral-regs-only

CFLAGS_HOST   = -std=c11 -O2 -Wall -Wextra $(STRICT) $(INCS)

OBJDIR  = build
OBJS    = $(SRCS:src/%.c=$(OBJDIR)/%.o)
LIB     = $(OBJDIR)/libnxtls.a
HDRS    = include/nxtls/*.h src/*.h $(CRYPTO)/include/nxcrypto.h $(CRYPTO)/include/nxcrypto/*.h

TESTDIR = ../../tests/host
TESTS   = crypto_x509_test crypto_x509_limbo_test crypto_tls13_trace_test \
          crypto_tls13_client_test crypto_roots_test

.PHONY: all test clean

all: $(LIB)

$(OBJDIR)/%.o: src/%.c $(HDRS)
	@mkdir -p $(OBJDIR)
	$(CC) $(CFLAGS_TARGET) -c $< -o $@

$(LIB): $(OBJS)
	$(AR) rcs $@ $^
	@echo "Built: $@"

# The TLS client test uses the NXT_TESTING hooks (src/tls13.h); they
# exist only in that test binary.
$(OBJDIR)/host/crypto_tls13_client_test: TEST_DEFS = -DNXT_TESTING

$(OBJDIR)/host/%: $(TESTDIR)/%.c $(SRCS) $(CRYPTO_SRCS) $(HDRS) $(TESTDIR)/crypto_vec.h $(TESTDIR)/crypto_json.h $(TESTDIR)/crypto_pem.h $(TESTDIR)/crypto_certgen.h
	@mkdir -p $(OBJDIR)/host
	$(HOSTCC) $(CFLAGS_HOST) $(TEST_DEFS) -o $@ $< $(SRCS) $(CRYPTO_SRCS)

# C++ callers (apps such as Zepra): the headers must compile as C++ and
# the C symbols must link unmangled. The C sources are compiled as C by
# HOSTCC into CXX_OBJS, the test itself by HOSTCXX.
HOSTCXX  ?= g++
CXX_SRCS  = $(SRCS) $(CRYPTO_SRCS)
CXX_OBJS  = $(addprefix $(OBJDIR)/host/cxx/,$(subst /,_,$(CXX_SRCS:.c=.o)))

define cxx_obj_rule
$(OBJDIR)/host/cxx/$(subst /,_,$(1:.c=.o)): $(1) $(HDRS)
	@mkdir -p $(OBJDIR)/host/cxx
	$(HOSTCC) $(CFLAGS_HOST) -c $(1) -o $$@
endef
$(foreach f,$(CXX_SRCS),$(eval $(call cxx_obj_rule,$(f))))

$(OBJDIR)/host/crypto_cxx_link_test: $(TESTDIR)/crypto_cxx_link_test.cpp $(CXX_OBJS)
	$(HOSTCXX) -std=c++20 -O2 -Wall -Wextra -Werror $(INCS) -o $@ $< $(CXX_OBJS)

test: $(LIB) $(TESTS:%=$(OBJDIR)/host/%) $(OBJDIR)/host/crypto_cxx_link_test
	@if nm $(LIB) | grep -q nxt__tls_test; then \
	    echo "ERROR: test hooks were built into $(LIB)"; exit 1; fi
	@set -e; V=$$($(TESTDIR)/crypto_fetch_vectors.sh); \
	for t in $(TESTS); do $(OBJDIR)/host/$$t "$$V"; done; \
	$(OBJDIR)/host/crypto_cxx_link_test

clean:
	rm -rf $(OBJDIR)
