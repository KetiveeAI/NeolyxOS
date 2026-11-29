/*
 * NeolyxOS virtio-gpu driver (NXGPU phase G3)
 *
 * G3.1: probe only. When the loader reports \EFI\BOOT\virtiogpu.flg
 * (boot flag NEOLYX_BOOT_FLAG_VIRTIO_GPU), find the virtio-gpu PCI device
 * (1AF4:1050), negotiate VIRTIO_F_VERSION_1, set up the control and cursor
 * queues, send GET_DISPLAY_INFO, log the result and reset the device. The
 * display is not changed: the GOP framebuffer stays the screen.
 * See docs/desktop/proposals/virtio-gpu-display.md.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#ifndef NEOLYX_VIRTIO_GPU_H
#define NEOLYX_VIRTIO_GPU_H

/* virtio_gpu_probe results */
#define VIRTIO_GPU_PROBE_OK         0   /* device found, display info logged */
#define VIRTIO_GPU_PROBE_DISABLED   1   /* flag file absent: nothing touched */
#define VIRTIO_GPU_PROBE_NO_DEVICE  2   /* enabled, no virtio-gpu device */
/* negative: probe failed (logged); the device was reset */

/**
 * virtio_gpu_set_enabled - Record whether the loader enabled virtio-gpu.
 * Called once from boot_apply_loader_flags, before the drivers start.
 */
void virtio_gpu_set_enabled(int on);

/**
 * virtio_gpu_probe - Run the G3.1 probe (after the PCI scan).
 *
 * Does nothing at all, not even a PCI lookup, unless enabled. Any failure
 * is logged, the device is reset and its pages freed; the boot continues
 * on the GOP framebuffer either way.
 */
int virtio_gpu_probe(void);

#endif /* NEOLYX_VIRTIO_GPU_H */
