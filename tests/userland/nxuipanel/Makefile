# NeolyxOS nxuipanel - a REOX app declared as a panel (see nxuipanel.rx)
#
# Targets:
#   all / nxuipanel   REOX -> C -> freestanding NeolyxOS ELF (via sdk/reox.mk)
#   gen            only generate nxuipanel.c from nxuipanel.rx
#   test           host test: the same REOX code against the real NxUI, with
#                  clicks, updates and resizes given to NxUI directly (test/host_test.c)
#   clean
#
# Needs a reoxc that searches REOX_IMPORT_PATH (reoxc with -I support): the
# SDK's compiler wrapper puts sdk/modules there so `import nxui;` is found.
#
# Copyright (c) 2025 KetiveeAI

include ../../../sdk/reox.mk

TARGET     := nxuipanel
REOX_SRCS  := nxuipanel.rx
REOX_GEN_C := $(REOX_SRCS:.rx=.c)
APP_OBJS   := $(REOX_GEN_C:.c=.o)

.SECONDARY: $(REOX_GEN_C)
.PRECIOUS: $(REOX_GEN_C)

.PHONY: all gen test clean
all: $(TARGET)

gen: $(REOX_GEN_C)

# The module is part of the program: regenerate when it changes
$(REOX_GEN_C): $(REOX_SDK_DIR)/modules/nxui.rx

$(TARGET): $(APP_OBJS) $(REOX_SUPPORT_OBJS) $(REOX_LDLIBS)
	$(LD) $(NEOLYX_USER_LDFLAGS) -o $@ $(APP_OBJS) $(REOX_SUPPORT_OBJS) $(REOX_LDLIBS)
	@echo "Built: $(TARGET)"

%.o: %.c
	$(CC) $(REOX_CFLAGS) -c $< -o $@

# ---- host test ---------------------------------------------------------------
HOST_CC       ?= gcc
HOST_CFLAGS   := -Wall -Wextra -std=c11 -O1 -g -fsanitize=address,undefined \
                 -I$(REOX_SDK_DIR)/nxui -I$(NXRENDER_DIR)/include $(REOX_RUNTIME_INCLUDES)
HOST_NXRENDER := $(NXRENDER_DIR)/build/host/libnxrender_host.a
HOST_RX_LIB   ?= $(REOX_RUNTIME_DIR)/librx_linux.a
# librx_linux.a uses SDL2 when the host has it, so the test links it then.
HOST_SDL_LIBS := $(shell pkg-config --libs sdl2 2>/dev/null)
HOST_DIR      := $(REOX_BUILD_DIR)/host
TEST_BIN      := $(HOST_DIR)/host_test

test: $(TEST_BIN)
	$(TEST_BIN)

$(TEST_BIN): test/host_test.c $(REOX_GEN_C) $(REOX_SDK_DIR)/nxui/nxui.c $(REOX_SDK_DIR)/nxui/nxui.h $(HOST_NXRENDER) $(HOST_RX_LIB)
	@mkdir -p $(HOST_DIR)
	$(HOST_CC) $(HOST_CFLAGS) -Dmain=nxuipanel_main -c $(REOX_GEN_C) -o $(HOST_DIR)/nxuipanel.o
	$(HOST_CC) $(HOST_CFLAGS) -DNXUI_HOST_TEST -c $(REOX_SDK_DIR)/nxui/nxui.c -o $(HOST_DIR)/nxui.o
	$(HOST_CC) $(HOST_CFLAGS) test/host_test.c $(HOST_DIR)/nxuipanel.o $(HOST_DIR)/nxui.o \
	    $(HOST_NXRENDER) $(HOST_RX_LIB) $(HOST_SDL_LIBS) -lm -o $@

$(HOST_RX_LIB):
	@echo "missing $@: build it with 'make -C $(REOX_RUNTIME_DIR) linux'" >&2
	@exit 1

# Always let nxrender's own Makefile decide whether the host lib is stale.
.PHONY: $(HOST_NXRENDER)
$(HOST_NXRENDER):
	$(MAKE) -C $(NXRENDER_DIR) host-test-lib

clean:
	rm -f $(APP_OBJS) $(REOX_GEN_C) $(TARGET)
	rm -rf $(REOX_BUILD_DIR)
