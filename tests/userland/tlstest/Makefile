# NeolyxOS TLS test - Makefile
#
# Builds tlstest (see tlstest.c) linked with lib/nxhttp, lib/nxtls,
# lib/nxcrypto and nxlibc (only its nxsys_* syscall wrappers, which the
# nxhttp NeolyxOS platform uses).
# Installed on the boot disk as /apps/tlstest (config/image-apps.list).
#
# Build steps:
#   gen_pki.sh       a fresh test PKI in build/pki for tls_server.py
#   gen_roots_h.py   roots_blob.h: the test root plus the build host's CA
#                    bundle (if present), embedded as test data. Which
#                    roots NeolyxOS ships is owner decision D5.
#
# Run the host side before launching tlstest in QEMU:
#   python3 tests/userland/tlstest/tls_server.py tests/userland/tlstest/build/pki

CC = gcc
LD = ld

NXCRYPTO = ../../../lib/nxcrypto
NXTLS    = ../../../lib/nxtls
NXHTTP   = ../../../lib/nxhttp
NXLIBC   = ../../../sdk/libc
SYSTEM_ROOTS ?= /etc/ssl/certs/ca-certificates.crt

CFLAGS = -I../../../kernel/include/core -I$(NXCRYPTO)/include -I$(NXTLS)/include -I$(NXHTTP)/include -I. \
         -ffreestanding -nostdlib -fno-builtin -fno-stack-protector \
         -fno-pie -no-pie -m64 -mno-red-zone -Wall -Wextra -O2 \
         -Werror=implicit-function-declaration -Werror=implicit-int \
         -Werror=int-conversion -Werror=incompatible-pointer-types

LDFLAGS = -nostdlib -static -T linker.ld

TARGET = tlstest
OBJS = tlstest.o
LIBS = $(NXHTTP)/build/libnxhttp.a $(NXTLS)/build/libnxtls.a $(NXCRYPTO)/build/libnxcrypto.a \
       $(NXLIBC)/build/libnxc.a

.PHONY: all clean distclean $(LIBS)

all: $(TARGET)

$(NXCRYPTO)/build/libnxcrypto.a:
	$(MAKE) -C $(NXCRYPTO)

$(NXTLS)/build/libnxtls.a:
	$(MAKE) -C $(NXTLS)

$(NXHTTP)/build/libnxhttp.a:
	$(MAKE) -C $(NXHTTP)

$(NXLIBC)/build/libnxc.a:
	$(MAKE) -C $(NXLIBC)

# Kept across "make clean" (build_all.sh cleans every program) and only
# remade when missing or within 2 days of expiry, so a running
# tls_server.py keeps matching the embedded root. "make distclean" drops it.
roots_blob.h: gen_pki.sh gen_roots_h.py
	./gen_pki.sh --if-needed build/pki
	python3 -I gen_roots_h.py $@ build/pki/root.pem $(SYSTEM_ROOTS)

tlstest.o: roots_blob.h $(NXTLS)/include/nxtls/*.h $(NXHTTP)/include/nxhttp/*.h

$(TARGET): $(OBJS) linker.ld $(LIBS)
	$(LD) $(LDFLAGS) -o $@ $(OBJS) $(LIBS)
	@echo "Built: $(TARGET)"

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET) roots_blob.h

distclean: clean
	rm -rf build
