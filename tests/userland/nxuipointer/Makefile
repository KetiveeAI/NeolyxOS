# NxUI pointer events - host test
#
# nxui_widget_on_pointer against the real NxUI and the host nxrender
# library, under the address and undefined-behaviour checkers: which widget
# a press goes to, capture until release, cancel when the widget leaves the
# tree, and that destroyed widgets leave no handler behind.
#
#   make test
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
TEST_BIN      := $(BUILD_DIR)/pointer_test

.PHONY: all test clean
all: test

test: $(TEST_BIN)
	$(TEST_BIN)

$(TEST_BIN): pointer_test.c $(NXUI_DIR)/nxui.c $(NXUI_DIR)/nxui.h $(HOST_NXRENDER)
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) $(HOST_CFLAGS) pointer_test.c $(NXUI_DIR)/nxui.c $(HOST_NXRENDER) -lm -o $@

# Always let nxrender's own Makefile decide whether the host lib is stale.
.PHONY: $(HOST_NXRENDER)
$(HOST_NXRENDER):
	$(MAKE) -C $(NXRENDER_DIR) host-test-lib

clean:
	rm -rf $(BUILD_DIR)
