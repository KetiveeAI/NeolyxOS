# NeolyxOS cursor shape and clipboard test - Makefile
#
# Builds the window protocol 1.3 test (see cliptest.c). It includes
# sdk/nxwindow/nxwindow.c itself, to send broken messages on the library's
# connection. Installed as /apps/cliptest (config/image-apps.list).

CC = gcc
LD = ld

ROOT := ../../..
NXWINDOW_DIR := $(ROOT)/sdk/nxwindow

CFLAGS = -ffreestanding -nostdlib -fno-builtin -fno-stack-protector \
         -fno-pie -no-pie -m64 -mno-red-zone -Wall -Wextra -O2 \
         -fno-tree-loop-distribute-patterns \
         -I$(NXWINDOW_DIR) -I$(ROOT)/desktop/include -I$(ROOT)/kernel/include/core

LDFLAGS = -nostdlib -static -T linker.ld

TARGET = cliptest
OBJS = cliptest.o

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(OBJS) linker.ld
	$(LD) $(LDFLAGS) -o $@ $(OBJS)
	@echo "Built: $(TARGET)"

%.o: %.c $(NXWINDOW_DIR)/nxwindow.c $(NXWINDOW_DIR)/nxwindow.h $(NXWINDOW_DIR)/nxwin_proto.h
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET)
