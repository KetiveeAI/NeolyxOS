# NeolyxOS NXBus test - Makefile
#
# Builds the NXBus test (see bustest.c) against sdk/nxbus.
# Install it on the boot disk as /apps/bustest to make it launchable from
# the desktop's app drawer (rebuild_image.sh does this).

CC = gcc
LD = ld

ROOT := ../../..
NXBUS_DIR := $(ROOT)/sdk/nxbus
NXBUS_LIB := $(NXBUS_DIR)/libnxbus.a

CFLAGS = -ffreestanding -nostdlib -fno-builtin -fno-stack-protector \
         -fno-pie -no-pie -m64 -mno-red-zone -Wall -Wextra -O2 \
         -fno-tree-loop-distribute-patterns \
         -I$(NXBUS_DIR) -I$(ROOT)/desktop/include -I$(ROOT)/kernel/include/core

LDFLAGS = -nostdlib -static -T linker.ld

TARGET = bustest
OBJS = bustest.o

.PHONY: all clean $(NXBUS_LIB)

all: $(TARGET)

$(NXBUS_LIB):
	$(MAKE) -C $(NXBUS_DIR)

$(TARGET): $(OBJS) $(NXBUS_LIB) linker.ld
	$(LD) $(LDFLAGS) -o $@ $(OBJS) $(NXBUS_LIB)
	@echo "Built: $(TARGET)"

%.o: %.c $(NXBUS_DIR)/nxbus.h $(NXBUS_DIR)/nxbus_proto.h
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET)
