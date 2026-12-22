# NXAudio - audio decoding, mixing and output library
#
#   make            same as `make neolyx`
#   make neolyx     build/neolyx/libnxaudio.a for NeolyxOS userland (nxlibc, freestanding x86_64)
#   make host       build/host/libnxaudio.a with the host compiler, for the host tests
#   make check      build the NeolyxOS archive and fail if it needs a symbol
#                   that neither it nor nxlibc defines (lists them)
#   make clean
#
# Sources: every .c under src/core, src/codecs, src/dsp and src/out, plus
# src/sink (the NXVideo audio sink adapter) when NXVideo's headers are
# present. The adapter needs only NXVideo's types, no NXVideo code.
#
# Copyright (c) 2025-2026 KetiveeAI
# SPDX-License-Identifier: MIT

NXAUDIO_DIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
ROOT        := $(abspath $(NXAUDIO_DIR)/..)

include $(ROOT)/sdk/libc/nxlibc.mk

HOST_CC ?= gcc
AR      ?= ar
NM      ?= nm

BUILD := $(NXAUDIO_DIR)/build

SRCS := $(wildcard $(NXAUDIO_DIR)/src/core/*.c $(NXAUDIO_DIR)/src/codecs/*.c \
                  $(NXAUDIO_DIR)/src/dsp/*.c $(NXAUDIO_DIR)/src/out/*.c)
HDRS := $(wildcard $(NXAUDIO_DIR)/include/nxaudio/*.h $(NXAUDIO_DIR)/src/*.h \
                   $(NXAUDIO_DIR)/src/*/*.h)

INCLUDES := -I$(NXAUDIO_DIR)/include -I$(NXAUDIO_DIR)/src
WARN     := -Wall -Wextra -Werror

NXVIDEO_INC := $(ROOT)/nxvideo/include
ifneq ($(wildcard $(NXVIDEO_INC)/nxvideo/nxvideo.h),)
SRCS     += $(wildcard $(NXAUDIO_DIR)/src/sink/*.c)
INCLUDES += -I$(NXVIDEO_INC)
endif

# Host: ordinary hosted C11 with stdio (FILE reader and WAV-file backend).
HOST_CFLAGS := -std=c11 -O2 $(WARN) $(INCLUDES)

# NeolyxOS: nxlibc headers only. nxlibc has fopen/fread/fwrite/fseek/ftell/
# fclose, so the FILE reader and the WAV-file backend are built here too
# (NXAUDIO_NO_STDIO is not set).
NEO_CFLAGS := $(NXLIBC_CFLAGS) -O2 $(WARN) $(INCLUDES) -DNXAUDIO_NEOLYX

HOST_OBJS := $(SRCS:$(NXAUDIO_DIR)/src/%.c=$(BUILD)/host/obj/%.o)
NEO_OBJS  := $(SRCS:$(NXAUDIO_DIR)/src/%.c=$(BUILD)/neolyx/obj/%.o)

HOST_LIB := $(BUILD)/host/libnxaudio.a
NEO_LIB  := $(BUILD)/neolyx/libnxaudio.a

.PHONY: all neolyx host check clean libc

all: neolyx

neolyx: $(NEO_LIB)

host: $(HOST_LIB)

# nxlibc is built first, as tests/userland/libctest does; its own Makefile
# decides whether anything is out of date.
libc:
	@$(MAKE) --no-print-directory -C $(NXLIBC_DIR)

$(HOST_LIB): $(HOST_OBJS)
	@mkdir -p $(dir $@)
	rm -f $@
	$(AR) rcs $@ $(HOST_OBJS)
	@echo "Built: $@"

$(NEO_LIB): $(NEO_OBJS) | libc
	@mkdir -p $(dir $@)
	rm -f $@
	$(AR) rcs $@ $(NEO_OBJS)
	@echo "Built: $@"

$(BUILD)/host/obj/%.o: $(NXAUDIO_DIR)/src/%.c $(HDRS)
	@mkdir -p $(dir $@)
	@echo "  CC(host)    $(<:$(NXAUDIO_DIR)/%=%)"
	@$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@

$(BUILD)/neolyx/obj/%.o: $(NXAUDIO_DIR)/src/%.c $(HDRS) | libc
	@mkdir -p $(dir $@)
	@echo "  CC(neolyx)  $(<:$(NXAUDIO_DIR)/%=%)"
	@$(CC) $(NEO_CFLAGS) -c $< -o $@

# Every symbol the archive leaves undefined must be defined by the archive
# itself or by nxlibc. Weak undefined symbols (w) are allowed to stay unset.
check: $(NEO_LIB) libc
	@$(NM) -u $(NEO_LIB) | awk '$$1 == "U" { print $$2 }' | LC_ALL=C sort -u > $(BUILD)/neolyx/undefined.txt
	@{ $(NM) -g --defined-only $(NEO_LIB); $(NM) -g --defined-only $(NXLIBC_LIB); } \
	    | awk 'NF == 3 { print $$3 }' | LC_ALL=C sort -u > $(BUILD)/neolyx/defined.txt
	@LC_ALL=C comm -23 $(BUILD)/neolyx/undefined.txt $(BUILD)/neolyx/defined.txt > $(BUILD)/neolyx/missing.txt
	@if [ -s $(BUILD)/neolyx/missing.txt ]; then \
	    echo "nxaudio check: undefined symbols that neither the archive nor nxlibc defines:"; \
	    sed 's/^/  /' $(BUILD)/neolyx/missing.txt; \
	    exit 1; \
	fi
	@echo "nxaudio check: every symbol of $(NEO_LIB) is in the archive or nxlibc -> PASS"

# Only this Makefile's output; anything else under build/ is left alone.
clean:
	rm -rf $(BUILD)/host $(BUILD)/neolyx
