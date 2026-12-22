# NXVideo - media engine library
#
#   make            same as `make neolyx`
#   make neolyx     build/neolyx/libnxvideo.a for NeolyxOS userland (nxlibc, freestanding x86_64)
#   make host       build/host/libnxvideo.a with the host compiler, for the host tests
#   make check      build the NeolyxOS archive and fail if it needs a symbol
#                   that neither it nor nxlibc defines (lists them)
#   make clean
#
# Sources: every .c under src/core, src/formats, src/codecs, src/codecs/h264
# and src/convert. The H.264 decoder (src/codecs/h264, NXVIDEO_HAVE_H264) is
# part of both builds; `make H264=0` leaves it out.
#
# Copyright (c) 2025-2026 KetiveeAI
# SPDX-License-Identifier: MIT

NXVIDEO_DIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
ROOT        := $(abspath $(NXVIDEO_DIR)/..)

include $(ROOT)/sdk/libc/nxlibc.mk

HOST_CC ?= gcc
AR      ?= ar
NM      ?= nm

BUILD := $(NXVIDEO_DIR)/build

H264 ?= 1

SRCS := $(wildcard $(NXVIDEO_DIR)/src/core/*.c $(NXVIDEO_DIR)/src/formats/*.c \
                  $(NXVIDEO_DIR)/src/codecs/*.c $(NXVIDEO_DIR)/src/convert/*.c)
HDRS := $(wildcard $(NXVIDEO_DIR)/include/nxvideo/*.h $(NXVIDEO_DIR)/src/*.h \
                   $(NXVIDEO_DIR)/src/*/*.h $(NXVIDEO_DIR)/src/codecs/h264/*.h)

INCLUDES := -I$(NXVIDEO_DIR)/include -I$(NXVIDEO_DIR)/src

ifeq ($(H264),1)
SRCS     += $(wildcard $(NXVIDEO_DIR)/src/codecs/h264/*.c)
INCLUDES += -DNXVIDEO_HAVE_H264
endif
WARN     := -Wall -Wextra -Werror

# Host: ordinary hosted C11 with stdio (the FILE reader is built).
HOST_CFLAGS := -std=c11 -O2 $(WARN) $(INCLUDES)

# NeolyxOS: nxlibc headers only. nxlibc has fopen/fread/fseek/ftell/fclose,
# so the FILE reader is built here too (NXVIDEO_NO_STDIO is not set).
NEO_CFLAGS := $(NXLIBC_CFLAGS) -O2 $(WARN) $(INCLUDES) -DNXVIDEO_NEOLYX

HOST_OBJS := $(SRCS:$(NXVIDEO_DIR)/src/%.c=$(BUILD)/host/obj/%.o)
NEO_OBJS  := $(SRCS:$(NXVIDEO_DIR)/src/%.c=$(BUILD)/neolyx/obj/%.o)

HOST_LIB := $(BUILD)/host/libnxvideo.a
NEO_LIB  := $(BUILD)/neolyx/libnxvideo.a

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

$(BUILD)/host/obj/%.o: $(NXVIDEO_DIR)/src/%.c $(HDRS)
	@mkdir -p $(dir $@)
	@echo "  CC(host)    $(<:$(NXVIDEO_DIR)/%=%)"
	@$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@

$(BUILD)/neolyx/obj/%.o: $(NXVIDEO_DIR)/src/%.c $(HDRS) | libc
	@mkdir -p $(dir $@)
	@echo "  CC(neolyx)  $(<:$(NXVIDEO_DIR)/%=%)"
	@$(CC) $(NEO_CFLAGS) -c $< -o $@

# Every symbol the archive leaves undefined must be defined by the archive
# itself or by nxlibc. Weak undefined symbols (w) are allowed to stay unset.
check: $(NEO_LIB) libc
	@$(NM) -u $(NEO_LIB) | awk '$$1 == "U" { print $$2 }' | LC_ALL=C sort -u > $(BUILD)/neolyx/undefined.txt
	@{ $(NM) -g --defined-only $(NEO_LIB); $(NM) -g --defined-only $(NXLIBC_LIB); } \
	    | awk 'NF == 3 { print $$3 }' | LC_ALL=C sort -u > $(BUILD)/neolyx/defined.txt
	@LC_ALL=C comm -23 $(BUILD)/neolyx/undefined.txt $(BUILD)/neolyx/defined.txt > $(BUILD)/neolyx/missing.txt
	@if [ -s $(BUILD)/neolyx/missing.txt ]; then \
	    echo "nxvideo check: undefined symbols that neither the archive nor nxlibc defines:"; \
	    sed 's/^/  /' $(BUILD)/neolyx/missing.txt; \
	    exit 1; \
	fi
	@echo "nxvideo check: every symbol of $(NEO_LIB) is in the archive or nxlibc -> PASS"

# Only this Makefile's output; anything else under build/ is left alone.
clean:
	rm -rf $(BUILD)/host $(BUILD)/neolyx
