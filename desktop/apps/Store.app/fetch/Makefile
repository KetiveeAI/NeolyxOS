# store-fetch - the Store's download program (/bin/store-fetch)
#
# Targets: all / store-fetch, clean
#
# Copyright (c) 2025-2026 KetiveeAI

ROOT := $(abspath ../../../..)
include $(ROOT)/sdk/libc/nxlibc.mk

NXCRYPTO := $(ROOT)/lib/nxcrypto
NXTLS    := $(ROOT)/lib/nxtls
NXHTTP   := $(ROOT)/lib/nxhttp

CFLAGS := $(NXLIBC_CFLAGS) -O2 -Wall -Wextra \
          -Werror=implicit-function-declaration -Werror=implicit-int \
          -Werror=int-conversion -Werror=incompatible-pointer-types \
          -I$(NXHTTP)/include -I$(NXTLS)/include -I$(NXCRYPTO)/include -I$(ROOT)/sdk/nxpkg

OBJS := build/main.o build/nxfetch.o
LIBS := $(NXHTTP)/build/libnxhttp.a $(NXTLS)/build/libnxtls.a $(NXCRYPTO)/build/libnxcrypto.a

.PHONY: all clean libs

all: store-fetch

libs:
	@$(MAKE) --no-print-directory -C $(NXCRYPTO)
	@$(MAKE) --no-print-directory -C $(NXTLS)
	@$(MAKE) --no-print-directory -C $(NXHTTP)
	@$(MAKE) --no-print-directory -C $(NXLIBC_DIR)

store-fetch: $(OBJS) libs
	$(LD) $(NXLIBC_LDFLAGS) -o $@ $(NXLIBC_CRT0) $(OBJS) $(LIBS) $(NXLIBC_LIB)
	@echo "Built: $@"

build/%.o: %.c nxfetch.h
	@mkdir -p build
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -rf build store-fetch
