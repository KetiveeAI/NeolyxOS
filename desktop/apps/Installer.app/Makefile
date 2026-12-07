# Installer.app Makefile - NeolyxOS app installer (C on the NxUI C API)
#
# The Installer lists .nxpkg packages and asks the desktop to install them
# over NXBus (see src/installer.c); it checks packages with sdk/nxpkg, the
# same code the desktop and the nxpkg tool use.
#
# Targets:
#   all / bin/installer   freestanding NeolyxOS program (sdk/reox.mk support objects)
#   app-check             check this folder as an application bundle (sdk/package.mk)
#   app-package           build/Installer.nxpkg
#   clean
#
# Copyright (c) 2025-2026 KetiveeAI

include ../../../sdk/reox.mk

BIN_DIR := bin
BIN     := $(BIN_DIR)/installer

NXBUS_DIR := $(NEOLYX_ROOT)/sdk/nxbus
NXBUS_LIB := $(NXBUS_DIR)/libnxbus.a
NXPKG_DIR := $(NEOLYX_ROOT)/sdk/nxpkg

# The package checks run here too (nxapp_check_package); no crypto needed:
# the desktop verifies signatures.
INST_PKG_SRCS := nxpkg.c nxmanifest.c nxapp.c
INST_PKG_OBJS := $(addprefix $(REOX_BUILD_DIR)/nxpkg/,$(INST_PKG_SRCS:.c=.o))
APP_OBJS      := $(REOX_BUILD_DIR)/installer.o $(INST_PKG_OBJS)

INST_CFLAGS := $(REOX_CFLAGS) -fno-builtin -fno-tree-loop-distribute-patterns \
               -I$(NXBUS_DIR) -I$(NXPKG_DIR)

.PHONY: all clean nxrender $(NXBUS_LIB)

all: $(BIN)

APP_PACKAGE_DEPS := $(BIN)
include ../../../sdk/package.mk

nxrender:
	$(MAKE) -C $(NXRENDER_DIR) neolyx

$(NXBUS_LIB):
	$(MAKE) -C $(NXBUS_DIR)

$(BIN): $(APP_OBJS) $(REOX_SUPPORT_OBJS) $(NXBUS_LIB) nxrender
	@mkdir -p $(BIN_DIR)
	$(LD) $(NEOLYX_USER_LDFLAGS) -o $@ $(APP_OBJS) $(REOX_SUPPORT_OBJS) $(NXBUS_LIB) $(NXRENDER_NEOLYX_LIB)
	@echo "Built $(BIN)"

$(REOX_BUILD_DIR)/installer.o: src/installer.c $(NXBUS_DIR)/nxbus.h $(NXBUS_DIR)/nxbus_proto.h $(NXPKG_DIR)/nxapp.h
	@mkdir -p $(dir $@)
	$(CC) $(INST_CFLAGS) -c $< -o $@

$(REOX_BUILD_DIR)/nxpkg/%.o: $(NXPKG_DIR)/%.c $(NXPKG_DIR)/%.h
	@mkdir -p $(dir $@)
	$(CC) $(INST_CFLAGS) -c $< -o $@

clean:
	rm -rf $(BIN_DIR) $(REOX_BUILD_DIR)
