# fetchtest - in-QEMU test of /bin/store-fetch (see fetchtest.c)
#
# Copyright (c) 2025-2026 KetiveeAI
# SPDX-License-Identifier: MIT

ROOT := $(abspath ../../..)
include $(ROOT)/sdk/libc/nxlibc.mk

FETCH  := $(ROOT)/desktop/apps/Store.app/fetch
CFLAGS := $(NXLIBC_CFLAGS) -O2 -Wall -Wextra -I$(FETCH) \
          -Werror=implicit-function-declaration -Werror=implicit-int \
          -Werror=int-conversion -Werror=incompatible-pointer-types

.PHONY: all clean libc

all: fetchtest

libc:
	@$(MAKE) --no-print-directory -C $(NXLIBC_DIR)

fetchtest: fetchtest.o fetch_client.o libc
	$(LD) $(NXLIBC_LDFLAGS) -o $@ $(NXLIBC_CRT0) fetchtest.o fetch_client.o $(NXLIBC_LIB)
	@echo "Built: $@"

fetchtest.o: fetchtest.c $(FETCH)/fetch_client.h
	$(CC) $(CFLAGS) -c $< -o $@

# The desktop's syscall wrappers, as in the Store
fetch_client.o: $(FETCH)/fetch_client.c $(FETCH)/fetch_client.h
	$(CC) $(CFLAGS) -I$(ROOT)/desktop/include -I$(ROOT)/kernel/include/core -c $< -o $@

clean:
	rm -f *.o fetchtest
