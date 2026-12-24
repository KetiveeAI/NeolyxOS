/*
 * NeolyxOS Installer - its screens
 *
 * Welcome, disk, summary, typed ERASE, progress, result. What happens to the
 * disk is in core/install_core.h; docs/kernel/proposals/installer.md has the
 * design. The boot menu starts it (boot_firmware.c).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#ifndef NEOLYX_INSTALLER_H
#define NEOLYX_INSTALLER_H

/*
 * Does the boot menu offer to install? Not yet: the kernel has to start from
 * the disk the installer makes, and scripts/qemu_install_test.py has to pass.
 * For work on the installer: make -C kernel KCFLAGS=-DINSTALLER_WRITES_TARGET=1
 */
#ifndef INSTALLER_WRITES_TARGET
#define INSTALLER_WRITES_TARGET 0
#endif

/* installer_run_wizard: 0 = installed, INSTALLER_CANCELLED = nothing was
 * changed, -1 = failed (the user was told) */
#define INSTALLER_CANCELLED 1

int installer_run_wizard(void);

#endif /* NEOLYX_INSTALLER_H */
