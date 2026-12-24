# NeolyxOS file system workload - Makefile
#
# Builds the workload of scripts/qemu_fs_cut_test.py (see fswork.c), which puts
# it on a copy of the image itself: it is not part of the system image.

CC = gcc
LD = ld

CFLAGS = -ffreestanding -nostdlib -fno-builtin -fno-stack-protector \
         -fno-pie -no-pie -m64 -mno-red-zone -Wall -Wextra -O2

LDFLAGS = -nostdlib -static -T linker.ld

TARGET = fswork
OBJS = fswork.o

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(OBJS) linker.ld
	$(LD) $(LDFLAGS) -o $@ $(OBJS)
	@echo "Built: $(TARGET)"

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET)
