# NeolyxOS view host - built-in desktop views as their own processes
#
#   files/Files   the Path view (system file browser) -> /apps/Path
#   notes/Notes   the Notes view (text editor)         -> /apps/Notes
#   taskmgr/TaskManager  the Task Manager view         -> /apps/TaskManager
#   settings/Settings    the System Settings view      -> /apps/Settings
#   store/Store   the Store (desktop/apps/Store.app)   -> /apps/Store
#
# Each program links one view from desktop/shell/views with the NxUI
# toolkit (desktop/shell/nxui.c in app mode), NXCanvas, the icon set,
# libnxwindow and the view host. Objects go to build/, never next to the
# desktop's own objects (the desktop links the same sources).
#
# Copyright (c) 2025 KetiveeAI

CC ?= gcc
LD ?= ld

ROOT    := $(abspath ../..)
DESKTOP := $(ROOT)/desktop
NXWINDOW_DIR := $(ROOT)/sdk/nxwindow
NXBUS_DIR    := $(ROOT)/sdk/nxbus
BUILD   := build

EXTRA_CFLAGS ?=
CFLAGS := -Wall -Wextra -std=c11 -O2 -ffreestanding -fno-stack-protector -mno-red-zone \
          -fno-builtin -fno-tree-loop-distribute-patterns \
          -U_FORTIFY_SOURCE -D__NEOLYXOS__ $(EXTRA_CFLAGS) \
          -I. -I$(DESKTOP)/include -I$(DESKTOP)/shell -I$(DESKTOP)/lib/nximage \
          -I$(ROOT)/gui/nxrender_c/include -I$(ROOT)/kernel/include \
          -I$(ROOT)/kernel/include/drivers -I$(ROOT)/kernel/include/core \
          -I$(NXWINDOW_DIR) -I$(NXBUS_DIR) -I$(ROOT)/config
LDFLAGS := -nostdlib -T $(DESKTOP)/user.ld

# Toolkit shared by every hosted view (paths relative to desktop/)
TOOLKIT_SRC := shell/nxui.c shell/nxui_cursor.c lib/nxframe.c lib/nxfont_registry.c \
               lib/nxicons/nxicons.c lib/nxicons/nxapp_icons.c lib/nxicons/nxicon_pack.c \
               lib/nxcanvas/nxc_core.c lib/nxcanvas/nxc_math.c lib/nxcanvas/nxc_paint.c \
               lib/nxcanvas/nxc_raster.c lib/nxcanvas/nxc_shapes.c lib/nxcanvas/nxc_image.c \
               lib/nxcanvas/nxc_effects.c lib/nxcanvas/nxc_font.c lib/nxcanvas/nxc_text.c \
               lib/nx_malloc.c lib/libc_stubs.c
TOOLKIT_ASM := shell/nxui_assets.S shell/nxicon_pack.S
HOST_SRC    := viewhost.c viewhost_menubar.c

FILES_VIEW_SRC := shell/views/path_view.c lib/nxpath_relay.c

d2o = $(patsubst %.c,$(BUILD)/desktop/%.o,$(1))
TOOLKIT_OBJ := $(call d2o,$(TOOLKIT_SRC)) $(patsubst %.S,$(BUILD)/desktop/%.o,$(TOOLKIT_ASM))
HOST_OBJ    := $(patsubst %.c,$(BUILD)/host/%.o,$(HOST_SRC))
FILES_OBJ   := $(BUILD)/host/files/files_main.o $(BUILD)/host/files/files_shell.o \
               $(call d2o,$(FILES_VIEW_SRC))

NOTES_VIEW_SRC := shell/views/notes_view.c lib/nxpath_relay.c
NOTES_OBJ   := $(BUILD)/host/notes/notes_main.o $(call d2o,$(NOTES_VIEW_SRC))

TASKMGR_VIEW_SRC := shell/views/taskmgr_view.c lib/nxproc.c lib/nxglass.c
TASKMGR_OBJ := $(BUILD)/host/taskmgr/taskmgr_main.o $(call d2o,$(TASKMGR_VIEW_SRC))

SETTINGS_VIEW_SRC := shell/views/settings_view.c shell/views/settings_ui.c shell/views/settings_util.c \
                     shell/views/settings_client.c shell/views/settings_dock_adapter.c \
                     shell/views/settings_sysinfo.c shell/views/settings_panes_system.c \
                     shell/views/settings_panes_look.c shell/views/settings_panes_input.c \
                     shell/views/settings_panes_security.c shell/views/settings_network_pane.c \
                     shell/settings_check.c lib/nxglass.c lib/nxnet.c lib/nxpolicy.c lib/nxpassword.c \
                     lib/nxsec_platform.c
SETTINGS_OBJ := $(BUILD)/host/settings/settings_main.o $(call d2o,$(SETTINGS_VIEW_SRC))

