# NxUI widget tree host test (see tree_test.c)
#
# Runs on the development host only: the real NxUI (sdk/nxui/nxui.c, built
# with -DNXUI_HOST_TEST) on the host nxrender library, under the address and
# undefined-behaviour checkers. No REOX compiler is needed.
#
# Targets: test (default), clean
#
# Copyright (c) 2025 KetiveeAI

ROOT         := ../../..
NXUI_DIR     := $(ROOT)/sdk/nxui
NXRENDER_DIR := $(ROOT)/gui/nxrender_c

HOST_CC       ?= gcc
HOST_CFLAGS   := -Wall -Wextra -std=c11 -O1 -g -fsanitize=address,undefined \
                 -DNXUI_HOST_TEST -I$(NXUI_DIR) -I$(NXRENDER_DIR)/include
HOST_NXRENDER := $(NXRENDER_DIR)/build/host/libnxrender_host.a
BUILD_DIR     := build
TEST_BIN      := $(BUILD_DIR)/tree_test

.PHONY: all test clean
all: test

test: $(TEST_BIN)
	$(TEST_BIN)

$(TEST_BIN): tree_test.c $(NXUI_DIR)/nxui.c $(NXUI_DIR)/nxui.h $(HOST_NXRENDER)
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) $(HOST_CFLAGS) tree_test.c $(NXUI_DIR)/nxui.c $(HOST_NXRENDER) -lm -o $@

# Always let nxrender's own Makefile decide whether the host lib is stale.
.PHONY: $(HOST_NXRENDER)
$(HOST_NXRENDER):
	$(MAKE) -C $(NXRENDER_DIR) host-test-lib

clean:
	rm -rf $(BUILD_DIR)
