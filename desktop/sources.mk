# NeolyxOS Desktop - source lists
#
# Shared by the desktop Makefile (freestanding userspace build) and the
# host preview harness in tools/preview (renders frames to PNG on the
# development machine). Paths are relative to desktop/.
#
# Copyright (c) 2025 KetiveeAI

# Shell entry point (freestanding build only; the preview has its own main)
ENTRY_SRC = shell/main.c

# Syscall-backed stubs (both builds; memset/memcpy are freestanding only)
STUBS_SRC = shell/userspace_stubs.c

# The libc subset (freestanding build only; the preview uses the host libc)
FREESTANDING_SRC = lib/libc_stubs.c

# Shell components
# Note: compositor.c is excluded - desktop_shell.c has all functionality
# nx_malloc.c provides global heap allocator (must be single TU, not inline!)
SHELL_SRC = shell/desktop_shell.c \
            shell/nxui.c \
            shell/nxui_cursor.c \
            shell/menubar.c \
            shell/app_drawer.c \
            shell/lock_screen.c \
            shell/lock_flow.c \
            shell/window_manager.c \
            shell/dock.c \
            shell/wallpaper.c \
            shell/anveshan.c \
            shell/vm_detect.c \
            shell/control_center.c \
            shell/notification_center.c \
            shell/nxrender_bridge.c \
            shell/volume_osd.c \
            shell/keyboard_osd.c \
            shell/theme_osd.c \
            shell/power_flow.c \
            shell/power_dialog.c \
            shell/battery_warning.c \
            shell/network_indicator.c \
            shell/yantra_grid.c \
            lib/nxappearance.c \
            lib/nxconfig.c \
            lib/nxevent.c \
            lib/nx_arena.c \
            lib/nx_malloc.c \
            lib/nxi_render.c \
            apps/Calendar.app/calendar_utils.c \
            ../config/nx_config.c

# ---- Desktop subsystem areas ----
# One line per area so parallel work merges cleanly. Each area appends
# its own new files to its own line only.
AREA_SHARED_SRC   = shell/app_views.c

AREA_GLASS_SRC    = lib/nxglass.c lib/nxframe.c

AREA_SETTINGS_SRC = shell/views/settings_view.c \
                    shell/views/settings_ui.c \
                    shell/views/settings_prefs.c \
                    shell/views/settings_dock_adapter.c \
                    shell/views/settings_sysinfo.c \
                    shell/views/settings_panes_system.c \
                    shell/views/settings_panes_look.c \
                    shell/views/settings_panes_input.c \
                    shell/views/settings_panes_security.c

AREA_FONTS_SRC    = shell/views/fonts_view.c \
                    lib/nxfont_registry.c

AREA_SETUP_SRC    = shell/views/setup_assistant.c shell/views/setup_pages.c shell/views/setup_store.c

AREA_DOCK_SRC     = shell/dock_menu.c shell/taskbar_bar.c

AREA_NET_SRC      = shell/views/settings_network_pane.c lib/nxnet.c

# Task Manager runs as its own process (desktop/viewhost/taskmgr); the
# desktop keeps nxproc for the Shell's process commands.
AREA_TASKMGR_SRC  = lib/nxproc.c

AREA_WINDOWS_SRC  = shell/stage.c shell/overview.c shell/switcher.c

# The Path view itself runs as its own process (desktop/viewhost/files);
# the desktop keeps the launcher (path_view_open_at, SHELL_OPEN handling).
AREA_PATH_SRC     = lib/nxpath_relay.c shell/files_launcher.c shell/desktop_items.c

AREA_SHELL_SRC    = shell/views/shell_view.c lib/nxterm.c

# Notes (the text editor) runs as its own process (desktop/viewhost/notes);
# the desktop keeps notes_view_open_file in shell/files_launcher.c.
AREA_NOTES_SRC    =

# App policy store, password rules, the account store and the file/random
# seam they use
AREA_SECURITY_SRC = lib/nxsec_platform.c lib/nxpolicy.c lib/nxpassword.c lib/nxaccount.c \
                    $(NXCRYPTO_SRC)

