# Calculator.app Makefile - NeolyxOS Calculator written in REOX
#
# Targets:
#   all / bin/calculator   REOX -> C -> freestanding NeolyxOS ELF (via sdk/reox.mk)
#   gen                    only generate src/calculator.c from src/calculator.rx
#   legacy                 the previous C implementation (legacy/, reference only)
#   app-check              check this folder as an application bundle (sdk/package.mk)
#   app-package            build/Calculator.nxpkg, the installable package
#   app-info               print what the package contains
#   clean
#
# Copyright (c) 2025 KetiveeAI

include ../../../sdk/reox.mk

APP_NAME  := calculator
BIN_DIR   := bin
BIN       := $(BIN_DIR)/$(APP_NAME)

REOX_SRCS  := src/calculator.rx
REOX_GEN_C := $(REOX_SRCS:.rx=.c)
APP_OBJS   := $(REOX_GEN_C:.c=.o)

# Keep the generated C: it is a build artefact but useful for review.
.SECONDARY: $(REOX_GEN_C)
.PRECIOUS: $(REOX_GEN_C)

.PHONY: all gen legacy clean info

all: $(BIN)

# Packaging: the package needs the built program.
APP_PACKAGE_DEPS := $(BIN)
include ../../../sdk/package.mk

gen: $(REOX_GEN_C)

$(BIN): $(APP_OBJS) $(REOX_SUPPORT_OBJS) $(REOX_LDLIBS)
	@mkdir -p $(BIN_DIR)
	$(LD) $(NEOLYX_USER_LDFLAGS) -o $@ $(APP_OBJS) $(REOX_SUPPORT_OBJS) $(REOX_LDLIBS)
	@echo "Built $(BIN) (REOX runtime library: $(if $(filter 1,$(REOX_RUNTIME_AVAILABLE)),$(REOX_RUNTIME_LIB),not linked - $(REOX_RUNTIME_LIB) is absent))"

%.o: %.c
	$(CC) $(REOX_CFLAGS) -c $< -o $@

legacy:
	$(MAKE) -C legacy standalone

clean:
	rm -f $(APP_OBJS) $(REOX_GEN_C) $(BIN)
	rm -rf $(REOX_BUILD_DIR)
	-$(MAKE) -C legacy clean >/dev/null 2>&1

info: reox-info
	@echo "REOX_SRCS = $(REOX_SRCS)"

# ---- host-side engine test -------------------------------------------------
# Compiles the generated C on the development host (no NeolyxOS syscalls)
# together with NxUI, the host nxrender library and the host REOX runtime
# (librx_linux.a: generated C uses rx_string and ARC), and checks the engine
# through the same hooks the buttons use.
HOST_CC      ?= gcc
HOST_CFLAGS  := -Wall -Wextra -std=c11 -O1 -g \
                -I$(REOX_SDK_DIR)/nxui -I$(NXRENDER_DIR)/include $(REOX_RUNTIME_INCLUDES)
HOST_NXRENDER := $(NXRENDER_DIR)/build/host/libnxrender_host.a
HOST_RX_LIB   ?= $(REOX_RUNTIME_DIR)/librx_linux.a
# librx_linux.a uses SDL2 when the host has it (the REOX runtime Makefile asks
# pkg-config the same question), so the test has to link it then.
HOST_SDL_LIBS := $(shell pkg-config --libs sdl2 2>/dev/null)
TEST_BIN := $(REOX_BUILD_DIR)/host/engine_test

.PHONY: test
test: $(TEST_BIN)
	$(TEST_BIN)

$(TEST_BIN): test/engine_test.c $(REOX_GEN_C) $(REOX_SDK_DIR)/nxui/nxui.c $(HOST_NXRENDER) $(HOST_RX_LIB)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS) -Dmain=calc_main -c $(REOX_GEN_C) -o $(REOX_BUILD_DIR)/host/calculator.o
	$(HOST_CC) $(HOST_CFLAGS) -c $(REOX_SDK_DIR)/nxui/nxui.c -o $(REOX_BUILD_DIR)/host/nxui.o
	$(HOST_CC) $(HOST_CFLAGS) test/engine_test.c $(REOX_BUILD_DIR)/host/calculator.o \
	    $(REOX_BUILD_DIR)/host/nxui.o $(HOST_NXRENDER) $(HOST_RX_LIB) $(HOST_SDL_LIBS) -lm -o $@

$(HOST_RX_LIB):
	@echo "missing $@: build it with 'make -C $(REOX_RUNTIME_DIR) linux'" >&2
	@exit 1

# Always let nxrender's own Makefile decide whether the host lib is stale.
.PHONY: $(HOST_NXRENDER)
$(HOST_NXRENDER):
	$(MAKE) -C $(NXRENDER_DIR) host-test-lib
