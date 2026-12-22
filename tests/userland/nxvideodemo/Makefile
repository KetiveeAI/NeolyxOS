# nxvideodemo - plays a built-in Motion JPEG clip and an H.264 clip in a window (NXVideo + libnxwindow)
#
# Links nxlibc, libnxwindow and libnxvideo (nxvideo/, `make -C nxvideo neolyx`).
# clip.avi is turned into clip_data.h with xxd at build time; make_clip.sh
# records how clip.avi was made.
#
# Copyright (c) 2025-2026 KetiveeAI
# SPDX-License-Identifier: MIT

ROOT := $(abspath ../../..)
include $(ROOT)/sdk/libc/nxlibc.mk

NXWINDOW_DIR := $(ROOT)/sdk/nxwindow
NXWINDOW_LIB := $(NXWINDOW_DIR)/libnxwindow.a
NXVIDEO_DIR  := $(ROOT)/nxvideo
NXVIDEO_LIB  := $(NXVIDEO_DIR)/build/neolyx/libnxvideo.a

TARGET := nxvideodemo
OBJS   := nxvideodemo.o

CFLAGS := $(NXLIBC_CFLAGS) -O2 -Wall -Wextra \
          -Werror=implicit-function-declaration -Werror=implicit-int \
          -Werror=int-conversion -Werror=incompatible-pointer-types \
          -I$(NXWINDOW_DIR) -I$(NXVIDEO_DIR)/include \
          -I$(ROOT)/desktop/include -I$(ROOT)/kernel/include/core

.PHONY: all clean libc nxwindow nxvideo

all: $(TARGET)

libc:
	@$(MAKE) --no-print-directory -C $(NXLIBC_DIR)

# Always ask the libraries' own Makefiles, so source changes are picked up
nxwindow:
	@$(MAKE) --no-print-directory -C $(NXWINDOW_DIR)

nxvideo:
	@$(MAKE) --no-print-directory -C $(NXVIDEO_DIR) neolyx

clip_data.h: clip.avi
	xxd -i clip.avi > $@.tmp && mv $@.tmp $@

clip_h264_data.h: clip_h264.mp4
	xxd -i clip_h264.mp4 > $@.tmp && mv $@.tmp $@

nxvideodemo.o: nxvideodemo.c clip_data.h clip_h264_data.h
	$(CC) $(CFLAGS) -c $< -o $@

$(TARGET): $(OBJS) libc nxwindow nxvideo
	$(LD) $(NXLIBC_LDFLAGS) -o $@ $(NXLIBC_CRT0) $(OBJS) $(NXVIDEO_LIB) $(NXWINDOW_LIB) $(NXLIBC_LIB)
	@echo "Built: $(TARGET)"

clean:
	rm -f $(OBJS) $(TARGET) clip_data.h clip_data.h.tmp clip_h264_data.h clip_h264_data.h.tmp