# The Store: its window and logic, the formats of its lists, NXBus
STORE_APP   := $(DESKTOP)/apps/Store.app
STORE_VIEW_SRC := lib/nxglass.c lib/nxpath_relay.c apps/Store.app/src/store_view.c apps/Store.app/src/store_model.c \
               apps/Store.app/fetch/fetch_client.c
STORE_SDK_SRC := nxpkg/nxstore.c nxpkg/nxcatalogue.c nxpkg/nxinstall.c nxpkg/nxapp.c nxpkg/nxsign.c nxpkg/nxpkg.c \
               nxpkg/nxmanifest.c
STORE_CRYPTO := util sha256 sha512 fe25519 ed25519
STORE_OBJ   := $(BUILD)/host/store/store_main.o $(call d2o,$(STORE_VIEW_SRC)) $(patsubst %.c,$(BUILD)/sdk/%.o,$(STORE_SDK_SRC)) \
               $(patsubst %,$(BUILD)/crypto/%.o,$(STORE_CRYPTO))
$(STORE_OBJ): CFLAGS += -I$(ROOT)/sdk/nxpkg -I$(ROOT)/sdk/nxbus -I$(ROOT)/lib/nxcrypto/include -I$(STORE_APP)/src -I$(STORE_APP)/fetch
# As in desktop/sources.mk: util.c and NXCanvas both have an nxc_status_str
$(patsubst %,$(BUILD)/crypto/%.o,$(STORE_CRYPTO)): CFLAGS += -Dnxc_status_str=nxcrypto_status_str

.PHONY: all clean $(NXWINDOW_DIR)/libnxwindow.a $(NXBUS_DIR)/libnxbus.a
all: files/Files notes/Notes taskmgr/TaskManager settings/Settings store/Store

$(NXWINDOW_DIR)/libnxwindow.a:
	$(MAKE) -C $(NXWINDOW_DIR)

$(NXBUS_DIR)/libnxbus.a:
	$(MAKE) -C $(NXBUS_DIR)

files/Files: $(FILES_OBJ) $(HOST_OBJ) $(TOOLKIT_OBJ) $(NXWINDOW_DIR)/libnxwindow.a $(DESKTOP)/user.ld
	$(LD) $(LDFLAGS) -o $@ $(FILES_OBJ) $(HOST_OBJ) $(TOOLKIT_OBJ) $(NXWINDOW_DIR)/libnxwindow.a
	@echo "Built $@"

notes/Notes: $(NOTES_OBJ) $(HOST_OBJ) $(TOOLKIT_OBJ) $(NXWINDOW_DIR)/libnxwindow.a $(DESKTOP)/user.ld
	$(LD) $(LDFLAGS) -o $@ $(NOTES_OBJ) $(HOST_OBJ) $(TOOLKIT_OBJ) $(NXWINDOW_DIR)/libnxwindow.a
	@echo "Built $@"

taskmgr/TaskManager: $(TASKMGR_OBJ) $(HOST_OBJ) $(TOOLKIT_OBJ) $(NXWINDOW_DIR)/libnxwindow.a $(DESKTOP)/user.ld
	$(LD) $(LDFLAGS) -o $@ $(TASKMGR_OBJ) $(HOST_OBJ) $(TOOLKIT_OBJ) $(NXWINDOW_DIR)/libnxwindow.a
	@echo "Built $@"

settings/Settings: $(SETTINGS_OBJ) $(HOST_OBJ) $(TOOLKIT_OBJ) $(NXWINDOW_DIR)/libnxwindow.a $(NXBUS_DIR)/libnxbus.a $(DESKTOP)/user.ld
	$(LD) $(LDFLAGS) -o $@ $(SETTINGS_OBJ) $(HOST_OBJ) $(TOOLKIT_OBJ) $(NXWINDOW_DIR)/libnxwindow.a $(NXBUS_DIR)/libnxbus.a
	@echo "Built $@"

store/Store: $(STORE_OBJ) $(HOST_OBJ) $(TOOLKIT_OBJ) $(NXWINDOW_DIR)/libnxwindow.a $(NXBUS_DIR)/libnxbus.a $(DESKTOP)/user.ld
	$(LD) $(LDFLAGS) -o $@ $(STORE_OBJ) $(HOST_OBJ) $(TOOLKIT_OBJ) $(NXWINDOW_DIR)/libnxwindow.a $(NXBUS_DIR)/libnxbus.a
	@echo "Built $@"

$(BUILD)/sdk/%.o: $(ROOT)/sdk/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/crypto/%.o: $(ROOT)/lib/nxcrypto/src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/desktop/%.o: $(DESKTOP)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# .incbin paths are relative to desktop/
$(BUILD)/desktop/%.o: $(DESKTOP)/%.S
	@mkdir -p $(dir $@)
	cd $(DESKTOP) && $(CC) -c $*.S -o $(abspath $@)

$(BUILD)/host/%.o: %.c viewhost.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -rf $(BUILD) files/Files notes/Notes taskmgr/TaskManager settings/Settings store/Store
