# NeolyxOS SDK - application package targets
#
# Include from an application Makefile (after setting APP_PACKAGE_DEPS to
# whatever builds the program named by "binary" in manifest.npa):
#
#   APP_PACKAGE_DEPS := $(BIN)
#   include ../../../sdk/package.mk
#
# Targets:
#   app-check     check this folder as an application bundle (manifest.npa,
#                 program and icon present)
#   app-package   build $(APP_PACKAGE), an .nxpkg file, then verify it
#   app-info      print the package's manifest fields and file list
#   nxpkg-tool    build the host tool only
#   nxstore-tool  build the host tool for the store's files
#
# Variables (override before the include or on the command line):
#   APP_BUNDLE_DIR   the bundle folder                (default: .)
#   APP_PACKAGE      the package file to write        (default: build/<folder name minus .app>.nxpkg)
#   HOST_CC          compiler for the host tool       (default: gcc)
#
# The package format is specified in System/Library/Specs/nxpkg.md.
# Packages install to /Applications/<name>.app.
#
# Copyright (c) 2025-2026 KetiveeAI

ifndef NXPKG_MK_INCLUDED
NXPKG_MK_INCLUDED := 1

# Do not let this include's rules become the app's default goal.
NXPKG_MK_PREV_GOAL := $(.DEFAULT_GOAL)

NXPKG_SDK_DIR := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))

HOST_CC ?= gcc
NXPKG_TOOL_DIR := $(NXPKG_SDK_DIR)/tools/nxpkg
NXPKG_LIB_DIR  := $(NXPKG_SDK_DIR)/nxpkg
NXPKG          := $(NXPKG_TOOL_DIR)/nxpkg
NXCRYPTO_DIR   := $(patsubst %/,%,$(dir $(NXPKG_SDK_DIR)))/lib/nxcrypto
NXPKG_CRYPTO   := $(addprefix $(NXCRYPTO_DIR)/src/,ed25519.c fe25519.c sha256.c sha512.c util.c)
NXPKG_SRCS     := $(NXPKG_TOOL_DIR)/main.c $(NXPKG_LIB_DIR)/nxpkg.c $(NXPKG_LIB_DIR)/nxmanifest.c \
                  $(NXPKG_LIB_DIR)/nxapp.c $(NXPKG_LIB_DIR)/nxsign.c $(NXPKG_CRYPTO)
NXPKG_HDRS     := $(NXPKG_LIB_DIR)/nxpkg.h $(NXPKG_LIB_DIR)/nxmanifest.h $(NXPKG_LIB_DIR)/nxapp.h \
                  $(NXPKG_LIB_DIR)/nxsign.h
NXPKG_CFLAGS   := -std=c11 -O2 -Wall -Wextra -Werror -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE \
                  -I$(NXPKG_LIB_DIR) -I$(NXCRYPTO_DIR)/include

# nxstore: builds, signs and checks the store's key list and catalogue
NXSTORE        := $(NXPKG_SDK_DIR)/tools/nxstore/nxstore
NXSTORE_SRCS   := $(NXPKG_SDK_DIR)/tools/nxstore/main.c $(filter-out $(NXPKG_TOOL_DIR)/main.c,$(NXPKG_SRCS)) \
                  $(NXPKG_LIB_DIR)/nxcatalogue.c

APP_BUNDLE_DIR ?= .
APP_PACKAGE    ?= build/$(basename $(notdir $(abspath $(APP_BUNDLE_DIR)))).nxpkg

.PHONY: nxpkg-tool nxstore-tool app-check app-package app-info

nxpkg-tool: $(NXPKG)

$(NXPKG): $(NXPKG_SRCS) $(NXPKG_HDRS)
	$(HOST_CC) $(NXPKG_CFLAGS) $(NXPKG_SRCS) -o $@

nxstore-tool: $(NXSTORE)

$(NXSTORE): $(NXSTORE_SRCS) $(NXPKG_HDRS) $(NXPKG_LIB_DIR)/nxcatalogue.h
	$(HOST_CC) $(NXPKG_CFLAGS) $(NXSTORE_SRCS) -o $@

app-check: $(NXPKG) $(APP_PACKAGE_DEPS)
	$(NXPKG) check $(APP_BUNDLE_DIR)

app-package: $(NXPKG) $(APP_PACKAGE_DEPS)
	@mkdir -p $(dir $(APP_PACKAGE))
	$(NXPKG) pack $(APP_BUNDLE_DIR) -o $(APP_PACKAGE)
	$(NXPKG) verify $(APP_PACKAGE)

app-info: app-package
	$(NXPKG) info $(APP_PACKAGE)
	$(NXPKG) list $(APP_PACKAGE)

.DEFAULT_GOAL := $(NXPKG_MK_PREV_GOAL)

endif # NXPKG_MK_INCLUDED