# nxcrypto (lib/nxcrypto), only what the account store needs:
# PBKDF2-HMAC-SHA-256. Both Makefiles add -I$(NXCRYPTO_INC) and compile
# these files with $(NXCRYPTO_DEFS): util.c defines nxc_status_str, which
# NXCanvas defines too, so nxcrypto's copy is renamed in the desktop.
NXCRYPTO_SRC  = ../lib/nxcrypto/src/util.c ../lib/nxcrypto/src/sha256.c ../lib/nxcrypto/src/sha512.c \
                ../lib/nxcrypto/src/hash.c ../lib/nxcrypto/src/hmac.c ../lib/nxcrypto/src/pbkdf2.c
NXCRYPTO_INC  = ../lib/nxcrypto/include
NXCRYPTO_DEFS = -Dnxc_status_str=nxcrypto_status_str

AREA_NXSERVER_SRC = shell/nxserver/nxserver.c shell/nxserver/nxw_check.c shell/nxserver/nxs_damage.c \
                    shell/nxserver/nxs_clip.c shell/nxserver/nxs_cursor.c

# NXBus broker (app to app messaging, port "nx.bus") and its desktop hooks
AREA_NXBUS_SRC    = shell/nxbus/nxbus_broker.c shell/nxbus/nxbus_check.c shell/nxbus/nxbus_desktop.c

# App packages: install service (verify, confirm, install) and the shared
# SDK code it uses (sdk/nxpkg: format, manifest, signatures, install
# engine; lib/nxcrypto: Ed25519 and SHA-2)
AREA_INSTALL_SRC  = shell/app_install.c shell/app_install_text.c shell/store_state.c ../sdk/nxpkg/nxpkg.c ../sdk/nxpkg/nxmanifest.c ../sdk/nxpkg/nxapp.c \
                    ../sdk/nxpkg/nxsign.c ../sdk/nxpkg/nxinstall.c ../sdk/nxpkg/nxcatalogue.c ../sdk/nxpkg/nxstore.c \
                    ../lib/nxcrypto/src/ed25519.c ../lib/nxcrypto/src/fe25519.c ../lib/nxcrypto/src/sha256.c \
                    ../lib/nxcrypto/src/sha512.c ../lib/nxcrypto/src/util.c
# lib/nxcrypto and NXCanvas both define nxc_status_str; the desktop uses
# NXCanvas's, so nxcrypto's is renamed in this build (nothing here calls it).
../lib/nxcrypto/src/util.o: CFLAGS += -Dnxc_status_str=nxcrypto_status_str

SHELL_SRC += $(AREA_SHARED_SRC) $(AREA_GLASS_SRC) $(AREA_SETTINGS_SRC) $(AREA_FONTS_SRC) \
             $(AREA_SETUP_SRC) $(AREA_DOCK_SRC) $(AREA_NET_SRC) $(AREA_TASKMGR_SRC) \
             $(AREA_WINDOWS_SRC) $(AREA_PATH_SRC) $(AREA_SHELL_SRC) $(AREA_NOTES_SRC) \
             $(AREA_NXSERVER_SRC) $(AREA_SECURITY_SRC) $(AREA_NXBUS_SRC) $(AREA_INSTALL_SRC)

WIDGET_SRC = widgets/widgets.c

# NXCanvas rendering engine and the vector icon set
NXCANVAS_SRC = lib/nxcanvas/nxc_core.c \
               lib/nxcanvas/nxc_math.c \
               lib/nxcanvas/nxc_paint.c \
               lib/nxcanvas/nxc_raster.c \
               lib/nxcanvas/nxc_shapes.c \
               lib/nxcanvas/nxc_image.c \
               lib/nxcanvas/nxc_effects.c \
               lib/nxcanvas/nxc_font.c \
               lib/nxcanvas/nxc_text.c

NXICONS_SRC = lib/nxicons/nxicons.c \
              lib/nxicons/nxapp_icons.c \
              lib/nxicons/nxicon_pack.c

# Embedded assets (system fonts; the NeolyxOS icon pack, generated by
# tools/build_icon_pack.py)
ASM_SRC = shell/nxui_assets.S \
          shell/nxicon_pack.S
