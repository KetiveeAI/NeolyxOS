# NeolyxOS personaltest - Makefile
#
# See personaltest.c. Installed as /apps/personaltest (config/image-apps.list).

ROOT := $(abspath ../../..)
include $(ROOT)/sdk/libc/nxlibc.mk

CFLAGS = $(NXLIBC_CFLAGS) -O2 -Wall -Wextra \
         -Werror=implicit-function-declaration -Werror=implicit-int \
         -Werror=int-conversion -Werror=incompatible-pointer-types

TARGET = personaltest
OBJS = personaltest.o

.PHONY: all clean libc

all: $(TARGET)

libc:
	@$(MAKE) --no-print-directory -C $(NXLIBC_DIR)

$(TARGET): $(OBJS) libc
	$(LD) $(NXLIBC_LDFLAGS) -o $@ $(NXLIBC_CRT0) $(OBJS) $(NXLIBC_LIB)
	@echo "Built: $(TARGET)"

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET)
